#ifndef URING_FS_INTERNAL_GETDENTS_WALK_HPP
#define URING_FS_INTERNAL_GETDENTS_WALK_HPP

#include <cstddef>
#include <sys/syscall.h>
#include "shard_stat_ops.hpp"

struct LinuxDirent64Layout {
    uint64_t d_ino;
    int64_t d_off;
    uint16_t d_reclen;
    uint8_t d_type;
    char d_name[1];
};

static constexpr size_t kDirent64NameOffset = offsetof(LinuxDirent64Layout, d_name);
static constexpr size_t kGetdentsScratchBytes = 65536ULL;

class NullTerminatedView {
public:
    constexpr NullTerminatedView() noexcept = default;
    constexpr NullTerminatedView(const char* p, size_t n) noexcept : data_(p), size_(n) {}

    [[nodiscard]] constexpr const char* c_str() const noexcept { return data_; }
    [[nodiscard]] constexpr const char* data() const noexcept { return data_; }
    [[nodiscard]] constexpr size_t size() const noexcept { return size_; }
    [[nodiscard]] constexpr bool empty() const noexcept { return size_ == 0; }
    [[nodiscard]] constexpr std::string_view view() const noexcept {
        return std::string_view(data_, size_);
    }

private:
    const char* data_ = "";
    size_t size_ = 0;
};

[[nodiscard]] constexpr bool operator==(NullTerminatedView a, std::string_view b) noexcept {
    return a.view() == b;
}
[[nodiscard]] constexpr bool operator==(std::string_view a, NullTerminatedView b) noexcept {
    return a == b.view();
}

template <typename Fn>
static inline int ReadDirEntriesGetdents64(ShardWorker& w, int dfd, Fn&& on_entry) {
    alignas(8) char stack_buf[16384];
    char* buf = stack_buf;
    size_t buf_cap = sizeof(stack_buf);
    if (w.EnsureScratch(kGetdentsScratchBytes, 1U) && w.scratch != nullptr) {
        buf = w.scratch;
        buf_cap = kGetdentsScratchBytes;
    }

    while (true) {
        long nread = 0;
        do {
            nread = syscall(SYS_getdents64, dfd, buf, buf_cap);
        } while (nread < 0 && errno == EINTR);

        if (nread < 0) {
            return errno;
        }
        if (nread == 0) {
            return 0;
        }

        size_t total = static_cast<size_t>(nread);
        size_t pos = 0;
        while (pos + kDirent64NameOffset < total) {
            LinuxDirent64Layout hdr{};
            std::memcpy(&hdr, buf + pos, kDirent64NameOffset);
            if (hdr.d_reclen <= kDirent64NameOffset || pos + hdr.d_reclen > total) {
                break;
            }
            const char* name = buf + pos + kDirent64NameOffset;
            size_t max_name = static_cast<size_t>(hdr.d_reclen) - kDirent64NameOffset;
            size_t name_len = ::strnlen(name, max_name);
            if (name_len > 0 && name_len < max_name &&
                !(name[0] == '.' && (name_len == 1 || (name_len == 2 && name[1] == '.')))) {
                // `name[name_len] == '\0'` is guaranteed by `name_len < max_name`.
                on_entry(NullTerminatedView(name, name_len), hdr.d_type);
            }
            pos += hdr.d_reclen;
        }
    }
}

static inline void RecordWalkError(ParallelWalkState& st, int err) {
    if (err == 0) return;
    int expected = 0;
    st.first_err.compare_exchange_strong(expected, err, std::memory_order_acq_rel);
    std::lock_guard<std::mutex> lk(st.mtx);
    st.cv.notify_all();
}

static inline bool PopNextWalkDir(
    ParallelWalkState& st,
    const std::atomic<bool>& stop_flag,
    std::string* out_rel
) {
    std::unique_lock<std::mutex> lk(st.mtx);
    while (true) {
        if (st.early_done || st.init_errno != 0 ||
            st.first_err.load(std::memory_order_acquire) != 0 ||
            stop_flag.load(std::memory_order_acquire)) {
            return false;
        }
        if (!st.pending_dirs.empty()) {
            *out_rel = std::move(st.pending_dirs.front());
            st.pending_dirs.pop_front();
            st.active_workers++;
            return true;
        }
        if (st.active_workers == 0) {
            return false;
        }
        st.cv.wait(lk);
    }
}

static inline void FinishWalkDir(
    ParallelWalkState& st,
    std::vector<std::string>& discovered_dirs,
    bool record_rm_subdirs
) {
    std::lock_guard<std::mutex> lk(st.mtx);
    bool added = !discovered_dirs.empty();
    for (auto& d : discovered_dirs) {
        if (record_rm_subdirs) {
            st.rm_subdirs.push_back(d);
        }
        st.pending_dirs.push_back(std::move(d));
    }
    discovered_dirs.clear();
    if (st.active_workers > 0) {
        st.active_workers--;
    }
    if (added || st.active_workers == 0) {
        st.cv.notify_all();
    }
}

template <typename InitFn, typename ProcessDirFn, typename OnLastShardFn>
static inline void RunParallelDirWalk(
    ParallelWalkState& st,
    bool record_rm_subdirs,
    const std::atomic<bool>& stop_flag,
    InitFn&& init_fn,
    ProcessDirFn&& process_dir_fn,
    OnLastShardFn&& on_last_shard_fn
) {
    {
        std::lock_guard<std::mutex> lk(st.mtx);
        if (!st.init_done) {
            init_fn(st);
            st.init_done = true;
            st.cv.notify_all();
        }
    }

    std::vector<std::string> discovered;
    std::string cur_rel;
    while (PopNextWalkDir(st, stop_flag, &cur_rel)) {
        discovered.clear();
        bool keep_going = process_dir_fn(st, cur_rel, discovered);
        FinishWalkDir(st, discovered, record_rm_subdirs);
        if (!keep_going) {
            break;
        }
    }

    if (st.finished_shards.fetch_add(1, std::memory_order_acq_rel) == SHARD_COUNT - 1U) {
        if (!stop_flag.load(std::memory_order_acquire)) {
            on_last_shard_fn(st);
        }
    }
}

#endif // URING_FS_INTERNAL_GETDENTS_WALK_HPP

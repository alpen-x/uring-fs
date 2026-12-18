#ifndef URING_FS_INTERNAL_SHARD_ATOMIC_WRITE_HPP
#define URING_FS_INTERNAL_SHARD_ATOMIC_WRITE_HPP

#include <set>
#include <unordered_map>
#include "shard_ring_batch.hpp"

static inline std::string MakeTempBasename(uint32_t shard_id, uint64_t seq) {
    return ".uring-tmp-" + std::to_string(static_cast<long>(getpid())) +
        "-" + std::to_string(shard_id) + "-" + std::to_string(seq);
}

static inline std::string MakeIntraDirTempPath(
    std::string_view target_path,
    uint32_t shard_id,
    uint64_t seq
) {
    size_t slash = target_path.rfind('/');
    std::string prefix = (slash == std::string_view::npos) ? std::string() : std::string(target_path.substr(0, slash + 1));
    return prefix + MakeTempBasename(shard_id, seq);
}

static inline void CleanupAtomicTempFile(int dir_fd, const std::string& tmp_path) {
    (void)unlinkat(dir_fd, tmp_path.c_str(), 0);
}

struct AtomicRenameEntry {
    size_t item_idx = 0;
    int dir_fd = AT_FDCWD;
    std::string tmp_path;
    std::string target_path;
};

static inline bool PrepareBeneathAtomicParent(
    int root_dfd,
    uint64_t resolve_flags,
    std::string_view orig_path,
    std::vector<ScopedFd>& owned_fds,
    std::unordered_map<std::string, int>& parent_fd_cache,
    int* out_parent_fd,
    std::string* out_base_name,
    int* out_errno,
    BatchSyscallId* out_sys
) {
    if (orig_path.empty()) {
        *out_errno = ENOENT;
        *out_sys = BatchSyscallId::Open;
        return false;
    }
    if (orig_path.back() == '/') {
        *out_errno = EISDIR;
        *out_sys = BatchSyscallId::Open;
        return false;
    }
    size_t slash = orig_path.rfind('/');
    std::string_view base = (slash == std::string_view::npos) ? orig_path : orig_path.substr(slash + 1);
    std::string parent_rel = (slash == std::string_view::npos)
        ? std::string(".")
        : (slash == 0 ? std::string("/") : std::string(orig_path.substr(0, slash)));

    if (base.empty() || base == ".") {
        *out_errno = EISDIR;
        *out_sys = BatchSyscallId::Open;
        return false;
    }
    if (base == "..") {
        *out_errno = ((resolve_flags & RESOLVE_IN_ROOT) != 0) ? EISDIR : EXDEV;
        *out_sys = BatchSyscallId::Openat2;
        return false;
    }
    if (parent_rel == ".") {
        *out_parent_fd = root_dfd;
        *out_base_name = std::string(base);
        return true;
    }

    auto cached = parent_fd_cache.find(parent_rel);
    if (cached != parent_fd_cache.end()) {
        *out_parent_fd = cached->second;
        *out_base_name = std::string(base);
        return true;
    }

    struct open_how how{};
    PopulateOpenHow(&how, O_RDONLY | O_DIRECTORY | O_PATH, 0, resolve_flags, false);
    long fd = -1;
    do {
        fd = syscall(SYS_openat2, root_dfd, parent_rel.c_str(), &how, sizeof(how));
    } while (fd < 0 && errno == EINTR);
    if (fd < 0) {
        *out_errno = errno;
        *out_sys = BatchSyscallId::Openat2;
        return false;
    }
    owned_fds.emplace_back(static_cast<int>(fd));
    int pfd = owned_fds.back().fd;
    parent_fd_cache.emplace(std::move(parent_rel), pfd);
    *out_parent_fd = pfd;
    *out_base_name = std::string(base);
    return true;
}

static inline void RenameAtomicBatchOnRing(
    ShardWorker& w,
    ShardedBatchJob* job,
    const std::vector<AtomicRenameEntry>& entries,
    const std::atomic<bool>& stop_flag
) {
    if (entries.empty()) return;

    auto rename_fallback = [&](const AtomicRenameEntry& e) {
        int r = -1;
        do {
            r = ::renameat(e.dir_fd, e.tmp_path.c_str(), e.dir_fd, e.target_path.c_str());
        } while (r < 0 && errno == EINTR);
        if (r < 0) {
            job->items[e.item_idx].saved_errno = errno;
            job->items[e.item_idx].syscall_id = BatchSyscallId::Write;
            CleanupAtomicTempFile(e.dir_fd, e.tmp_path);
        }
    };

    bool has_dups = false;
    if (entries.size() > 1) {
        std::set<std::pair<int, std::string_view>> seen;
        for (const auto& e : entries) {
            if (!seen.emplace(e.dir_fd, std::string_view(e.target_path)).second) {
                has_dups = true;
                break;
            }
        }
    }

    if (!w.ring_ok || has_dups) {
        for (const auto& e : entries) {
            rename_fallback(e);
        }
        return;
    }

    uint64_t sqes = 0;
    uint64_t submits = 0;
    uint64_t cqes = 0;

    RunRingItemBatch(
        w,
        entries.size(),
        stop_flag,
        &sqes,
        &submits,
        &cqes,
        [&](struct io_uring_sqe* sqe, uint32_t /*slot*/, size_t pos) {
            const AtomicRenameEntry& e = entries[pos];
            io_uring_prep_renameat(
                sqe,
                e.dir_fd,
                e.tmp_path.c_str(),
                e.dir_fd,
                e.target_path.c_str(),
                0
            );
        },
        [&](uint32_t /*slot*/, size_t pos, int res) {
            if (res >= 0) return;
            const AtomicRenameEntry& e = entries[pos];
            int err = -res;
            if (IsRetryableRingErrno(err)) {
                rename_fallback(e);
            } else {
                job->items[e.item_idx].saved_errno = err;
                job->items[e.item_idx].syscall_id = BatchSyscallId::Write;
                CleanupAtomicTempFile(e.dir_fd, e.tmp_path);
            }
        },
        [&](size_t pos, int fatal_err) {
            const AtomicRenameEntry& e = entries[pos];
            job->items[e.item_idx].saved_errno = fatal_err;
            job->items[e.item_idx].syscall_id = BatchSyscallId::Write;
            CleanupAtomicTempFile(e.dir_fd, e.tmp_path);
        }
    );

    job->AddRingMetrics(sqes, submits, cqes);
}

#endif // URING_FS_INTERNAL_SHARD_ATOMIC_WRITE_HPP

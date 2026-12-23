#ifndef URING_FS_INTERNAL_SHARD_SLAB_HPP
#define URING_FS_INTERNAL_SHARD_SLAB_HPP

#include "ring_types.hpp"
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <string_view>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <unordered_set>
#include <vector>

static constexpr uint32_t SHARD_COUNT = 4;
static constexpr uint32_t SHARD_RING_DEPTH = 256;
static constexpr uint32_t SHARD_MAX_CHAINS = 64;
static constexpr size_t MAX_SHARD_SLAB_BYTES = 256ULL * 1024ULL * 1024ULL;
static constexpr uint32_t MAX_BATCH_ITEMS = 65536U;
static constexpr size_t MAX_BATCH_WRITE_BYTES = 256ULL * 1024ULL * 1024ULL;

enum class PosixOffloadOp : uint8_t {
    Truncate = 0,
    Ftruncate = 1,
    Readlink = 2,
    Realpath = 3,
    Chmod = 4,
    Fchmod = 5,
    Chown = 6,
    Fchown = 7,
    Lchown = 8,
    Utimes = 9,
    Futimes = 10,
    Lutimes = 11,
    Mkdtemp = 12,
    Rm = 13,
    MkdirRecursive = 14,
    ReadlinkBatch = 15,
    RealpathBatch = 16,
};

struct ReaddirRawEntry {
    std::string name;
    std::string parent_rel;
    uint8_t d_type = 0;
};

struct ScopedFd {
    int fd = -1;
    explicit ScopedFd(int f = -1) : fd(f) {}
    ~ScopedFd() {
        if (fd >= 0) {
            close(fd);
            fd = -1;
        }
    }
    ScopedFd(const ScopedFd&) = delete;
    ScopedFd& operator=(const ScopedFd&) = delete;
    ScopedFd(ScopedFd&& o) noexcept : fd(o.fd) { o.fd = -1; }
    ScopedFd& operator=(ScopedFd&& o) noexcept {
        if (this != &o) {
            if (fd >= 0) close(fd);
            fd = o.fd;
            o.fd = -1;
        }
        return *this;
    }

    [[nodiscard]] int get() const noexcept {
        return fd;
    }

    explicit operator bool() const noexcept {
        return fd >= 0;
    }

    void reset(int new_fd = -1) noexcept {
        if (fd != new_fd) {
            if (fd >= 0) {
                close(fd);
            }
            fd = new_fd;
        }
    }
};

struct alignas(64) ShardWalkBuffers {
    std::vector<ReaddirRawEntry> entries;
    std::vector<double> stats;
};

struct ParallelWalkState {
    std::mutex mtx;
    std::condition_variable cv;
    ScopedFd root_fd;
    std::deque<std::string> pending_dirs;
    std::vector<std::string> rm_subdirs;
    ShardWalkBuffers shards[SHARD_COUNT];
    uint32_t active_workers = 0;
    bool init_done = false;
    bool early_done = false;
    int init_errno = 0;
    std::atomic<int> first_err{0};
    std::atomic<uint32_t> finished_shards{0};
};

[[nodiscard]] static inline bool IsRetryableRingErrno(int pos_err) noexcept {
    return pos_err == EAGAIN || pos_err == EINTR || pos_err == ENOSYS;
}

struct BatchFileItem {
    std::string path;
    const char* write_ptr = nullptr;
    std::string owned_utf8;
    size_t write_len = 0;
    uint32_t target_shard = 0;
    int32_t shard_idx = 0;
    int override_dir_fd = -1;
    size_t slab_offset = 0;
    size_t bytes_read = 0;
    int saved_errno = 0;
    BatchSyscallId syscall_id = BatchSyscallId::Open;
};

struct alignas(64) ShardSlab {
    char* data = nullptr;
    size_t len = 0;
    size_t cap = 0;

    ShardSlab() = default;
    ~ShardSlab() {
        Free();
    }
    ShardSlab(const ShardSlab&) = delete;
    ShardSlab& operator=(const ShardSlab&) = delete;
    ShardSlab(ShardSlab&& o) noexcept : data(o.data), len(o.len), cap(o.cap) {
        o.data = nullptr;
        o.len = 0;
        o.cap = 0;
    }
    ShardSlab& operator=(ShardSlab&& o) noexcept {
        if (this != &o) {
            Free();
            data = o.data;
            len = o.len;
            cap = o.cap;
            o.data = nullptr;
            o.len = 0;
            o.cap = 0;
        }
        return *this;
    }

    [[nodiscard]] inline bool ReserveExtra(size_t extra) {
        if (extra == 0) return true;
        if (extra > MAX_SHARD_SLAB_BYTES || len > MAX_SHARD_SLAB_BYTES - extra) {
            return false;
        }
        size_t needed = len + extra;
        if (needed <= cap) return true;
        size_t next_cap = cap ? cap : 65536ULL;
        while (next_cap < needed) {
            if (next_cap >= MAX_SHARD_SLAB_BYTES / 2ULL) {
                next_cap = MAX_SHARD_SLAB_BYTES;
                break;
            }
            next_cap *= 2ULL;
        }
        if (next_cap < needed) {
            next_cap = needed;
        }
        char* next = static_cast<char*>(std::realloc(data, next_cap));
        if (!next) return false;
        data = next;
        cap = next_cap;
        return true;
    }

    [[nodiscard]] inline bool Append(const char* src, size_t n, size_t* out_offset) {
        *out_offset = len;
        if (n == 0) return true;
        if (!ReserveExtra(n)) return false;
        std::memcpy(data + len, src, n);
        len += n;
        return true;
    }

    inline void Free() {
        if (data != nullptr) {
            std::free(data);
            data = nullptr;
        }
        len = 0;
        cap = 0;
    }
};

#include "batch_payloads.hpp"

struct ShardedBatchJob {
    Napi::Env env;
    Napi::Promise::Deferred deferred;
    int dir_fd = AT_FDCWD;
    bool use_openat2 = false;
    uint64_t resolve_flags = 0;
    size_t active_req_weight = 0;
    int job_errno = 0;
    BatchSyscallId job_syscall = BatchSyscallId::Scandir;
    std::vector<BatchFileItem> items;
    std::unique_ptr<ParallelWalkState> walk;
    ShardSlab slabs[SHARD_COUNT];
    std::atomic<uint32_t> pending_shards{SHARD_COUNT};
    std::atomic<uint64_t> total_sqes{0};
    std::atomic<uint64_t> total_submits{0};
    std::atomic<uint64_t> total_cqes{0};
    BatchJobPayload payload;

    template <typename PayloadT>
    explicit ShardedBatchJob(Napi::Env e, PayloadT&& p)
        : env(e),
          deferred(Napi::Promise::Deferred::New(e)),
          payload(std::forward<PayloadT>(p)) {}

    template <typename PayloadT>
    ShardedBatchJob(Napi::Env e, Napi::Promise::Deferred d, PayloadT&& p)
        : env(e),
          deferred(d),
          payload(std::forward<PayloadT>(p)) {}

    [[nodiscard]] inline std::vector<size_t> CollectShardIndices(uint32_t shard_id) const {
        std::vector<size_t> indices;
        for (size_t i = 0; i < items.size(); ++i) {
            if (items[i].target_shard == shard_id) {
                indices.push_back(i);
            }
        }
        return indices;
    }

    [[nodiscard]] inline BatchReadPayload& read_payload() noexcept {
        auto* p = std::get_if<BatchReadPayload>(&payload);
        URING_ASSERT(p != nullptr && "ShardedBatchJob::read_payload kind mismatch");
        return *p;
    }
    [[nodiscard]] inline const BatchReadPayload& read_payload() const noexcept {
        const auto* p = std::get_if<BatchReadPayload>(&payload);
        URING_ASSERT(p != nullptr && "ShardedBatchJob::read_payload kind mismatch");
        return *p;
    }
    [[nodiscard]] inline BatchWritePayload& write_payload() noexcept {
        auto* p = std::get_if<BatchWritePayload>(&payload);
        URING_ASSERT(p != nullptr && "ShardedBatchJob::write_payload kind mismatch");
        return *p;
    }
    [[nodiscard]] inline const BatchWritePayload& write_payload() const noexcept {
        const auto* p = std::get_if<BatchWritePayload>(&payload);
        URING_ASSERT(p != nullptr && "ShardedBatchJob::write_payload kind mismatch");
        return *p;
    }
    [[nodiscard]] inline BatchStatxPayload& statx_payload() noexcept {
        auto* p = std::get_if<BatchStatxPayload>(&payload);
        URING_ASSERT(p != nullptr && "ShardedBatchJob::statx_payload kind mismatch");
        return *p;
    }
    [[nodiscard]] inline const BatchStatxPayload& statx_payload() const noexcept {
        const auto* p = std::get_if<BatchStatxPayload>(&payload);
        URING_ASSERT(p != nullptr && "ShardedBatchJob::statx_payload kind mismatch");
        return *p;
    }
    [[nodiscard]] inline BatchReaddirPayload& readdir_payload() noexcept {
        auto* p = std::get_if<BatchReaddirPayload>(&payload);
        URING_ASSERT(p != nullptr && "ShardedBatchJob::readdir_payload kind mismatch");
        return *p;
    }
    [[nodiscard]] inline const BatchReaddirPayload& readdir_payload() const noexcept {
        const auto* p = std::get_if<BatchReaddirPayload>(&payload);
        URING_ASSERT(p != nullptr && "ShardedBatchJob::readdir_payload kind mismatch");
        return *p;
    }
    [[nodiscard]] inline BatchPosixPayload& posix_payload() noexcept {
        auto* p = std::get_if<BatchPosixPayload>(&payload);
        URING_ASSERT(p != nullptr && "ShardedBatchJob::posix_payload kind mismatch");
        return *p;
    }
    [[nodiscard]] inline const BatchPosixPayload& posix_payload() const noexcept {
        const auto* p = std::get_if<BatchPosixPayload>(&payload);
        URING_ASSERT(p != nullptr && "ShardedBatchJob::posix_payload kind mismatch");
        return *p;
    }

    inline void AddRingMetrics(uint64_t sqes, uint64_t submits, uint64_t cqes) noexcept {
        total_sqes.fetch_add(sqes, std::memory_order_relaxed);
        total_submits.fetch_add(submits, std::memory_order_relaxed);
        total_cqes.fetch_add(cqes, std::memory_order_relaxed);
    }

    ~ShardedBatchJob() = default;
};

#endif // URING_FS_INTERNAL_SHARD_SLAB_HPP

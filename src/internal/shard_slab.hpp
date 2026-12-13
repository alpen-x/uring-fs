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

enum BatchSyscallId : int32_t {
    BATCH_SYS_OPEN = 0,
    BATCH_SYS_READ = 1,
    BATCH_SYS_FSTAT = 2,
    BATCH_SYS_WRITE = 3,
    BATCH_SYS_FSYNC = 4,
    BATCH_SYS_CLOSE = 5,
    BATCH_SYS_STAT = 6,
    BATCH_SYS_LSTAT = 7,
    BATCH_SYS_OPENAT2 = 8,
    BATCH_SYS_SCANDIR = 9,
};

enum BatchJobKind : uint8_t {
    BATCH_JOB_READ = 0,
    BATCH_JOB_WRITE = 1,
    BATCH_JOB_STATX = 2,
    BATCH_JOB_READDIR = 3,
    BATCH_JOB_POSIX = 4,
};

enum PosixOffloadOp : uint8_t {
    POSIX_OP_TRUNCATE = 0,
    POSIX_OP_FTRUNCATE = 1,
    POSIX_OP_READLINK = 2,
    POSIX_OP_REALPATH = 3,
    POSIX_OP_CHMOD = 4,
    POSIX_OP_FCHMOD = 5,
    POSIX_OP_CHOWN = 6,
    POSIX_OP_FCHOWN = 7,
    POSIX_OP_LCHOWN = 8,
    POSIX_OP_UTIMES = 9,
    POSIX_OP_FUTIMES = 10,
    POSIX_OP_LUTIMES = 11,
    POSIX_OP_MKDTEMP = 12,
    POSIX_OP_RM = 13,
    POSIX_OP_MKDIR_RECURSIVE = 14,
    POSIX_OP_READLINK_BATCH = 15,
    POSIX_OP_REALPATH_BATCH = 16,
};

static constexpr size_t STAT_PACKED_STRIDE = 16;

static inline void PackStatxToDoubles(const struct statx& stx, double* dst) {
    dst[0] = 0.0;
    dst[1] = static_cast<double>(makedev(stx.stx_dev_major, stx.stx_dev_minor));
    dst[2] = static_cast<double>(makedev(stx.stx_rdev_major, stx.stx_rdev_minor));
    dst[3] = static_cast<double>(stx.stx_size);
    dst[4] = static_cast<double>(stx.stx_mode);
    dst[5] = static_cast<double>(stx.stx_uid);
    dst[6] = static_cast<double>(stx.stx_gid);
    dst[7] = static_cast<double>(stx.stx_ino);
    dst[8] = static_cast<double>(stx.stx_nlink);
    dst[9] = static_cast<double>(stx.stx_blksize);
    dst[10] = static_cast<double>(stx.stx_blocks);
    dst[11] = TimespecToMs(stx.stx_atime.tv_sec, stx.stx_atime.tv_nsec);
    dst[12] = TimespecToMs(stx.stx_mtime.tv_sec, stx.stx_mtime.tv_nsec);
    dst[13] = TimespecToMs(stx.stx_ctime.tv_sec, stx.stx_ctime.tv_nsec);
    dst[14] = (stx.stx_mask & STATX_BTIME)
        ? TimespecToMs(stx.stx_btime.tv_sec, stx.stx_btime.tv_nsec)
        : dst[13];
    dst[15] = 0.0;
}

static inline void PackPosixStatToDoubles(const struct stat& st, double* dst) {
    dst[0] = 0.0;
    dst[1] = static_cast<double>(st.st_dev);
    dst[2] = static_cast<double>(st.st_rdev);
    dst[3] = static_cast<double>(st.st_size);
    dst[4] = static_cast<double>(st.st_mode);
    dst[5] = static_cast<double>(st.st_uid);
    dst[6] = static_cast<double>(st.st_gid);
    dst[7] = static_cast<double>(st.st_ino);
    dst[8] = static_cast<double>(st.st_nlink);
    dst[9] = static_cast<double>(st.st_blksize);
    dst[10] = static_cast<double>(st.st_blocks);
    dst[11] = TimespecToMs(st.st_atim.tv_sec, st.st_atim.tv_nsec);
    dst[12] = TimespecToMs(st.st_mtim.tv_sec, st.st_mtim.tv_nsec);
    dst[13] = TimespecToMs(st.st_ctim.tv_sec, st.st_ctim.tv_nsec);
    dst[14] = dst[13];
    dst[15] = 0.0;
}

static inline void PackStatErrorToDoubles(int pos_errno, BatchSyscallId sys_id, double* dst) {
    dst[0] = -static_cast<double>(pos_errno > 0 ? pos_errno : EIO);
    dst[1] = static_cast<double>(sys_id);
    for (size_t i = 2; i < STAT_PACKED_STRIDE; ++i) {
        dst[i] = 0.0;
    }
}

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
    size_t slab_offset = 0;
    size_t bytes_read = 0;
    int saved_errno = 0;
    BatchSyscallId syscall_id = BATCH_SYS_OPEN;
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

struct ShardedBatchJob {
    Napi::Env env;
    Napi::Promise::Deferred deferred;
    BatchJobKind kind = BATCH_JOB_READ;
    PosixOffloadOp posix_op = POSIX_OP_TRUNCATE;
    bool is_lstat = false;
    bool readdir_with_types = false;
    bool readdir_with_stat = false;
    bool readdir_recursive = false;
    bool readdir_buffer_names = false;
    bool posix_recursive = false;
    bool posix_force = false;
    bool posix_return_buffer = false;
    bool posix_has_result = false;
    bool atomic_write = false;
    int open_flags = O_RDONLY;
    mode_t mode = 0666;
    int posix_fd = -1;
    int64_t posix_len = 0;
    uid_t posix_uid = 0;
    gid_t posix_gid = 0;
    double posix_atime_sec = 0.0;
    double posix_mtime_sec = 0.0;
    bool flush_after_write = false;
    int dir_fd = AT_FDCWD;
    bool use_openat2 = false;
    uint64_t resolve_flags = 0;
    size_t optimistic_read_size = 65536;
    size_t active_req_weight = 0;
    int job_errno = 0;
    BatchSyscallId job_syscall = BATCH_SYS_SCANDIR;
    const char* posix_syscall_name = "posix";
    std::string dir_path;
    std::string posix_result_str;
    std::vector<BatchFileItem> items;
    std::vector<double> stat_packed;
    std::vector<ReaddirRawEntry> dir_entries;
    std::unique_ptr<ParallelWalkState> walk;
    ShardSlab write_staging;
    ShardSlab slabs[SHARD_COUNT];
    std::atomic<uint32_t> pending_shards{SHARD_COUNT};
    std::atomic<uint64_t> total_sqes{0};
    std::atomic<uint64_t> total_submits{0};
    std::atomic<uint64_t> total_cqes{0};

    explicit ShardedBatchJob(Napi::Env e)
        : env(e), deferred(Napi::Promise::Deferred::New(e)) {}

    inline void AddRingMetrics(uint64_t sqes, uint64_t submits, uint64_t cqes) noexcept {
        total_sqes.fetch_add(sqes, std::memory_order_relaxed);
        total_submits.fetch_add(submits, std::memory_order_relaxed);
        total_cqes.fetch_add(cqes, std::memory_order_relaxed);
    }

    ~ShardedBatchJob() {
        write_staging.Free();
        for (uint32_t i = 0; i < SHARD_COUNT; ++i) {
            slabs[i].Free();
        }
    }
};

#endif // URING_FS_INTERNAL_SHARD_SLAB_HPP

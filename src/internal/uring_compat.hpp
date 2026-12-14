#ifndef URING_FS_INTERNAL_URING_COMPAT_HPP
#define URING_FS_INTERNAL_URING_COMPAT_HPP

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wconversion"
#pragma GCC diagnostic ignored "-Wsign-conversion"
#pragma GCC diagnostic ignored "-Wshadow"
#endif
#include <napi.h>
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif
#include <uv.h>
#include <liburing.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/socket.h>
#include <sys/sysmacros.h>
#include <string_view>
#include "compat_std.hpp"
#include <sys/uio.h>
#include <linux/falloc.h>
#if defined(__has_include)
#if __has_include(<linux/openat2.h>)
#include <linux/openat2.h>
#endif
#endif
#include <string>
#include <cstring>
#include <cstdlib>
#include <cerrno>
#include <deque>
#include <type_traits>
#include <vector>
#ifdef __GLIBC__
#include <malloc.h>
#endif

#ifndef FALLOC_FL_KEEP_SIZE
#define FALLOC_FL_KEEP_SIZE 0x01
#endif
#ifndef FALLOC_FL_PUNCH_HOLE
#define FALLOC_FL_PUNCH_HOLE 0x02
#endif
#ifndef FALLOC_FL_COLLAPSE_RANGE
#define FALLOC_FL_COLLAPSE_RANGE 0x08
#endif
#ifndef FALLOC_FL_ZERO_RANGE
#define FALLOC_FL_ZERO_RANGE 0x10
#endif
#ifndef FALLOC_FL_INSERT_RANGE
#define FALLOC_FL_INSERT_RANGE 0x20
#endif
#ifndef FALLOC_FL_UNSHARE_RANGE
#define FALLOC_FL_UNSHARE_RANGE 0x40
#endif

#ifndef POSIX_FADV_NORMAL
#define POSIX_FADV_NORMAL 0
#endif
#ifndef POSIX_FADV_RANDOM
#define POSIX_FADV_RANDOM 1
#endif
#ifndef POSIX_FADV_SEQUENTIAL
#define POSIX_FADV_SEQUENTIAL 2
#endif
#ifndef POSIX_FADV_WILLNEED
#define POSIX_FADV_WILLNEED 3
#endif
#ifndef POSIX_FADV_DONTNEED
#define POSIX_FADV_DONTNEED 4
#endif
#ifndef POSIX_FADV_NOREUSE
#define POSIX_FADV_NOREUSE 5
#endif

#ifndef SPLICE_F_MOVE
#define SPLICE_F_MOVE 1
#endif

#ifndef __O_TMPFILE
#define __O_TMPFILE 020000000
#endif

#ifndef RESOLVE_NO_XDEV
#define RESOLVE_NO_XDEV 0x01
#endif
#ifndef RESOLVE_NO_MAGICLINKS
#define RESOLVE_NO_MAGICLINKS 0x02
#endif
#ifndef RESOLVE_NO_SYMLINKS
#define RESOLVE_NO_SYMLINKS 0x04
#endif
#ifndef RESOLVE_BENEATH
#define RESOLVE_BENEATH 0x08
#endif
#ifndef RESOLVE_IN_ROOT
#define RESOLVE_IN_ROOT 0x10
#endif
#ifndef RESOLVE_CACHED
#define RESOLVE_CACHED 0x20
#endif
#ifndef SYS_openat2
#define SYS_openat2 437
#endif

static constexpr uint64_t ALL_OPENAT2_RESOLVE_FLAGS =
    RESOLVE_NO_XDEV | RESOLVE_NO_MAGICLINKS | RESOLVE_NO_SYMLINKS | RESOLVE_BENEATH | RESOLVE_IN_ROOT | RESOLVE_CACHED;

// *Beneath APIs must never degrade into an unconfined openat2: when the caller supplies neither
// RESOLVE_BENEATH nor RESOLVE_IN_ROOT, RESOLVE_BENEATH is forced (the two are mutually exclusive).
[[nodiscard]] constexpr uint64_t EnforceResolveConfinement(uint64_t resolve_flags) noexcept {
    constexpr uint64_t CONFINE_MASK = static_cast<uint64_t>(RESOLVE_BENEATH | RESOLVE_IN_ROOT);
    return (resolve_flags & CONFINE_MASK) != 0 ? resolve_flags : (resolve_flags | RESOLVE_BENEATH);
}

inline void PopulateOpenHow(struct open_how* how, int open_flags, mode_t mode, uint64_t resolve_flags, bool is_direct) {
    std::memset(how, 0, sizeof(*how));
    int eff_flags = is_direct ? (open_flags & ~O_CLOEXEC) : (open_flags | O_CLOEXEC);
    how->flags = static_cast<__u64>(static_cast<uint32_t>(eff_flags));
    bool takes_mode = ((eff_flags & O_CREAT) != 0) || ((eff_flags & __O_TMPFILE) == __O_TMPFILE);
    if ((eff_flags & O_PATH) != 0) {
        takes_mode = false;
    }
    how->mode = takes_mode ? static_cast<__u64>(mode & 07777U) : 0ULL;
    how->resolve = static_cast<__u64>(resolve_flags);
}

#ifndef IORING_SETUP_CQSIZE
#define IORING_SETUP_CQSIZE (1U << 3)
#endif
#ifndef IORING_SETUP_R_DISABLED
#define IORING_SETUP_R_DISABLED (1U << 6)
#endif
#ifndef IORING_SETUP_COOP_TASKRUN
#define IORING_SETUP_COOP_TASKRUN (1U << 8)
#endif
#ifndef IORING_SETUP_TASKRUN_FLAG
#define IORING_SETUP_TASKRUN_FLAG (1U << 9)
#endif
#ifndef IORING_SETUP_SINGLE_ISSUER
#define IORING_SETUP_SINGLE_ISSUER (1U << 12)
#endif
#ifndef IORING_SQ_CQ_OVERFLOW
#define IORING_SQ_CQ_OVERFLOW (1U << 1)
#endif
#ifndef IORING_SQ_TASKRUN
#define IORING_SQ_TASKRUN (1U << 2)
#endif

static constexpr uint32_t DEFAULT_QUEUE_DEPTH = 1024U;
static constexpr uint32_t MID_QUEUE_DEPTH = 512U;
static constexpr uint32_t FALLBACK_QUEUE_DEPTH = 128U;
static constexpr size_t MAX_SPLICE_CHUNK = 1024ULL * 1024ULL;
static constexpr uint64_t MAX_IO_CHUNK = 0x7ffff000ULL;
static constexpr size_t DEFAULT_OPTIMISTIC_READ_SIZE = 64ULL * 1024ULL;
static constexpr int DIRECT_FD_TABLE_SIZE = 1024;
static constexpr size_t MAX_HANDLE_DIRECT_SLOTS = 512ULL;
static constexpr size_t MAX_POOLED_BUFFERS = 512ULL;
static constexpr size_t MAX_POOLED_BYTES = 32ULL * 1024ULL * 1024ULL;
static constexpr size_t OPTIMISTIC_COPY_THRESHOLD = 64ULL * 1024ULL;

static constexpr uint8_t ALLOWED_URING_FS_OPCODES[] = {
    IORING_OP_NOP,
    IORING_OP_READV,
    IORING_OP_WRITEV,
    IORING_OP_FSYNC,
    IORING_OP_READ_FIXED,
    IORING_OP_WRITE_FIXED,
    IORING_OP_ASYNC_CANCEL,
    IORING_OP_FALLOCATE,
    IORING_OP_OPENAT,
    IORING_OP_CLOSE,
    IORING_OP_FILES_UPDATE,
    IORING_OP_STATX,
    IORING_OP_READ,
    IORING_OP_WRITE,
    IORING_OP_FADVISE,
    IORING_OP_OPENAT2,
    IORING_OP_SPLICE,
    IORING_OP_RENAMEAT,
    IORING_OP_UNLINKAT,
    IORING_OP_MKDIRAT,
    IORING_OP_SYMLINKAT,
    IORING_OP_LINKAT,
};

static constexpr uint32_t ALLOWED_URING_FS_OPCODES_COUNT =
    static_cast<uint32_t>(sizeof(ALLOWED_URING_FS_OPCODES) / sizeof(ALLOWED_URING_FS_OPCODES[0]));

static constexpr uint8_t ALLOWED_URING_FS_OPCODES_510[] = {
    IORING_OP_NOP,
    IORING_OP_READV,
    IORING_OP_WRITEV,
    IORING_OP_FSYNC,
    IORING_OP_READ_FIXED,
    IORING_OP_WRITE_FIXED,
    IORING_OP_ASYNC_CANCEL,
    IORING_OP_FALLOCATE,
    IORING_OP_OPENAT,
    IORING_OP_CLOSE,
    IORING_OP_FILES_UPDATE,
    IORING_OP_STATX,
    IORING_OP_READ,
    IORING_OP_WRITE,
    IORING_OP_FADVISE,
    IORING_OP_OPENAT2,
    IORING_OP_SPLICE,
    IORING_OP_RENAMEAT,
    IORING_OP_UNLINKAT,
};

static constexpr uint32_t ALLOWED_URING_FS_OPCODES_510_COUNT =
    static_cast<uint32_t>(sizeof(ALLOWED_URING_FS_OPCODES_510) / sizeof(ALLOWED_URING_FS_OPCODES_510[0]));

// Initializes io_uring using progressive modern kernel flags (CQSIZE 4x + SINGLE_ISSUER +
// COOP_TASKRUN + TASKRUN_FLAG) when supported, gracefully falling back on older kernels.
inline int InitRingWithBestFlags(unsigned depth, struct io_uring* r, unsigned extra_flags = 0) {
    const unsigned flag_attempts[] = {
        extra_flags | IORING_SETUP_CQSIZE | IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_COOP_TASKRUN | IORING_SETUP_TASKRUN_FLAG,
        extra_flags | IORING_SETUP_CQSIZE | IORING_SETUP_COOP_TASKRUN | IORING_SETUP_TASKRUN_FLAG,
        extra_flags | IORING_SETUP_CQSIZE,
    };
    for (unsigned flags : flag_attempts) {
        struct io_uring_params params = {};
        params.flags = flags;
        params.cq_entries = depth * 4U;
        int ret = io_uring_queue_init_params(depth, r, &params);
        if (ret == 0) {
            return 0;
        }
    }
    struct io_uring_params params = {};
    params.flags = extra_flags;
    return io_uring_queue_init_params(depth, r, &params);
}

// Registers an explicit SQE and register-op whitelist on a ring initialized with IORING_SETUP_R_DISABLED,
// then activates the ring via io_uring_enable_rings().
inline int ApplyRingRestrictions(struct io_uring* r, uint32_t* out_allowed_count) {
    static constexpr uint8_t MODERN_REGISTER_OPS[] = {
        IORING_REGISTER_ENABLE_RINGS,
        IORING_REGISTER_FILES,
        IORING_REGISTER_FILES_UPDATE,
        IORING_REGISTER_FILES2,
        IORING_REGISTER_FILES_UPDATE2,
        IORING_REGISTER_BUFFERS,
        IORING_REGISTER_BUFFERS2,
        IORING_REGISTER_BUFFERS_UPDATE,
        IORING_UNREGISTER_BUFFERS,
        IORING_REGISTER_PROBE,
        IORING_REGISTER_SYNC_CANCEL,
    };
    static constexpr uint8_t CORE_REGISTER_OPS[] = {
        IORING_REGISTER_ENABLE_RINGS,
        IORING_REGISTER_FILES,
        IORING_REGISTER_FILES_UPDATE,
        IORING_REGISTER_BUFFERS,
        IORING_UNREGISTER_BUFFERS,
        IORING_REGISTER_PROBE,
    };

    auto try_register = [r](const uint8_t* sqe_ops, uint32_t sqe_count, const uint8_t* reg_ops, size_t reg_count) -> int {
        InplaceVector<struct io_uring_restriction, 64> res;
        size_t total_res = static_cast<size_t>(sqe_count) + reg_count + 1U;
        if (total_res > res.capacity()) return -EINVAL;
        res.resize(total_res);
        std::memset(res.data(), 0, res.size() * sizeof(struct io_uring_restriction));
        size_t idx = 0;
        for (uint32_t i = 0; i < sqe_count; ++i) {
            res[idx].opcode = IORING_RESTRICTION_SQE_OP;
            res[idx].sqe_op = sqe_ops[i];
            idx++;
        }
        for (size_t i = 0; i < reg_count; ++i) {
            res[idx].opcode = IORING_RESTRICTION_REGISTER_OP;
            res[idx].register_op = reg_ops[i];
            idx++;
        }
        res[idx].opcode = IORING_RESTRICTION_SQE_FLAGS_ALLOWED;
        res[idx].sqe_flags = static_cast<__u8>(
            IOSQE_FIXED_FILE | IOSQE_IO_LINK | IOSQE_IO_HARDLINK | IOSQE_IO_DRAIN | IOSQE_ASYNC
        );
        idx++;
        return io_uring_register_restrictions(r, res.data(), static_cast<unsigned int>(res.size()));
    };

    uint32_t registered_count = ALLOWED_URING_FS_OPCODES_COUNT;
    int ret = try_register(
        ALLOWED_URING_FS_OPCODES, ALLOWED_URING_FS_OPCODES_COUNT,
        MODERN_REGISTER_OPS, sizeof(MODERN_REGISTER_OPS) / sizeof(MODERN_REGISTER_OPS[0])
    );
    if (ret == -EINVAL) {
        ret = try_register(
            ALLOWED_URING_FS_OPCODES, ALLOWED_URING_FS_OPCODES_COUNT,
            CORE_REGISTER_OPS, sizeof(CORE_REGISTER_OPS) / sizeof(CORE_REGISTER_OPS[0])
        );
    }
    if (ret == -EINVAL) {
        registered_count = ALLOWED_URING_FS_OPCODES_510_COUNT;
        ret = try_register(
            ALLOWED_URING_FS_OPCODES_510, ALLOWED_URING_FS_OPCODES_510_COUNT,
            CORE_REGISTER_OPS, sizeof(CORE_REGISTER_OPS) / sizeof(CORE_REGISTER_OPS[0])
        );
    }
    if (ret < 0) {
        if (out_allowed_count) *out_allowed_count = 0;
        return ret;
    }
    if (out_allowed_count) *out_allowed_count = registered_count;
    return io_uring_enable_rings(r);
}

// Probes once on a freshly initialized idle ring whether disallowed socket opcodes are blocked (-EACCES).
inline void ProbeDisallowedOpcodeIdle(struct io_uring* r, bool* out_restricted, int* out_errno) {
    if (!r) {
        if (out_restricted) *out_restricted = false;
        if (out_errno) *out_errno = -ENOSYS;
        return;
    }
    static constexpr uint8_t PROBE_OP_SOCKET = 45;
    struct io_uring_sqe* sqe = io_uring_get_sqe(r);
    if (!sqe) {
        if (out_restricted) *out_restricted = false;
        if (out_errno) *out_errno = -EAGAIN;
        return;
    }
    io_uring_prep_rw(PROBE_OP_SOCKET, sqe, AF_UNSPEC, nullptr, static_cast<unsigned>(0), static_cast<__u64>(SOCK_STREAM));
    io_uring_sqe_set_data64(sqe, 0ULL);

    int sub_ret;
    do {
        sub_ret = io_uring_submit_and_wait(r, 1);
    } while (sub_ret == -EINTR);

    if (sub_ret < 0) {
        if (out_restricted) *out_restricted = false;
        if (out_errno) *out_errno = sub_ret;
        return;
    }

    int res = -EIO;
    struct io_uring_cqe* cqe = nullptr;
    int wait_ret;
    do {
        wait_ret = io_uring_wait_cqe(r, &cqe);
    } while (wait_ret == -EINTR);

    if (wait_ret == 0 && cqe != nullptr) {
        res = cqe->res;
        io_uring_cqe_seen(r, cqe);
    } else if (wait_ret < 0) {
        res = wait_ret;
    }
    if (res >= 0) {
        close(res);
    }
    if (out_restricted) *out_restricted = (res == -EACCES);
    if (out_errno) *out_errno = res;
}

// Teardown guard: io_uring_queue_exit() tears the kernel context down asynchronously, so io-wq workers
// may still DMA into user buffers after close(). Submits every pending SQE plus an ASYNC_CANCEL(ANY),
// then reaps CQEs until all `in_flight` completions arrived or `timeout_ms` elapsed.
// Returns true only when the ring is fully quiescent and request buffers are safe to free.
inline bool DrainRingForShutdown(struct io_uring* r, uint32_t in_flight, int timeout_ms) {
    if (!r || in_flight == 0) return true;
    static constexpr __u64 SHUTDOWN_CANCEL_TAG = ~0ULL;
    struct io_uring_sqe* sqe = io_uring_get_sqe(r);
    if (!sqe) {
        io_uring_submit(r);
        sqe = io_uring_get_sqe(r);
    }
    uint32_t expected = in_flight;
    if (sqe) {
        io_uring_prep_cancel64(sqe, 0, IORING_ASYNC_CANCEL_ANY);
        io_uring_sqe_set_data64(sqe, SHUTDOWN_CANCEL_TAG);
        expected++;
    }
    int sret;
    do {
        sret = io_uring_submit(r);
    } while (sret == -EINTR);
    if (sret < 0) return false;

    struct timespec now{};
    clock_gettime(CLOCK_MONOTONIC, &now);
    const int64_t deadline_ns = static_cast<int64_t>(now.tv_sec) * 1000000000LL + now.tv_nsec +
        static_cast<int64_t>(timeout_ms) * 1000000LL;
    while (expected > 0) {
        clock_gettime(CLOCK_MONOTONIC, &now);
        int64_t left_ns = deadline_ns - (static_cast<int64_t>(now.tv_sec) * 1000000000LL + now.tv_nsec);
        if (left_ns <= 0) return false;
        struct __kernel_timespec ts{};
        ts.tv_sec = left_ns / 1000000000LL;
        ts.tv_nsec = left_ns % 1000000000LL;
        struct io_uring_cqe* cqe = nullptr;
        int wret = io_uring_wait_cqe_timeout(r, &cqe, &ts);
        if (wret == -EINTR) continue;
        if (wret < 0 || cqe == nullptr) return false;
        unsigned head = 0;
        unsigned seen = 0;
        io_uring_for_each_cqe(r, head, cqe) {
            seen++;
        }
        io_uring_cq_advance(r, seen);
        expected = (seen >= expected) ? 0U : (expected - seen);
    }
    return true;
}

inline bool RingHasCqOverflow(const struct io_uring* r) {
    if (!r || !r->sq.kflags) {
        return false;
    }
    return (__atomic_load_n(r->sq.kflags, __ATOMIC_RELAXED) & IORING_SQ_CQ_OVERFLOW) != 0;
}

inline bool RingNeedsTaskRun(const struct io_uring* r) {
    if (!r || !r->sq.kflags) {
        return false;
    }
    return (__atomic_load_n(r->sq.kflags, __ATOMIC_RELAXED) & IORING_SQ_TASKRUN) != 0;
}

inline Napi::Object CreateErrnoError(
    Napi::Env env,
    int pos_errno,
    const char* syscall,
    std::string_view path,
    std::string_view dest_path = {}
) {
    int uv_err = -pos_errno;
    char code_buf[64];
    const char* code = uv_err_name_r(uv_err, code_buf, sizeof(code_buf));
    const char* msg = uv_strerror(uv_err);

    std::string fullMsg = std::string(code) + ": " + msg + ", " + syscall;
    if (!path.empty()) {
        fullMsg.append(" '");
        fullMsg.append(path);
        fullMsg.push_back('\'');
    }
    if (!dest_path.empty()) {
        fullMsg.append(" -> '");
        fullMsg.append(dest_path);
        fullMsg.push_back('\'');
    }

    Napi::Error err = Napi::Error::New(env, fullMsg);
    Napi::Object obj = err.Value();
    obj.Set("errno", Napi::Number::New(env, uv_err));
    obj.Set("code", Napi::String::New(env, code));
    obj.Set("syscall", Napi::String::New(env, syscall));
    if (!path.empty()) {
        obj.Set("path", Napi::String::New(env, path.data(), path.size()));
    }
    if (!dest_path.empty()) {
        obj.Set("dest", Napi::String::New(env, dest_path.data(), dest_path.size()));
    }
    return obj;
}

inline bool CheckAccessPermissions(const struct statx& stx, int mode, uid_t ring_euid, gid_t ring_egid) {
    int req_bits = mode & (R_OK | W_OK | X_OK);
    if (req_bits == 0) {
        return true;
    }
    if (ring_euid == 0) {
        if ((req_bits & X_OK) && !S_ISDIR(stx.stx_mode)) {
            return (stx.stx_mode & 0111) != 0;
        }
        return true;
    }

    int granted = 0;
    if (stx.stx_uid == ring_euid) {
        granted = (stx.stx_mode >> 6) & 7;
    } else if (stx.stx_gid == ring_egid) {
        granted = (stx.stx_mode >> 3) & 7;
    } else {
        bool in_group = false;
        int ngroups = getgroups(0, nullptr);
        if (ngroups > 0) {
            std::vector<gid_t> groups(static_cast<size_t>(ngroups));
            int actual = getgroups(ngroups, groups.data());
            for (int i = 0; i < actual; ++i) {
                if (groups[static_cast<size_t>(i)] == stx.stx_gid) {
                    in_group = true;
                    break;
                }
            }
        }
        if (in_group) {
            granted = (stx.stx_mode >> 3) & 7;
        } else {
            granted = stx.stx_mode & 7;
        }
    }

    int needed = 0;
    if (req_bits & R_OK) needed |= 4;
    if (req_bits & W_OK) needed |= 2;
    if (req_bits & X_OK) needed |= 1;

    return (granted & needed) == needed;
}

[[nodiscard]] static inline double TimespecToMs(int64_t sec, int64_t nsec) noexcept {
    return static_cast<double>(sec) * 1000.0 + static_cast<double>(nsec) / 1e6;
}

static inline void PrepOpenDirectSqe(
    struct io_uring_sqe* sqe,
    bool use_openat2,
    int dir_fd,
    const char* path,
    int open_flags,
    mode_t mode,
    uint64_t resolve_flags,
    struct open_how* how,
    unsigned file_index
) noexcept {
    int direct_flags = open_flags & ~O_CLOEXEC;
    if (use_openat2) {
        PopulateOpenHow(how, direct_flags, mode, resolve_flags, true);
        io_uring_prep_openat2_direct(sqe, dir_fd, path, how, file_index);
    } else {
        io_uring_prep_openat_direct(sqe, dir_fd, path, direct_flags, mode, file_index);
    }
}

inline Napi::Object BuildStatObject(Napi::Env env, const struct statx& stx) {
    Napi::Object obj = Napi::Object::New(env);
    obj.Set("dev", Napi::Number::New(env, static_cast<double>(makedev(stx.stx_dev_major, stx.stx_dev_minor))));
    obj.Set("rdev", Napi::Number::New(env, static_cast<double>(makedev(stx.stx_rdev_major, stx.stx_rdev_minor))));
    obj.Set("size", Napi::Number::New(env, static_cast<double>(stx.stx_size)));
    obj.Set("mode", Napi::Number::New(env, stx.stx_mode));
    obj.Set("uid", Napi::Number::New(env, stx.stx_uid));
    obj.Set("gid", Napi::Number::New(env, stx.stx_gid));
    obj.Set("ino", Napi::Number::New(env, static_cast<double>(stx.stx_ino)));
    obj.Set("nlink", Napi::Number::New(env, stx.stx_nlink));
    obj.Set("blksize", Napi::Number::New(env, stx.stx_blksize));
    obj.Set("blocks", Napi::Number::New(env, static_cast<double>(stx.stx_blocks)));

    double atimeMs = TimespecToMs(stx.stx_atime.tv_sec, stx.stx_atime.tv_nsec);
    double mtimeMs = TimespecToMs(stx.stx_mtime.tv_sec, stx.stx_mtime.tv_nsec);
    double ctimeMs = TimespecToMs(stx.stx_ctime.tv_sec, stx.stx_ctime.tv_nsec);
    double btimeMs = (stx.stx_mask & STATX_BTIME)
        ? TimespecToMs(stx.stx_btime.tv_sec, stx.stx_btime.tv_nsec)
        : ctimeMs;

    obj.Set("atimeMs", Napi::Number::New(env, atimeMs));
    obj.Set("mtimeMs", Napi::Number::New(env, mtimeMs));
    obj.Set("ctimeMs", Napi::Number::New(env, ctimeMs));
    obj.Set("birthtimeMs", Napi::Number::New(env, btimeMs));

    obj.Set("isFile", Napi::Boolean::New(env, S_ISREG(stx.stx_mode)));
    obj.Set("isDirectory", Napi::Boolean::New(env, S_ISDIR(stx.stx_mode)));
    obj.Set("isSymbolicLink", Napi::Boolean::New(env, S_ISLNK(stx.stx_mode)));
    return obj;
}

#endif // URING_FS_INTERNAL_URING_COMPAT_HPP

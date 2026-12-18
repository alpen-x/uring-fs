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

#ifndef IORING_OP_FTRUNCATE
#define IORING_OP_FTRUNCATE 55
#endif
#ifndef IORING_SETUP_ATTACH_WQ
#define IORING_SETUP_ATTACH_WQ (1U << 5)
#endif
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

#include "napi_error_stat.hpp"

#endif // URING_FS_INTERNAL_URING_COMPAT_HPP

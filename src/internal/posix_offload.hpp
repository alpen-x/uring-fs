#ifndef URING_FS_INTERNAL_POSIX_OFFLOAD_HPP
#define URING_FS_INTERNAL_POSIX_OFFLOAD_HPP

#include "tree_mutation_ops.hpp"
#include <cmath>
#include <climits>

template <typename Fn>
static inline auto RetryEintr(Fn&& fn) {
    decltype(fn()) rc;
    do {
        rc = fn();
    } while (rc < 0 && errno == EINTR);
    return rc;
}

static inline struct timespec DoubleSecToTimespec(double sec) {
    struct timespec ts{};
    if (!std::isfinite(sec)) {
        ts.tv_nsec = UTIME_OMIT;
        return ts;
    }
    double whole = std::floor(sec);
    double frac = sec - whole;
    long nsec = static_cast<long>(std::llround(frac * 1e9));
    if (nsec >= 1000000000L) {
        whole += 1.0;
        nsec -= 1000000000L;
    } else if (nsec < 0L) {
        nsec = 0L;
    }
    static constexpr double kMinTimeSec = (sizeof(time_t) >= 8) ? -6.7e16 : -2147483648.0;
    static constexpr double kMaxTimeSec = (sizeof(time_t) >= 8) ? 6.7e16 : 2147483647.0;
    if (whole < kMinTimeSec) whole = kMinTimeSec;
    else if (whole > kMaxTimeSec) whole = kMaxTimeSec;
    ts.tv_sec = static_cast<time_t>(whole);
    ts.tv_nsec = nsec;
    return ts;
}

static inline int ReadlinkToString(const char* path, std::string* out) {
    char stack_buf[4096];
    ssize_t r = ::readlink(path, stack_buf, sizeof(stack_buf));
    if (r < 0) return errno;
    if (static_cast<size_t>(r) < sizeof(stack_buf)) {
        out->assign(stack_buf, static_cast<size_t>(r));
        return 0;
    }
    size_t cap = 8192;
    while (true) {
        std::vector<char> buf(cap);
        r = ::readlink(path, buf.data(), cap);
        if (r < 0) return errno;
        if (static_cast<size_t>(r) < cap || cap >= 1048576ULL) {
            out->assign(buf.data(), static_cast<size_t>(r));
            return 0;
        }
        cap *= 2ULL;
    }
}

static inline int RealpathToString(const char* path, std::string* out) {
#ifdef PATH_MAX
    char stack_buf[PATH_MAX];
#else
    char stack_buf[4096];
#endif
    char* rp = ::realpath(path, stack_buf);
    if (rp != nullptr) {
        out->assign(rp);
        return 0;
    }
    if (errno == ENAMETOOLONG) {
        char* heap_rp = ::realpath(path, nullptr);
        if (heap_rp != nullptr) {
            out->assign(heap_rp);
            std::free(heap_rp);
            return 0;
        }
    }
    return errno;
}

static inline void RunShardPosixPathBatch(uint32_t shard_id, ShardedBatchJob* job, bool is_realpath) {
    for (size_t i = 0; i < job->items.size(); ++i) {
        BatchFileItem& item = job->items[i];
        if (item.target_shard != shard_id) continue;
        item.saved_errno = is_realpath
            ? RealpathToString(item.path.c_str(), &item.owned_utf8)
            : ReadlinkToString(item.path.c_str(), &item.owned_utf8);
    }
}

static inline void RunShardPosix(
    uint32_t shard_id,
    ShardWorker& w,
    ShardedBatchJob* job,
    const std::atomic<bool>& stop_flag
) {
    uint64_t sqes = 0;
    uint64_t submits = 0;
    uint64_t cqes = 0;

    auto& pp = job->posix_payload();
    auto set_errno_if_neg = [&](int rc) {
        if (rc < 0) job->job_errno = errno;
    };

    switch (pp.op) {
        case PosixOffloadOp::Truncate:
            pp.syscall_name = "truncate";
            set_errno_if_neg(RetryEintr([&]() {
                return ::truncate(pp.path.c_str(), static_cast<off_t>(pp.len));
            }));
            break;
        case PosixOffloadOp::Ftruncate:
            pp.syscall_name = "ftruncate";
            set_errno_if_neg(RetryEintr([&]() {
                return ::ftruncate(pp.fd, static_cast<off_t>(pp.len));
            }));
            break;
        case PosixOffloadOp::Readlink: {
            pp.syscall_name = "readlink";
            job->job_errno = ReadlinkToString(pp.path.c_str(), &pp.result_str);
            break;
        }
        case PosixOffloadOp::Realpath: {
            pp.syscall_name = "realpath";
            job->job_errno = RealpathToString(pp.path.c_str(), &pp.result_str);
            break;
        }
        case PosixOffloadOp::ReadlinkBatch:
            RunShardPosixPathBatch(shard_id, job, false);
            break;
        case PosixOffloadOp::RealpathBatch:
            RunShardPosixPathBatch(shard_id, job, true);
            break;
        case PosixOffloadOp::Chmod:
            pp.syscall_name = "chmod";
            set_errno_if_neg(RetryEintr([&]() {
                return ::chmod(pp.path.c_str(), pp.mode);
            }));
            break;
        case PosixOffloadOp::Fchmod:
            pp.syscall_name = "fchmod";
            set_errno_if_neg(RetryEintr([&]() {
                return ::fchmod(pp.fd, pp.mode);
            }));
            break;
        case PosixOffloadOp::Chown:
            pp.syscall_name = "chown";
            set_errno_if_neg(RetryEintr([&]() {
                return ::chown(pp.path.c_str(), pp.uid, pp.gid);
            }));
            break;
        case PosixOffloadOp::Fchown:
            pp.syscall_name = "fchown";
            set_errno_if_neg(RetryEintr([&]() {
                return ::fchown(pp.fd, pp.uid, pp.gid);
            }));
            break;
        case PosixOffloadOp::Lchown:
            pp.syscall_name = "lchown";
            set_errno_if_neg(RetryEintr([&]() {
                return ::lchown(pp.path.c_str(), pp.uid, pp.gid);
            }));
            break;
        case PosixOffloadOp::Utimes: {
            pp.syscall_name = "utime";
            struct timespec ts[2] = {
                DoubleSecToTimespec(pp.atime_sec),
                DoubleSecToTimespec(pp.mtime_sec),
            };
            set_errno_if_neg(RetryEintr([&]() {
                return utimensat(AT_FDCWD, pp.path.c_str(), ts, 0);
            }));
            break;
        }
        case PosixOffloadOp::Futimes: {
            pp.syscall_name = "futime";
            struct timespec ts[2] = {
                DoubleSecToTimespec(pp.atime_sec),
                DoubleSecToTimespec(pp.mtime_sec),
            };
            set_errno_if_neg(RetryEintr([&]() {
                return futimens(pp.fd, ts);
            }));
            break;
        }
        case PosixOffloadOp::Lutimes: {
            pp.syscall_name = "lutime";
            struct timespec ts[2] = {
                DoubleSecToTimespec(pp.atime_sec),
                DoubleSecToTimespec(pp.mtime_sec),
            };
            set_errno_if_neg(RetryEintr([&]() {
                return utimensat(AT_FDCWD, pp.path.c_str(), ts, AT_SYMLINK_NOFOLLOW);
            }));
            break;
        }
        case PosixOffloadOp::Mkdtemp: {
            pp.syscall_name = "mkdtemp";
            std::string tmpl = pp.path + "XXXXXX";
            std::vector<char> buf(tmpl.begin(), tmpl.end());
            buf.push_back('\0');
            if (::mkdtemp(buf.data()) == nullptr) {
                job->job_errno = errno;
            } else {
                pp.result_str.assign(buf.data());
            }
            break;
        }
        case PosixOffloadOp::Rm:
            RmRecursiveOnShard(w, job, &sqes, &submits, &cqes, stop_flag);
            break;
        case PosixOffloadOp::MkdirRecursive:
            pp.syscall_name = "mkdir";
            job->job_errno = MkdirRecursiveOnShard(pp.path, pp.mode, &pp.result_str);
            pp.has_result = !pp.result_str.empty();
            break;
    }

    job->AddRingMetrics(sqes, submits, cqes);
}

#endif // URING_FS_INTERNAL_POSIX_OFFLOAD_HPP

#ifndef URING_FS_INTERNAL_POSIX_OFFLOAD_HPP
#define URING_FS_INTERNAL_POSIX_OFFLOAD_HPP

#include "dir_ops.hpp"
#include <cmath>
#include <climits>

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

static inline int UnlinkFilesBatchOnRing(
    ShardWorker& w,
    int dfd,
    const std::vector<std::string>& names,
    bool force,
    uint64_t* sqes,
    uint64_t* submits,
    uint64_t* cqes,
    const std::atomic<bool>& stop_flag
) {
    if (names.empty()) return 0;

    auto fallback_one = [&](const std::string& name) -> int {
        if (unlinkat(dfd, name.c_str(), 0) < 0) {
            if (errno == ENOENT && force) return 0;
            return errno;
        }
        return 0;
    };

    if (!w.ring_ok) {
        for (const auto& name : names) {
            int err = fallback_one(name);
            if (err != 0) return err;
        }
        return 0;
    }

    size_t slot_item[SHARD_MAX_CHAINS]{};
    uint32_t free_slots[SHARD_MAX_CHAINS];
    uint32_t free_top = SHARD_MAX_CHAINS;
    for (uint32_t s = 0; s < SHARD_MAX_CHAINS; ++s) {
        free_slots[s] = SHARD_MAX_CHAINS - 1U - s;
    }

    size_t cursor = 0;
    size_t completed = 0;
    size_t total = names.size();
    uint32_t in_flight = 0;
    int first_err = 0;

    while (completed < total) {
        while (cursor < total && free_top > 0 && io_uring_sq_space_left(&w.ring) >= 1) {
            uint32_t slot = free_slots[--free_top];
            size_t idx = cursor++;
            slot_item[slot] = idx;
            struct io_uring_sqe* sqe = io_uring_get_sqe(&w.ring);
            io_uring_prep_unlinkat(sqe, dfd, names[idx].c_str(), 0);
            io_uring_sqe_set_data64(sqe, slot);
            (*sqes)++;
            in_flight++;
        }

        unsigned wait_nr = (cursor >= total) ? in_flight : (in_flight >= 16U ? 16U : in_flight);
        if (wait_nr == 0U) wait_nr = 1U;

        int sret = -EINTR;
        while ((sret = io_uring_submit_and_wait(&w.ring, wait_nr)) == -EINTR) {
            if (stop_flag.load(std::memory_order_acquire)) break;
        }
        if (sret < 0) {
            int fatal_err = (sret == -EINTR) ? ECANCELED : -sret;
            if (first_err == 0) first_err = fatal_err;
            break;
        }
        (*submits)++;

        struct io_uring_cqe* cqe = nullptr;
        unsigned head = 0;
        unsigned count = 0;
        io_uring_for_each_cqe(&w.ring, head, cqe) {
            count++;
            (*cqes)++;
            uint32_t slot = static_cast<uint32_t>(io_uring_cqe_get_data64(cqe));
            size_t idx = slot_item[slot];
            if (cqe->res < 0) {
                int err = -cqe->res;
                if (err == EAGAIN || err == EINTR || err == ENOSYS) {
                    err = fallback_one(names[idx]);
                } else if (err == ENOENT && force) {
                    err = 0;
                }
                if (err != 0 && first_err == 0) {
                    first_err = err;
                }
            }
            free_slots[free_top++] = slot;
            completed++;
        }
        if (count > 0) {
            io_uring_cq_advance(&w.ring, count);
            in_flight = (count >= in_flight) ? 0U : (in_flight - count);
        }
    }
    return first_err;
}

static inline void RmRecursiveOnShard(
    ShardWorker& w,
    ShardedBatchJob* job,
    uint64_t* sqes,
    uint64_t* submits,
    uint64_t* cqes,
    const std::atomic<bool>& stop_flag
) {
    const std::string& target = job->dir_path;
    bool recursive = job->posix_recursive;
    bool force = job->posix_force;

    if (!recursive || !job->walk) {
        struct stat st{};
        if (lstat(target.c_str(), &st) < 0) {
            job->job_errno = (errno == ENOENT && force) ? 0 : errno;
            return;
        }
        if (!S_ISDIR(st.st_mode)) {
            if (unlink(target.c_str()) < 0) {
                job->job_errno = (errno == ENOENT && force) ? 0 : errno;
                return;
            }
            job->job_errno = 0;
            return;
        }
        job->job_errno = EISDIR;
        return;
    }

    ParallelWalkState& walk = *job->walk;
    {
        std::lock_guard<std::mutex> lk(walk.mtx);
        if (!walk.init_done) {
            struct stat st{};
            if (lstat(target.c_str(), &st) < 0) {
                int err = errno;
                if (err == ENOENT && force) {
                    walk.early_done = true;
                } else {
                    walk.init_errno = err;
                    walk.early_done = true;
                }
            } else if (!S_ISDIR(st.st_mode)) {
                if (unlink(target.c_str()) < 0 && !(errno == ENOENT && force)) {
                    walk.init_errno = errno;
                }
                walk.early_done = true;
            } else {
                walk.root_fd.fd = open(target.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
                if (walk.root_fd.fd < 0) {
                    int err = errno;
                    if (!(err == ENOENT && force)) {
                        walk.init_errno = err;
                    }
                    walk.early_done = true;
                } else {
                    walk.pending_dirs.emplace_back();
                }
            }
            walk.init_done = true;
            walk.cv.notify_all();
        }
    }

    std::string cur_rel;
    std::vector<std::string> discovered;
    std::vector<std::string> file_names;

    while (PopNextWalkDir(walk, stop_flag, &cur_rel)) {
        ScopedFd dfd(cur_rel.empty()
            ? fcntl(walk.root_fd.fd, F_DUPFD_CLOEXEC, 0)
            : OpenSubdirBeneathNoSymlinks(walk.root_fd.fd, cur_rel));
        if (dfd.fd < 0) {
            int err = errno;
            if (force && (err == ENOENT || err == ENOTDIR)) {
                FinishWalkDir(walk, discovered, true);
                continue;
            }
            RecordWalkError(walk, err);
            FinishWalkDir(walk, discovered, true);
            break;
        }

        file_names.clear();
        discovered.clear();
        int scan_err = ReadDirEntriesGetdents64(w, dfd.fd, [&](const char* name, uint8_t dtype) {
            if (dtype == DT_UNKNOWN) {
                struct stat est{};
                if (fstatat(dfd.fd, name, &est, AT_SYMLINK_NOFOLLOW) == 0) {
                    dtype = ModeToDirentType(est.st_mode);
                }
            }
            if (dtype == DT_DIR) {
                discovered.push_back(
                    cur_rel.empty()
                        ? std::string(name)
                        : (cur_rel + "/" + name)
                );
            } else {
                file_names.emplace_back(name);
            }
        });
        if (scan_err != 0) {
            RecordWalkError(walk, scan_err);
            FinishWalkDir(walk, discovered, true);
            break;
        }

        int unlink_err = UnlinkFilesBatchOnRing(
            w, dfd.fd, file_names, force, sqes, submits, cqes, stop_flag
        );
        dfd = ScopedFd();
        if (unlink_err != 0) {
            RecordWalkError(walk, unlink_err);
            FinishWalkDir(walk, discovered, true);
            break;
        }
        FinishWalkDir(walk, discovered, true);
    }

    if (walk.finished_shards.fetch_add(1, std::memory_order_acq_rel) < SHARD_COUNT - 1U) {
        return;
    }

    if (walk.init_errno != 0) {
        job->job_errno = walk.init_errno;
        return;
    }
    int walk_err = walk.first_err.load(std::memory_order_acquire);
    if (walk_err != 0) {
        job->job_errno = walk_err;
        return;
    }
    if (walk.early_done || walk.root_fd.fd < 0) {
        return;
    }

    std::sort(walk.rm_subdirs.begin(), walk.rm_subdirs.end(), [](const std::string& a, const std::string& b) {
        size_t da = static_cast<size_t>(std::count(a.begin(), a.end(), '/'));
        size_t db = static_cast<size_t>(std::count(b.begin(), b.end(), '/'));
        if (da != db) return da > db;
        return a > b;
    });

    for (const std::string& rel : walk.rm_subdirs) {
        size_t slash = rel.rfind('/');
        if (slash == std::string::npos) {
            if (unlinkat(walk.root_fd.fd, rel.c_str(), AT_REMOVEDIR) < 0) {
                if (!(force && errno == ENOENT)) {
                    job->job_errno = errno;
                    return;
                }
            }
        } else {
            std::string parent_rel = rel.substr(0, slash);
            std::string base_name = rel.substr(slash + 1);
            ScopedFd pfd(OpenSubdirBeneathNoSymlinks(walk.root_fd.fd, parent_rel));
            if (pfd.fd < 0) {
                if (!(force && errno == ENOENT)) {
                    job->job_errno = errno;
                    return;
                }
                continue;
            }
            if (unlinkat(pfd.fd, base_name.c_str(), AT_REMOVEDIR) < 0) {
                if (!(force && errno == ENOENT)) {
                    job->job_errno = errno;
                    return;
                }
            }
        }
    }

    walk.root_fd = ScopedFd();
    if (rmdir(target.c_str()) < 0) {
        if (!(force && errno == ENOENT)) {
            job->job_errno = errno;
            return;
        }
    }
}

static inline int MkdirRecursiveOnShard(
    const std::string& target,
    mode_t mode,
    std::string* first_created
) {
    first_created->clear();
    if (target.empty()) return ENOENT;
    if (::mkdir(target.c_str(), mode) == 0) {
        *first_created = target;
        return 0;
    }
    if (errno == EEXIST) {
        struct stat st{};
        if (::stat(target.c_str(), &st) == 0) {
            return S_ISDIR(st.st_mode) ? 0 : EEXIST;
        }
        return (errno == ELOOP) ? ELOOP : EEXIST;
    }
    if (errno != ENOENT) {
        return errno;
    }

    size_t len = target.size();
    while (len > 1 && target[len - 1] == '/') {
        len--;
    }
    std::string cur;
    cur.reserve(len);
    size_t pos = 0;
    if (target[0] == '/') {
        cur.push_back('/');
        pos = 1;
    }
    while (pos < len) {
        size_t slash = target.find('/', pos);
        size_t seg_end = (slash == std::string::npos || slash >= len) ? len : slash;
        if (seg_end > pos) {
            if (cur.size() > 1 || (cur.size() == 1 && cur[0] != '/')) {
                cur.push_back('/');
            }
            cur.append(target, pos, seg_end - pos);
            if (::mkdir(cur.c_str(), mode) == 0) {
                if (first_created->empty()) {
                    *first_created = cur;
                }
            } else if (errno == EEXIST) {
                struct stat st{};
                if (::stat(cur.c_str(), &st) == 0) {
                    if (!S_ISDIR(st.st_mode)) {
                        return (seg_end == len) ? EEXIST : ENOTDIR;
                    }
                } else {
                    return (errno == ELOOP) ? ELOOP : ((seg_end == len) ? EEXIST : ENOTDIR);
                }
            } else {
                return errno;
            }
        }
        if (slash == std::string::npos || slash >= len) break;
        pos = slash + 1;
    }
    return 0;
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

    auto set_errno_if_neg = [&](int rc) {
        if (rc < 0) job->job_errno = errno;
    };

    switch (job->posix_op) {
        case POSIX_OP_TRUNCATE:
            job->posix_syscall_name = "truncate";
            set_errno_if_neg(::truncate(job->dir_path.c_str(), static_cast<off_t>(job->posix_len)));
            break;
        case POSIX_OP_FTRUNCATE:
            job->posix_syscall_name = "ftruncate";
            set_errno_if_neg(::ftruncate(job->posix_fd, static_cast<off_t>(job->posix_len)));
            break;
        case POSIX_OP_READLINK: {
            job->posix_syscall_name = "readlink";
            job->job_errno = ReadlinkToString(job->dir_path.c_str(), &job->posix_result_str);
            break;
        }
        case POSIX_OP_REALPATH: {
            job->posix_syscall_name = "realpath";
            job->job_errno = RealpathToString(job->dir_path.c_str(), &job->posix_result_str);
            break;
        }
        case POSIX_OP_READLINK_BATCH:
            RunShardPosixPathBatch(shard_id, job, false);
            break;
        case POSIX_OP_REALPATH_BATCH:
            RunShardPosixPathBatch(shard_id, job, true);
            break;
        case POSIX_OP_CHMOD:
            job->posix_syscall_name = "chmod";
            set_errno_if_neg(::chmod(job->dir_path.c_str(), job->mode));
            break;
        case POSIX_OP_FCHMOD:
            job->posix_syscall_name = "fchmod";
            set_errno_if_neg(::fchmod(job->posix_fd, job->mode));
            break;
        case POSIX_OP_CHOWN:
            job->posix_syscall_name = "chown";
            set_errno_if_neg(::chown(job->dir_path.c_str(), job->posix_uid, job->posix_gid));
            break;
        case POSIX_OP_FCHOWN:
            job->posix_syscall_name = "fchown";
            set_errno_if_neg(::fchown(job->posix_fd, job->posix_uid, job->posix_gid));
            break;
        case POSIX_OP_LCHOWN:
            job->posix_syscall_name = "lchown";
            set_errno_if_neg(::lchown(job->dir_path.c_str(), job->posix_uid, job->posix_gid));
            break;
        case POSIX_OP_UTIMES: {
            job->posix_syscall_name = "utime";
            struct timespec ts[2] = {
                DoubleSecToTimespec(job->posix_atime_sec),
                DoubleSecToTimespec(job->posix_mtime_sec),
            };
            set_errno_if_neg(utimensat(AT_FDCWD, job->dir_path.c_str(), ts, 0));
            break;
        }
        case POSIX_OP_FUTIMES: {
            job->posix_syscall_name = "futime";
            struct timespec ts[2] = {
                DoubleSecToTimespec(job->posix_atime_sec),
                DoubleSecToTimespec(job->posix_mtime_sec),
            };
            set_errno_if_neg(futimens(job->posix_fd, ts));
            break;
        }
        case POSIX_OP_LUTIMES: {
            job->posix_syscall_name = "lutime";
            struct timespec ts[2] = {
                DoubleSecToTimespec(job->posix_atime_sec),
                DoubleSecToTimespec(job->posix_mtime_sec),
            };
            set_errno_if_neg(utimensat(AT_FDCWD, job->dir_path.c_str(), ts, AT_SYMLINK_NOFOLLOW));
            break;
        }
        case POSIX_OP_MKDTEMP: {
            job->posix_syscall_name = "mkdtemp";
            std::string tmpl = job->dir_path + "XXXXXX";
            std::vector<char> buf(tmpl.begin(), tmpl.end());
            buf.push_back('\0');
            if (::mkdtemp(buf.data()) == nullptr) {
                job->job_errno = errno;
            } else {
                job->posix_result_str.assign(buf.data());
            }
            break;
        }
        case POSIX_OP_RM:
            RmRecursiveOnShard(w, job, &sqes, &submits, &cqes, stop_flag);
            break;
        case POSIX_OP_MKDIR_RECURSIVE:
            job->posix_syscall_name = "mkdir";
            job->job_errno = MkdirRecursiveOnShard(job->dir_path, job->mode, &job->posix_result_str);
            job->posix_has_result = !job->posix_result_str.empty();
            break;
    }

    job->total_sqes.fetch_add(sqes, std::memory_order_relaxed);
    job->total_submits.fetch_add(submits, std::memory_order_relaxed);
    job->total_cqes.fetch_add(cqes, std::memory_order_relaxed);
}

#endif // URING_FS_INTERNAL_POSIX_OFFLOAD_HPP

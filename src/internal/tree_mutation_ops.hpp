#ifndef URING_FS_INTERNAL_TREE_MUTATION_OPS_HPP
#define URING_FS_INTERNAL_TREE_MUTATION_OPS_HPP

#include "dir_ops.hpp"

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

    int first_err = 0;
    RunRingItemBatch(
        w,
        names.size(),
        stop_flag,
        sqes,
        submits,
        cqes,
        [&](struct io_uring_sqe* sqe, uint32_t /*slot*/, size_t idx) {
            io_uring_prep_unlinkat(sqe, dfd, names[idx].c_str(), 0);
        },
        [&](uint32_t /*slot*/, size_t idx, int res) {
            if (res >= 0) return;
            int err = -res;
            if (IsRetryableRingErrno(err)) {
                err = fallback_one(names[idx]);
            } else if (err == ENOENT && force) {
                err = 0;
            }
            if (err != 0 && first_err == 0) {
                first_err = err;
            }
        },
        [&](size_t /*idx*/, int fatal_err) {
            if (first_err == 0) first_err = fatal_err;
        }
    );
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
    const auto& pp = job->posix_payload();
    const std::string& target = pp.path;
    bool recursive = pp.recursive;
    bool force = pp.force;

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

    std::vector<std::string> file_names;
    RunParallelDirWalk(
        *job->walk,
        true,
        stop_flag,
        [&](ParallelWalkState& walk) {
            struct stat st{};
            if (lstat(target.c_str(), &st) < 0) {
                int err = errno;
                if (!(err == ENOENT && force)) {
                    walk.init_errno = err;
                }
                walk.early_done = true;
            } else if (!S_ISDIR(st.st_mode)) {
                if (unlink(target.c_str()) < 0 && !(errno == ENOENT && force)) {
                    walk.init_errno = errno;
                }
                walk.early_done = true;
            } else {
                int rfd = -1;
                do {
                    rfd = open(target.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
                } while (rfd < 0 && errno == EINTR);
                walk.root_fd.fd = rfd;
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
        },
        [&](ParallelWalkState& walk, const std::string& cur_rel, std::vector<std::string>& discovered) -> bool {
            ScopedFd dfd(cur_rel.empty()
                ? fcntl(walk.root_fd.fd, F_DUPFD_CLOEXEC, 0)
                : OpenSubdirBeneathNoSymlinks(walk.root_fd.fd, cur_rel));
            if (dfd.fd < 0) {
                int err = errno;
                if (force && (err == ENOENT || err == ENOTDIR)) {
                    return true;
                }
                RecordWalkError(walk, err);
                return false;
            }

            file_names.clear();
            int dt_err = 0;
            int scan_err = ReadDirEntriesGetdents64(w, dfd.fd, [&](NullTerminatedView name, uint8_t dtype) {
                if (dt_err != 0) return;
                if (dtype == DT_UNKNOWN) {
                    struct stat est{};
                    if (fstatat(dfd.fd, name.c_str(), &est, AT_SYMLINK_NOFOLLOW) == 0) {
                        dtype = ModeToDirentType(est.st_mode);
                    } else {
                        int st_err = errno;
                        if (st_err == ENOENT && force) {
                            return;
                        }
                        dt_err = st_err;
                        return;
                    }
                }
                if (dtype == DT_DIR) {
                    discovered.push_back(
                        cur_rel.empty()
                            ? std::string(name.view())
                            : (cur_rel + "/" + std::string(name.view()))
                    );
                } else {
                    file_names.emplace_back(name.data(), name.size());
                }
            });
            if (scan_err != 0 || dt_err != 0) {
                discovered.clear();
                RecordWalkError(walk, scan_err != 0 ? scan_err : dt_err);
                return false;
            }

            int unlink_err = UnlinkFilesBatchOnRing(
                w, dfd.fd, file_names, force, sqes, submits, cqes, stop_flag
            );
            dfd = ScopedFd();
            if (unlink_err != 0) {
                discovered.clear();
                RecordWalkError(walk, unlink_err);
                return false;
            }
            return true;
        },
        [&](ParallelWalkState& walk) {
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

            std::string cached_parent_rel;
            bool has_cached_parent = false;
            ScopedFd cached_pfd;
            for (const std::string& rel : walk.rm_subdirs) {
                size_t slash = rel.rfind('/');
                if (slash == std::string::npos) {
                    if (cached_pfd.fd >= 0) {
                        cached_pfd = ScopedFd();
                        has_cached_parent = false;
                    }
                    if (unlinkat(walk.root_fd.fd, rel.c_str(), AT_REMOVEDIR) < 0) {
                        if (!(force && errno == ENOENT)) {
                            job->job_errno = errno;
                            return;
                        }
                    }
                } else {
                    std::string_view parent_rel(rel.data(), slash);
                    std::string base_name = rel.substr(slash + 1);
                    int open_err = 0;
                    if (!has_cached_parent || parent_rel != cached_parent_rel) {
                        int raw_pfd = OpenSubdirBeneathNoSymlinks(
                            walk.root_fd.fd, std::string(parent_rel));
                        open_err = (raw_pfd < 0) ? errno : 0;
                        cached_pfd = ScopedFd(raw_pfd);
                        cached_parent_rel.assign(parent_rel.data(), parent_rel.size());
                        has_cached_parent = true;
                    }
                    if (cached_pfd.fd < 0) {
                        if (!(force && open_err == ENOENT)) {
                            job->job_errno = open_err != 0 ? open_err : EIO;
                            return;
                        }
                        has_cached_parent = false;
                        continue;
                    }
                    if (unlinkat(cached_pfd.fd, base_name.c_str(), AT_REMOVEDIR) < 0) {
                        if (!(force && errno == ENOENT)) {
                            job->job_errno = errno;
                            return;
                        }
                    }
                }
            }

            cached_pfd = ScopedFd();
            walk.root_fd = ScopedFd();
            if (rmdir(target.c_str()) < 0) {
                if (!(force && errno == ENOENT)) {
                    job->job_errno = errno;
                    return;
                }
            }
        }
    );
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
    int fast_err = errno;
    if (fast_err == EEXIST || fast_err == EROFS || fast_err == EACCES || fast_err == EBUSY || fast_err == EISDIR) {
        struct stat st{};
        if (::stat(target.c_str(), &st) == 0) {
            return S_ISDIR(st.st_mode) ? 0 : fast_err;
        }
        return (fast_err == EEXIST && errno == ELOOP) ? ELOOP : fast_err;
    }
    if (fast_err != ENOENT) {
        return fast_err;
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
            } else {
                int mk_err = errno;
                bool check_dir = (mk_err == EEXIST) ||
                    (seg_end < len && (mk_err == EROFS || mk_err == EACCES || mk_err == EBUSY || mk_err == EISDIR));
                if (!check_dir) {
                    return mk_err;
                }
                struct stat st{};
                if (::stat(cur.c_str(), &st) == 0) {
                    if (!S_ISDIR(st.st_mode)) {
                        return (mk_err == EEXIST) ? ((seg_end == len) ? EEXIST : ENOTDIR) : mk_err;
                    }
                } else if (mk_err == EEXIST) {
                    return (errno == ELOOP) ? ELOOP : ((seg_end == len) ? EEXIST : ENOTDIR);
                } else {
                    return mk_err;
                }
            }
        }
        if (slash == std::string::npos || slash >= len) break;
        pos = slash + 1;
    }
    return 0;
}

#endif // URING_FS_INTERNAL_TREE_MUTATION_OPS_HPP

#ifndef URING_FS_INTERNAL_DIR_OPS_HPP
#define URING_FS_INTERNAL_DIR_OPS_HPP

#include <dirent.h>
#include "getdents_walk.hpp"

static inline uint8_t ModeToDirentType(mode_t mode) {
    switch (mode & S_IFMT) {
        case S_IFREG: return DT_REG;
        case S_IFDIR: return DT_DIR;
        case S_IFLNK: return DT_LNK;
        case S_IFIFO: return DT_FIFO;
        case S_IFCHR: return DT_CHR;
        case S_IFBLK: return DT_BLK;
        case S_IFSOCK: return DT_SOCK;
        default: return DT_UNKNOWN;
    }
}

static inline int OpenSubdirBeneathNoSymlinks(int root_dfd, const std::string& rel_path) {
    struct open_how how{};
    PopulateOpenHow(&how, O_RDONLY | O_DIRECTORY, 0, RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS | RESOLVE_NO_MAGICLINKS, false);
    long fd = -1;
    do {
        fd = syscall(SYS_openat2, root_dfd, rel_path.c_str(), &how, sizeof(how));
    } while (fd < 0 && errno == EINTR);
    if (fd >= 0 || errno != ENOSYS) {
        return static_cast<int>(fd);
    }
    if (!rel_path.empty() && rel_path[0] == '/') {
        errno = EXDEV;
        return -1;
    }
    int cur = fcntl(root_dfd, F_DUPFD_CLOEXEC, 0);
    if (cur < 0) return -1;
    size_t start = 0;
    while (start < rel_path.size()) {
        size_t slash = rel_path.find('/', start);
        std::string seg = (slash == std::string::npos)
            ? rel_path.substr(start)
            : rel_path.substr(start, slash - start);
        if (seg == "..") {
            close(cur);
            errno = EXDEV;
            return -1;
        }
        if (!seg.empty() && seg != ".") {
            int next = -1;
            do {
                next = openat(cur, seg.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
            } while (next < 0 && errno == EINTR);
            int saved = errno;
            close(cur);
            if (next < 0) {
                errno = saved;
                return -1;
            }
            cur = next;
        }
        if (slash == std::string::npos) break;
        start = slash + 1;
    }
    return cur;
}

static inline void FinishDirEntryStatFallback(
    int dfd,
    ReaddirRawEntry& entry,
    double* stat_dst,
    bool with_stat
) {
    struct stat st{};
    if (fstatat(dfd, entry.name.c_str(), &st, AT_SYMLINK_NOFOLLOW) < 0) {
        if (with_stat && stat_dst != nullptr) {
            PackStatErrorToDoubles(errno, BatchSyscallId::Lstat, stat_dst);
        }
        return;
    }
    if (entry.d_type == DT_UNKNOWN) {
        entry.d_type = ModeToDirentType(st.st_mode);
    }
    if (with_stat && stat_dst != nullptr) {
        PackPosixStatToDoubles(st, stat_dst);
    }
}

static inline void BatchStatDirEntriesOnRing(
    ShardWorker& w,
    int dfd,
    ShardedBatchJob* job,
    std::vector<ReaddirRawEntry>& entries,
    std::vector<double>& stat_packed,
    size_t start_idx,
    size_t end_idx,
    uint64_t* sqes,
    uint64_t* submits,
    uint64_t* cqes,
    const std::atomic<bool>& stop_flag
) {
    auto& rp = job->readdir_payload();
    std::vector<size_t> need_stat;
    need_stat.reserve(end_idx - start_idx);
    bool need_dtype = rp.with_types || rp.recursive;
    for (size_t i = start_idx; i < end_idx; ++i) {
        if (rp.with_stat || (need_dtype && entries[i].d_type == DT_UNKNOWN)) {
            need_stat.push_back(i);
        }
    }
    if (need_stat.empty()) return;

    if (rp.with_stat) {
        stat_packed.resize(end_idx * STAT_PACKED_STRIDE, 0.0);
    }
    if (!w.ring_ok) {
        for (size_t idx : need_stat) {
            double* dst = rp.with_stat ? &stat_packed[idx * STAT_PACKED_STRIDE] : nullptr;
            FinishDirEntryStatFallback(dfd, entries[idx], dst, rp.with_stat);
        }
        return;
    }

    std::unique_ptr<struct statx[]> slot_stx(new (std::nothrow) struct statx[SHARD_MAX_CHAINS]{});
    if (!slot_stx) {
        for (size_t idx : need_stat) {
            double* dst = rp.with_stat ? &stat_packed[idx * STAT_PACKED_STRIDE] : nullptr;
            FinishDirEntryStatFallback(dfd, entries[idx], dst, rp.with_stat);
        }
        return;
    }
    int flags = AT_SYMLINK_NOFOLLOW | AT_STATX_SYNC_AS_STAT;
    unsigned mask = STATX_BASIC_STATS | STATX_BTIME;

    RunRingItemBatch(
        w,
        need_stat.size(),
        stop_flag,
        sqes,
        submits,
        cqes,
        [&](struct io_uring_sqe* sqe, uint32_t slot, size_t pos) {
            size_t idx = need_stat[pos];
            io_uring_prep_statx(sqe, dfd, entries[idx].name.c_str(), flags, mask, &slot_stx[slot]);
        },
        [&](uint32_t slot, size_t pos, int res) {
            size_t idx = need_stat[pos];
            if (res == 0) {
                if (entries[idx].d_type == DT_UNKNOWN) {
                    entries[idx].d_type = ModeToDirentType(slot_stx[slot].stx_mode);
                }
                if (rp.with_stat) {
                    PackStatxToDoubles(slot_stx[slot], &stat_packed[idx * STAT_PACKED_STRIDE]);
                }
            } else if (IsRetryableRingErrno(-res)) {
                double* dst = rp.with_stat ? &stat_packed[idx * STAT_PACKED_STRIDE] : nullptr;
                FinishDirEntryStatFallback(dfd, entries[idx], dst, rp.with_stat);
            } else if (rp.with_stat) {
                PackStatErrorToDoubles(-res, BatchSyscallId::Lstat, &stat_packed[idx * STAT_PACKED_STRIDE]);
            }
        },
        [&](size_t pos, int fatal_err) {
            if (!w.ring_ok && slot_stx) (void)slot_stx.release();
            size_t rem_idx = need_stat[pos];
            if (rp.with_stat) {
                PackStatErrorToDoubles(fatal_err, BatchSyscallId::Lstat, &stat_packed[rem_idx * STAT_PACKED_STRIDE]);
            }
        }
    );
}

static inline void RunShardReaddir(
    uint32_t shard_id,
    ShardWorker& w,
    ShardedBatchJob* job,
    const std::atomic<bool>& stop_flag
) {
    uint64_t sqes = 0;
    uint64_t submits = 0;
    uint64_t cqes = 0;

    auto& rp = job->readdir_payload();
    if (!rp.recursive || !job->walk) {
        int raw_dfd = -1;
        do {
            raw_dfd = open(rp.dir_path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        } while (raw_dfd < 0 && errno == EINTR);
        ScopedFd dfd(raw_dfd);
        if (dfd.fd < 0) {
            job->job_errno = errno;
            job->job_syscall = BatchSyscallId::Scandir;
            return;
        }
        int scan_err = ReadDirEntriesGetdents64(w, dfd.fd, [&](NullTerminatedView name, uint8_t d_type) {
            ReaddirRawEntry raw;
            raw.name.assign(name.data(), name.size());
            raw.d_type = d_type;
            rp.entries.push_back(std::move(raw));
        });
        if (scan_err != 0) {
            job->job_errno = scan_err;
            job->job_syscall = BatchSyscallId::Scandir;
            return;
        }
        BatchStatDirEntriesOnRing(
            w, dfd.fd, job, rp.entries, rp.stat_packed,
            0, rp.entries.size(), &sqes, &submits, &cqes, stop_flag
        );
        job->AddRingMetrics(sqes, submits, cqes);
        return;
    }

    std::vector<ReaddirRawEntry>& my_entries = job->walk->shards[shard_id].entries;
    std::vector<double>& my_stats = job->walk->shards[shard_id].stats;

    RunParallelDirWalk(
        *job->walk,
        false,
        stop_flag,
        [&](ParallelWalkState& st) {
            int raw_root = -1;
            do {
                raw_root = open(rp.dir_path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
            } while (raw_root < 0 && errno == EINTR);
            st.root_fd.fd = raw_root;
            if (st.root_fd.fd < 0) {
                st.init_errno = errno;
                st.early_done = true;
            } else {
                st.pending_dirs.emplace_back();
            }
        },
        [&](ParallelWalkState& st, const std::string& cur_rel, std::vector<std::string>& discovered) -> bool {
            ScopedFd dfd(cur_rel.empty()
                ? fcntl(st.root_fd.fd, F_DUPFD_CLOEXEC, 0)
                : OpenSubdirBeneathNoSymlinks(st.root_fd.fd, cur_rel));
            if (dfd.fd < 0) {
                int err = errno;
                if (err == ENOENT || err == ENOTDIR || err == ELOOP) {
                    return true;
                }
                RecordWalkError(st, err);
                return false;
            }

            size_t start_idx = my_entries.size();
            int scan_err = ReadDirEntriesGetdents64(w, dfd.fd, [&](NullTerminatedView name, uint8_t d_type) {
                ReaddirRawEntry raw;
                raw.name.assign(name.data(), name.size());
                raw.parent_rel = cur_rel;
                raw.d_type = d_type;
                my_entries.push_back(std::move(raw));
            });
            if (scan_err != 0) {
                RecordWalkError(st, scan_err);
                return false;
            }

            size_t end_idx = my_entries.size();
            BatchStatDirEntriesOnRing(
                w, dfd.fd, job, my_entries, my_stats,
                start_idx, end_idx, &sqes, &submits, &cqes, stop_flag
            );
            dfd = ScopedFd();

            for (size_t k = start_idx; k < end_idx; ++k) {
                if (my_entries[k].d_type == DT_DIR) {
                    discovered.push_back(
                        cur_rel.empty()
                            ? my_entries[k].name
                            : (cur_rel + "/" + my_entries[k].name)
                    );
                }
            }
            return true;
        },
        [&](ParallelWalkState& st) {
            if (st.init_errno != 0) {
                job->job_errno = st.init_errno;
                job->job_syscall = BatchSyscallId::Scandir;
                return;
            }
            int walk_err = st.first_err.load(std::memory_order_acquire);
            if (walk_err != 0) {
                job->job_errno = walk_err;
                job->job_syscall = BatchSyscallId::Scandir;
                return;
            }
            size_t total_entries = 0;
            size_t total_stats = 0;
            for (uint32_t s = 0; s < SHARD_COUNT; ++s) {
                total_entries += st.shards[s].entries.size();
                total_stats += st.shards[s].stats.size();
            }
            rp.entries.reserve(total_entries);
            if (rp.with_stat) {
                rp.stat_packed.reserve(total_stats);
            }
            for (uint32_t s = 0; s < SHARD_COUNT; ++s) {
                for (auto& ent : st.shards[s].entries) {
                    rp.entries.push_back(std::move(ent));
                }
                if (rp.with_stat && !st.shards[s].stats.empty()) {
                    rp.stat_packed.insert(
                        rp.stat_packed.end(),
                        st.shards[s].stats.begin(),
                        st.shards[s].stats.end()
                    );
                }
            }
        }
    );

    job->AddRingMetrics(sqes, submits, cqes);
}

#endif // URING_FS_INTERNAL_DIR_OPS_HPP

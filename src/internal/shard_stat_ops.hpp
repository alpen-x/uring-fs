#ifndef URING_FS_INTERNAL_SHARD_STAT_OPS_HPP
#define URING_FS_INTERNAL_SHARD_STAT_OPS_HPP

#include "shard_ops.hpp"

static inline void FinishStatxFallback(
    const ShardedBatchJob* job,
    const BatchFileItem& item,
    double* dst
) {
    if (job->use_openat2) {
        int oflags = O_PATH | (job->is_lstat ? O_NOFOLLOW : 0);
        ScopedFd fd(OpenShardFallbackFd(job, item.path.c_str(), oflags, 0));
        if (fd.fd < 0) {
            PackStatErrorToDoubles(errno, BATCH_SYS_OPENAT2, dst);
            return;
        }
        struct stat st{};
        if (fstat(fd.fd, &st) < 0) {
            PackStatErrorToDoubles(errno, BATCH_SYS_FSTAT, dst);
            return;
        }
        PackPosixStatToDoubles(st, dst);
        return;
    }
    struct stat st{};
    int at_flags = job->is_lstat ? AT_SYMLINK_NOFOLLOW : 0;
    if (fstatat(AT_FDCWD, item.path.c_str(), &st, at_flags) < 0) {
        PackStatErrorToDoubles(errno, job->is_lstat ? BATCH_SYS_LSTAT : BATCH_SYS_STAT, dst);
        return;
    }
    PackPosixStatToDoubles(st, dst);
}

static inline void RunShardStatxOpenat2(
    const std::vector<size_t>& my_indices,
    ShardWorker& w,
    ShardedBatchJob* job,
    const std::atomic<bool>& stop_flag
) {
    size_t total = my_indices.size();
    uint64_t sqes = 0;
    uint64_t submits = 0;
    uint64_t cqes = 0;
    int open_flags = O_PATH | (job->is_lstat ? O_NOFOLLOW : 0);
    unsigned mask = STATX_BASIC_STATS | STATX_BTIME;

    for (size_t base = 0; base < total; base += SHARD_MAX_CHAINS) {
        size_t wave = total - base;
        if (wave > SHARD_MAX_CHAINS) wave = SHARD_MAX_CHAINS;

        struct open_how slot_how[SHARD_MAX_CHAINS]{};
        struct statx slot_stx[SHARD_MAX_CHAINS]{};
        int opened_fds[SHARD_MAX_CHAINS];
        bool open_failed_sync[SHARD_MAX_CHAINS]{};
        size_t open_expected = 0;
        for (size_t k = 0; k < wave; ++k) {
            opened_fds[k] = -1;
            const BatchFileItem& item = job->items[my_indices[base + k]];
            struct io_uring_sqe* sqe = io_uring_get_sqe(&w.ring);
            if (!sqe) {
                (void)io_uring_submit(&w.ring);
                submits++;
                sqe = io_uring_get_sqe(&w.ring);
            }
            if (!sqe) {
                open_failed_sync[k] = true;
                FinishStatxFallback(job, item, &job->stat_packed[my_indices[base + k] * STAT_PACKED_STRIDE]);
                continue;
            }
            PopulateOpenHow(&slot_how[k], open_flags, 0, job->resolve_flags, false);
            io_uring_prep_openat2(sqe, job->dir_fd, item.path.c_str(), &slot_how[k]);
            io_uring_sqe_set_data64(sqe, static_cast<uint64_t>(k));
            open_expected++;
            sqes++;
        }

        size_t open_reaped = 0;
        while (open_reaped < open_expected) {
            unsigned rem = static_cast<unsigned>(open_expected - open_reaped);
            int sret = -EINTR;
            while ((sret = io_uring_submit_and_wait(&w.ring, rem)) == -EINTR) {
                if (stop_flag.load(std::memory_order_acquire)) break;
            }
            if (sret < 0) {
                int fatal_err = (sret == -EINTR) ? ECANCELED : -sret;
                for (size_t k = 0; k < wave; ++k) {
                    if (opened_fds[k] >= 0) {
                        close(opened_fds[k]);
                        opened_fds[k] = -1;
                    }
                    double* dst = &job->stat_packed[my_indices[base + k] * STAT_PACKED_STRIDE];
                    if (!open_failed_sync[k] && dst[0] == 0.0) {
                        PackStatErrorToDoubles(fatal_err, BATCH_SYS_OPENAT2, dst);
                    }
                }
                job->total_sqes.fetch_add(sqes, std::memory_order_relaxed);
                job->total_submits.fetch_add(submits, std::memory_order_relaxed);
                job->total_cqes.fetch_add(cqes, std::memory_order_relaxed);
                return;
            }
            submits++;
            struct io_uring_cqe* cqe = nullptr;
            unsigned head = 0;
            unsigned count = 0;
            io_uring_for_each_cqe(&w.ring, head, cqe) {
                count++;
                cqes++;
                open_reaped++;
                size_t k = static_cast<size_t>(io_uring_cqe_get_data64(cqe));
                int res = cqe->res;
                if (res >= 0) {
                    opened_fds[k] = res;
                } else {
                    PackStatErrorToDoubles(-res, BATCH_SYS_OPENAT2, &job->stat_packed[my_indices[base + k] * STAT_PACKED_STRIDE]);
                }
            }
            if (count > 0) io_uring_cq_advance(&w.ring, count);
        }

        size_t stat_sqes = 0;
        for (size_t k = 0; k < wave; ++k) {
            if (opened_fds[k] < 0) continue;
            if (io_uring_sq_space_left(&w.ring) < 2) {
                (void)io_uring_submit(&w.ring);
                submits++;
            }
            if (io_uring_sq_space_left(&w.ring) < 2) {
                close(opened_fds[k]);
                opened_fds[k] = -1;
                FinishStatxFallback(job, job->items[my_indices[base + k]], &job->stat_packed[my_indices[base + k] * STAT_PACKED_STRIDE]);
                continue;
            }
            struct io_uring_sqe* s1 = io_uring_get_sqe(&w.ring);
            struct io_uring_sqe* s2 = io_uring_get_sqe(&w.ring);
            io_uring_prep_statx(s1, opened_fds[k], "", AT_EMPTY_PATH | AT_STATX_SYNC_AS_STAT, mask, &slot_stx[k]);
            s1->flags |= IOSQE_IO_HARDLINK;
            io_uring_sqe_set_data64(s1, static_cast<uint64_t>(k) << 1ULL);
            io_uring_prep_close(s2, opened_fds[k]);
            io_uring_sqe_set_data64(s2, (static_cast<uint64_t>(k) << 1ULL) | 1ULL);
            sqes += 2;
            stat_sqes += 2;
        }

        size_t stat_reaped = 0;
        while (stat_reaped < stat_sqes) {
            unsigned rem = static_cast<unsigned>(stat_sqes - stat_reaped);
            int sret = -EINTR;
            while ((sret = io_uring_submit_and_wait(&w.ring, rem)) == -EINTR) {
                if (stop_flag.load(std::memory_order_acquire)) break;
            }
            if (sret < 0) {
                int fatal_err = (sret == -EINTR) ? ECANCELED : -sret;
                for (size_t k = 0; k < wave; ++k) {
                    if (opened_fds[k] >= 0) {
                        close(opened_fds[k]);
                        opened_fds[k] = -1;
                    }
                    double* dst = &job->stat_packed[my_indices[base + k] * STAT_PACKED_STRIDE];
                    if (!open_failed_sync[k] && dst[0] == 0.0) {
                        PackStatErrorToDoubles(fatal_err, BATCH_SYS_FSTAT, dst);
                    }
                }
                break;
            }
            submits++;
            struct io_uring_cqe* cqe = nullptr;
            unsigned head = 0;
            unsigned count = 0;
            io_uring_for_each_cqe(&w.ring, head, cqe) {
                count++;
                cqes++;
                stat_reaped++;
                uint64_t tag = io_uring_cqe_get_data64(cqe);
                size_t k = static_cast<size_t>(tag >> 1ULL);
                if ((tag & 1ULL) == 0ULL) {
                    double* dst = &job->stat_packed[my_indices[base + k] * STAT_PACKED_STRIDE];
                    if (cqe->res == 0) {
                        PackStatxToDoubles(slot_stx[k], dst);
                    } else if (-cqe->res == EAGAIN || -cqe->res == EINTR || -cqe->res == ENOSYS) {
                        FinishStatxFallback(job, job->items[my_indices[base + k]], dst);
                    } else {
                        PackStatErrorToDoubles(-cqe->res, job->is_lstat ? BATCH_SYS_LSTAT : BATCH_SYS_STAT, dst);
                    }
                } else {
                    opened_fds[k] = -1;
                }
            }
            if (count > 0) io_uring_cq_advance(&w.ring, count);
        }
    }

    job->total_sqes.fetch_add(sqes, std::memory_order_relaxed);
    job->total_submits.fetch_add(submits, std::memory_order_relaxed);
    job->total_cqes.fetch_add(cqes, std::memory_order_relaxed);
}

static inline bool IsSimpleDirectChild(const std::string& p) {
    return !p.empty() && p != "." && p != ".." && p.find('/') == std::string::npos;
}

static inline void RunShardStatx(
    uint32_t shard_id,
    ShardWorker& w,
    ShardedBatchJob* job,
    const std::atomic<bool>& stop_flag
) {
    std::vector<size_t> my_indices;
    my_indices.reserve(job->items.size() / SHARD_COUNT + 4);
    for (size_t i = 0; i < job->items.size(); ++i) {
        if (job->items[i].target_shard == shard_id) {
            my_indices.push_back(i);
        }
    }
    if (my_indices.empty()) return;

    if (!w.ring_ok) {
        for (size_t idx : my_indices) {
            FinishStatxFallback(job, job->items[idx], &job->stat_packed[idx * STAT_PACKED_STRIDE]);
        }
        return;
    }

    int stat_dfd = AT_FDCWD;
    if (job->use_openat2) {
        static constexpr uint64_t kFastPathAllowedFlags =
            RESOLVE_BENEATH | RESOLVE_IN_ROOT | RESOLVE_NO_SYMLINKS | RESOLVE_NO_MAGICLINKS;
        bool can_direct_lstat = job->is_lstat && ((job->resolve_flags & ~kFastPathAllowedFlags) == 0ULL);
        if (can_direct_lstat) {
            for (size_t idx : my_indices) {
                if (!IsSimpleDirectChild(job->items[idx].path)) {
                    can_direct_lstat = false;
                    break;
                }
            }
        }
        if (can_direct_lstat) {
            stat_dfd = job->dir_fd;
        } else {
            RunShardStatxOpenat2(my_indices, w, job, stop_flag);
            return;
        }
    }

    struct statx slot_stx[SHARD_MAX_CHAINS]{};
    size_t slot_item[SHARD_MAX_CHAINS]{};
    uint32_t free_slots[SHARD_MAX_CHAINS];
    uint32_t free_top = SHARD_MAX_CHAINS;
    for (uint32_t s = 0; s < SHARD_MAX_CHAINS; ++s) {
        free_slots[s] = SHARD_MAX_CHAINS - 1U - s;
    }

    int flags = AT_STATX_SYNC_AS_STAT | (job->is_lstat ? AT_SYMLINK_NOFOLLOW : 0);
    unsigned mask = STATX_BASIC_STATS | STATX_BTIME;
    BatchSyscallId sys_id = job->is_lstat ? BATCH_SYS_LSTAT : BATCH_SYS_STAT;

    size_t cursor = 0;
    size_t completed = 0;
    size_t total = my_indices.size();
    uint64_t sqes = 0;
    uint64_t submits = 0;
    uint64_t cqes = 0;
    uint32_t in_flight = 0;

    while (completed < total) {
        while (cursor < total && free_top > 0 && io_uring_sq_space_left(&w.ring) >= 1) {
            uint32_t slot = free_slots[--free_top];
            size_t item_idx = my_indices[cursor++];
            slot_item[slot] = item_idx;

            struct io_uring_sqe* sqe = io_uring_get_sqe(&w.ring);
            io_uring_prep_statx(sqe, stat_dfd, job->items[item_idx].path.c_str(), flags, mask, &slot_stx[slot]);
            io_uring_sqe_set_data64(sqe, slot);
            sqes++;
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
            while (cursor < total) {
                size_t rem_idx = my_indices[cursor++];
                PackStatErrorToDoubles(fatal_err, sys_id, &job->stat_packed[rem_idx * STAT_PACKED_STRIDE]);
                completed++;
            }
            for (uint32_t k = 0; k < in_flight; ++k) {
                completed++;
            }
            break;
        }
        submits++;

        struct io_uring_cqe* cqe = nullptr;
        unsigned head = 0;
        unsigned count = 0;
        io_uring_for_each_cqe(&w.ring, head, cqe) {
            count++;
            cqes++;
            uint32_t slot = static_cast<uint32_t>(io_uring_cqe_get_data64(cqe));
            size_t item_idx = slot_item[slot];
            double* dst = &job->stat_packed[item_idx * STAT_PACKED_STRIDE];
            if (cqe->res == 0) {
                PackStatxToDoubles(slot_stx[slot], dst);
            } else if (-cqe->res == EAGAIN || -cqe->res == EINTR || -cqe->res == ENOSYS) {
                FinishStatxFallback(job, job->items[item_idx], dst);
            } else {
                PackStatErrorToDoubles(-cqe->res, sys_id, dst);
            }
            free_slots[free_top++] = slot;
            completed++;
        }
        if (count > 0) {
            io_uring_cq_advance(&w.ring, count);
            in_flight = (count >= in_flight) ? 0U : (in_flight - count);
        }
    }

    job->total_sqes.fetch_add(sqes, std::memory_order_relaxed);
    job->total_submits.fetch_add(submits, std::memory_order_relaxed);
    job->total_cqes.fetch_add(cqes, std::memory_order_relaxed);
}

#endif // URING_FS_INTERNAL_SHARD_STAT_OPS_HPP

#ifndef URING_FS_INTERNAL_SHARD_STAT_OPS_HPP
#define URING_FS_INTERNAL_SHARD_STAT_OPS_HPP

#include "shard_read_ops.hpp"
#include "shard_write_ops.hpp"

static inline void FinishStatxFallback(
    const ShardedBatchJob* job,
    const BatchFileItem& item,
    double* dst
) {
    const auto& sp = job->statx_payload();
    if (job->use_openat2) {
        int oflags = O_PATH | (sp.is_lstat ? O_NOFOLLOW : 0);
        ScopedFd fd(OpenShardFallbackFd(job, item.path.c_str(), oflags, 0));
        if (fd.fd < 0) {
            PackStatErrorToDoubles(errno, BatchSyscallId::Openat2, dst);
            return;
        }
        struct stat st{};
        if (fstat(fd.fd, &st) < 0) {
            PackStatErrorToDoubles(errno, BatchSyscallId::Fstat, dst);
            return;
        }
        PackPosixStatToDoubles(st, dst);
        return;
    }
    struct stat st{};
    int at_flags = sp.is_lstat ? AT_SYMLINK_NOFOLLOW : 0;
    if (fstatat(AT_FDCWD, item.path.c_str(), &st, at_flags) < 0) {
        PackStatErrorToDoubles(errno, sp.is_lstat ? BatchSyscallId::Lstat : BatchSyscallId::Stat, dst);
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
    auto& sp = job->statx_payload();
    size_t total = my_indices.size();
    uint64_t sqes = 0;
    uint64_t submits = 0;
    uint64_t cqes = 0;
    int open_flags = O_PATH | (sp.is_lstat ? O_NOFOLLOW : 0);
    unsigned mask = STATX_BASIC_STATS | STATX_BTIME;

    for (size_t base = 0; base < total; base += SHARD_MAX_CHAINS) {
        size_t wave = total - base;
        if (wave > SHARD_MAX_CHAINS) wave = SHARD_MAX_CHAINS;

        std::unique_ptr<struct open_how[]> slot_how(new (std::nothrow) struct open_how[SHARD_MAX_CHAINS]{});
        std::unique_ptr<struct statx[]> slot_stx(new (std::nothrow) struct statx[SHARD_MAX_CHAINS]{});
        if (!slot_how || !slot_stx) {
            for (size_t k = 0; k < wave; ++k) {
                FinishStatxFallback(job, job->items[my_indices[base + k]], &sp.stat_packed[my_indices[base + k] * STAT_PACKED_STRIDE]);
            }
            continue;
        }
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
                FinishStatxFallback(job, item, &sp.stat_packed[my_indices[base + k] * STAT_PACKED_STRIDE]);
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
                bool drained = AbortShardRingAfterError(w, rem, stop_flag, [](uint64_t, int32_t res) {
                    if (res >= 0) ::close(res);
                });
                if (!drained) {
                    (void)slot_how.release();
                    (void)slot_stx.release();
                }
                int fatal_err = (sret == -EINTR) ? ECANCELED : -sret;
                for (size_t k = 0; k < wave; ++k) {
                    if (opened_fds[k] >= 0) {
                        close(opened_fds[k]);
                        opened_fds[k] = -1;
                    }
                    double* dst = &sp.stat_packed[my_indices[base + k] * STAT_PACKED_STRIDE];
                    if (!open_failed_sync[k] && dst[0] == 0.0) {
                        PackStatErrorToDoubles(fatal_err, BatchSyscallId::Openat2, dst);
                    }
                }
                for (size_t rem_pos = base + wave; rem_pos < total; ++rem_pos) {
                    PackStatErrorToDoubles(fatal_err, BatchSyscallId::Openat2, &sp.stat_packed[my_indices[rem_pos] * STAT_PACKED_STRIDE]);
                }
                job->AddRingMetrics(sqes, submits, cqes);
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
                if (URING_UNLIKELY(k >= wave)) continue;
                int res = cqe->res;
                if (res >= 0) {
                    opened_fds[k] = res;
                } else if (IsRetryableRingErrno(-res)) {
                    FinishStatxFallback(job, job->items[my_indices[base + k]], &sp.stat_packed[my_indices[base + k] * STAT_PACKED_STRIDE]);
                    open_failed_sync[k] = true;
                } else {
                    PackStatErrorToDoubles(-res, BatchSyscallId::Openat2, &sp.stat_packed[my_indices[base + k] * STAT_PACKED_STRIDE]);
                }
            }
            if (count > 0) io_uring_cq_advance(&w.ring, count);
        }

        bool stat_pending[SHARD_MAX_CHAINS]{};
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
                FinishStatxFallback(job, job->items[my_indices[base + k]], &sp.stat_packed[my_indices[base + k] * STAT_PACKED_STRIDE]);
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
            stat_pending[k] = true;
        }

        size_t stat_reaped = 0;
        while (stat_reaped < stat_sqes) {
            unsigned rem = static_cast<unsigned>(stat_sqes - stat_reaped);
            int sret = -EINTR;
            while ((sret = io_uring_submit_and_wait(&w.ring, rem)) == -EINTR) {
                if (stop_flag.load(std::memory_order_acquire)) break;
            }
            if (sret < 0) {
                bool drained = AbortShardRingAfterError(w, rem, stop_flag, [&](uint64_t tag, int32_t res) {
                    if ((tag & 1ULL) == 1ULL && res != -ECANCELED) {
                        size_t k = static_cast<size_t>(tag >> 1ULL);
                        if (k < wave) opened_fds[k] = -1;
                    }
                });
                if (!drained) {
                    (void)slot_how.release();
                    (void)slot_stx.release();
                }
                int fatal_err = (sret == -EINTR) ? ECANCELED : -sret;
                for (size_t k = 0; k < wave; ++k) {
                    if (drained && opened_fds[k] >= 0) {
                        close(opened_fds[k]);
                        opened_fds[k] = -1;
                    }
                    double* dst = &sp.stat_packed[my_indices[base + k] * STAT_PACKED_STRIDE];
                    if (stat_pending[k]) {
                        PackStatErrorToDoubles(fatal_err, BatchSyscallId::Fstat, dst);
                    }
                }
                for (size_t rem_pos = base + wave; rem_pos < total; ++rem_pos) {
                    PackStatErrorToDoubles(fatal_err, BatchSyscallId::Openat2, &sp.stat_packed[my_indices[rem_pos] * STAT_PACKED_STRIDE]);
                }
                job->AddRingMetrics(sqes, submits, cqes);
                return;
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
                if (URING_UNLIKELY(k >= wave)) continue;
                if ((tag & 1ULL) == 0ULL) {
                    stat_pending[k] = false;
                    double* dst = &sp.stat_packed[my_indices[base + k] * STAT_PACKED_STRIDE];
                    if (cqe->res == 0) {
                        PackStatxToDoubles(slot_stx[k], dst);
                    } else if (IsRetryableRingErrno(-cqe->res)) {
                        FinishStatxFallback(job, job->items[my_indices[base + k]], dst);
                    } else {
                        PackStatErrorToDoubles(-cqe->res, sp.is_lstat ? BatchSyscallId::Lstat : BatchSyscallId::Stat, dst);
                    }
                } else {
                    opened_fds[k] = -1;
                }
            }
            if (count > 0) io_uring_cq_advance(&w.ring, count);
        }
    }

    job->AddRingMetrics(sqes, submits, cqes);
}

[[nodiscard]] static inline bool IsSimpleDirectChild(std::string_view p) noexcept {
    return !p.empty() && p != "." && p != ".." && p.find('/') == std::string_view::npos;
}

static inline void RunShardStatx(
    uint32_t shard_id,
    ShardWorker& w,
    ShardedBatchJob* job,
    const std::atomic<bool>& stop_flag
) {
    std::vector<size_t> my_indices = job->CollectShardIndices(shard_id);
    if (my_indices.empty()) return;

    auto& sp = job->statx_payload();
    if (!w.ring_ok) {
        for (size_t idx : my_indices) {
            FinishStatxFallback(job, job->items[idx], &sp.stat_packed[idx * STAT_PACKED_STRIDE]);
        }
        return;
    }

    int stat_dfd = AT_FDCWD;
    if (job->use_openat2) {
        static constexpr uint64_t kFastPathAllowedFlags =
            RESOLVE_BENEATH | RESOLVE_IN_ROOT | RESOLVE_NO_SYMLINKS | RESOLVE_NO_MAGICLINKS;
        bool can_direct_lstat = sp.is_lstat && ((job->resolve_flags & ~kFastPathAllowedFlags) == 0ULL);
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

    std::unique_ptr<struct statx[]> slot_stx(new (std::nothrow) struct statx[SHARD_MAX_CHAINS]{});
    if (!slot_stx) {
        for (size_t idx : my_indices) {
            FinishStatxFallback(job, job->items[idx], &sp.stat_packed[idx * STAT_PACKED_STRIDE]);
        }
        return;
    }
    int flags = AT_STATX_SYNC_AS_STAT | (sp.is_lstat ? AT_SYMLINK_NOFOLLOW : 0);
    unsigned mask = STATX_BASIC_STATS | STATX_BTIME;
    BatchSyscallId sys_id = sp.is_lstat ? BatchSyscallId::Lstat : BatchSyscallId::Stat;

    uint64_t sqes = 0;
    uint64_t submits = 0;
    uint64_t cqes = 0;

    RunRingItemBatch(
        w,
        my_indices.size(),
        stop_flag,
        &sqes,
        &submits,
        &cqes,
        [&](struct io_uring_sqe* sqe, uint32_t slot, size_t pos) {
            size_t item_idx = my_indices[pos];
            io_uring_prep_statx(sqe, stat_dfd, job->items[item_idx].path.c_str(), flags, mask, &slot_stx[slot]);
        },
        [&](uint32_t slot, size_t pos, int res) {
            size_t item_idx = my_indices[pos];
            double* dst = &sp.stat_packed[item_idx * STAT_PACKED_STRIDE];
            if (res == 0) {
                PackStatxToDoubles(slot_stx[slot], dst);
            } else if (IsRetryableRingErrno(-res)) {
                FinishStatxFallback(job, job->items[item_idx], dst);
            } else {
                PackStatErrorToDoubles(-res, sys_id, dst);
            }
        },
        [&](size_t pos, int fatal_err) {
            if (!w.ring_ok && slot_stx) (void)slot_stx.release();
            size_t rem_idx = my_indices[pos];
            PackStatErrorToDoubles(fatal_err, sys_id, &sp.stat_packed[rem_idx * STAT_PACKED_STRIDE]);
        }
    );

    job->AddRingMetrics(sqes, submits, cqes);
}

#endif // URING_FS_INTERNAL_SHARD_STAT_OPS_HPP

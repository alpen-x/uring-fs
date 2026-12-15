#ifndef URING_FS_INTERNAL_SHARD_OPS_HPP
#define URING_FS_INTERNAL_SHARD_OPS_HPP

#include "shard_atomic_write.hpp"

static inline void RunShardRead(uint32_t shard_id, ShardWorker& w, ShardedBatchJob* job, const std::atomic<bool>& stop_flag) {
    std::vector<size_t> my_indices;
    my_indices.reserve(job->items.size() / SHARD_COUNT + 4);
    for (size_t i = 0; i < job->items.size(); ++i) {
        if (job->items[i].target_shard == shard_id) {
            my_indices.push_back(i);
        }
    }
    if (my_indices.empty()) return;

    ShardSlab local_slab;
    size_t opt_size = job->optimistic_read_size;
    uint32_t max_chains = SHARD_MAX_CHAINS;
    if (opt_size > 16384) {
        size_t target = (1024ULL * 1024ULL) / opt_size;
        if (target < 4) target = 4;
        if (target < max_chains) max_chains = static_cast<uint32_t>(target);
    }
    if (opt_size == 0 || !w.ring_ok || !w.direct_ok || !w.EnsureScratch(opt_size, max_chains)) {
        for (size_t idx : my_indices) {
            FinishReadFallback(job, job->items[idx], local_slab, static_cast<int32_t>(shard_id));
        }
        job->slabs[shard_id] = std::move(local_slab);
        return;
    }

    ShardChainSlot slots[SHARD_MAX_CHAINS];
    uint32_t free_slots[SHARD_MAX_CHAINS];
    uint32_t free_top = max_chains;
    for (uint32_t s = 0; s < max_chains; ++s) {
        free_slots[s] = max_chains - 1U - s;
    }

    InplaceVector<size_t, SHARD_MAX_CHAINS> deferred_fallbacks;

    size_t cursor = 0;
    size_t completed = 0;
    size_t total = my_indices.size();
    uint64_t sqes = 0;
    uint64_t submits = 0;
    uint64_t cqes = 0;
    uint32_t in_flight_cqes = 0;

    while (completed < total) {
        while (cursor < total && free_top > 0 && io_uring_sq_space_left(&w.ring) >= 3) {
            uint32_t slot = free_slots[--free_top];
            size_t item_idx = my_indices[cursor++];
            BatchFileItem& item = job->items[item_idx];

            ShardChainSlot& st = slots[slot];
            st.item_idx = item_idx;
            st.stage = 0;
            st.err = 0;
            st.err_sys = BATCH_SYS_OPEN;
            st.io_bytes = 0;
            st.active = true;
            st.opened_ok = false;

            struct io_uring_sqe* s1 = io_uring_get_sqe(&w.ring);
            PrepOpenDirectSqe(
                s1, job->use_openat2, job->dir_fd, item.path.c_str(),
                O_RDONLY, 0, job->resolve_flags, &st.how, slot
            );
            s1->flags |= IOSQE_IO_LINK;
            io_uring_sqe_set_data64(s1, slot);

            struct io_uring_sqe* s2 = io_uring_get_sqe(&w.ring);
            io_uring_prep_read(s2, static_cast<int>(slot), w.scratch + static_cast<size_t>(slot) * opt_size, static_cast<unsigned int>(opt_size), 0);
            s2->flags |= IOSQE_FIXED_FILE | IOSQE_IO_HARDLINK;
            io_uring_sqe_set_data64(s2, slot);

            struct io_uring_sqe* s3 = io_uring_get_sqe(&w.ring);
            io_uring_prep_close_direct(s3, slot);
            io_uring_sqe_set_data64(s3, slot);

            sqes += 3;
            in_flight_cqes += 3;
        }

        unsigned max_wait = (max_chains <= 4U) ? 3U : 12U;
        unsigned wait_nr = (cursor >= total)
            ? in_flight_cqes
            : (in_flight_cqes >= max_wait ? max_wait : in_flight_cqes);
        if (wait_nr == 0U) wait_nr = 1U;

        int sret = -EINTR;
        while ((sret = io_uring_submit_and_wait(&w.ring, wait_nr)) == -EINTR) {
            if (stop_flag.load(std::memory_order_acquire)) break;
        }
        if (sret < 0) {
            (void)AbortShardRingAfterError(w, in_flight_cqes, stop_flag);
            int fatal_err = (sret == -EINTR) ? ECANCELED : -sret;
            for (uint32_t k = 0; k < max_chains; ++k) {
                if (slots[k].active) {
                    job->items[slots[k].item_idx].saved_errno = fatal_err;
                    job->items[slots[k].item_idx].syscall_id = BATCH_SYS_READ;
                    slots[k].active = false;
                    completed++;
                }
            }
            while (cursor < total) {
                size_t rem_idx = my_indices[cursor++];
                job->items[rem_idx].saved_errno = fatal_err;
                job->items[rem_idx].syscall_id = BATCH_SYS_READ;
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
            if (URING_UNLIKELY(slot >= max_chains)) continue;
            int res = cqe->res;
            ShardChainSlot& st = slots[slot];
            int cur_stage = st.stage++;

            if (cur_stage == 0) {
                if (res >= 0) {
                    st.opened_ok = true;
                } else if (st.err == 0) {
                    st.err = -res;
                    st.err_sys = BATCH_SYS_OPEN;
                }
            } else if (cur_stage == 1) {
                if (res < 0) {
                    if (st.err == 0 && -res != ECANCELED) {
                        st.err = -res;
                        st.err_sys = BATCH_SYS_READ;
                    }
                } else {
                    st.io_bytes = static_cast<size_t>(res);
                }
            } else {
                BatchFileItem& item = job->items[st.item_idx];
                const char* slot_buf = w.scratch + static_cast<size_t>(slot) * opt_size;
                if (IsRetryableRingErrno(st.err) || (st.err == 0 && st.io_bytes == opt_size)) {
                    (void)deferred_fallbacks.push_back(st.item_idx);
                } else if (st.err != 0) {
                    item.saved_errno = st.err;
                    item.syscall_id = st.err_sys;
                } else {
                    if (local_slab.cap == 0 && st.io_bytes > 0) {
                        size_t est = (st.io_bytes <= (4ULL * 1024ULL * 1024ULL) / total)
                            ? (total * st.io_bytes)
                            : (4ULL * 1024ULL * 1024ULL);
                        (void)local_slab.ReserveExtra(est);
                    }
                    size_t off = 0;
                    if (!local_slab.Append(slot_buf, st.io_bytes, &off)) {
                        item.saved_errno = ENOMEM;
                        item.syscall_id = BATCH_SYS_READ;
                    } else {
                        item.shard_idx = static_cast<int32_t>(shard_id);
                        item.slab_offset = off;
                        item.bytes_read = st.io_bytes;
                    }
                }
                st.active = false;
                free_slots[free_top++] = slot;
                completed++;
            }
        }
        if (count > 0) {
            io_uring_cq_advance(&w.ring, count);
            in_flight_cqes = (count >= in_flight_cqes) ? 0U : (in_flight_cqes - count);
        }
        if (!deferred_fallbacks.empty()) {
            for (size_t fb_idx : deferred_fallbacks) {
                FinishReadFallback(job, job->items[fb_idx], local_slab, static_cast<int32_t>(shard_id));
            }
            deferred_fallbacks.clear();
        }
    }

    job->slabs[shard_id] = std::move(local_slab);
    job->AddRingMetrics(sqes, submits, cqes);
}

static inline void RunShardWriteCore(
    uint32_t shard_id,
    ShardWorker& w,
    ShardedBatchJob* job,
    const std::vector<size_t>& my_indices,
    int raw_open_flags,
    const std::atomic<bool>& stop_flag
) {
    if (my_indices.empty()) return;

    if (!w.ring_ok || !w.direct_ok) {
        for (size_t idx : my_indices) {
            FinishWriteFallback(job, job->items[idx], raw_open_flags, job->mode, job->flush_after_write, 0, false);
        }
        return;
    }

    bool has_dup_paths = false;
    if (my_indices.size() > 1) {
        std::unordered_set<std::string_view> seen;
        seen.reserve(my_indices.size());
        for (size_t idx : my_indices) {
            if (!seen.insert(job->items[idx].path).second) {
                has_dup_paths = true;
                break;
            }
        }
    }

    const uint32_t chain_len = job->flush_after_write ? 4U : 3U;
    ShardChainSlot slots[SHARD_MAX_CHAINS];
    uint32_t free_slots[SHARD_MAX_CHAINS];
    uint32_t free_top = SHARD_MAX_CHAINS;
    for (uint32_t s = 0; s < SHARD_MAX_CHAINS; ++s) {
        free_slots[s] = SHARD_MAX_CHAINS - 1U - s;
    }

    struct WriteFallbackTask {
        size_t item_idx;
        size_t already_written;
        bool already_opened;
    };
    InplaceVector<WriteFallbackTask, SHARD_MAX_CHAINS> deferred_fallbacks;

    size_t cursor = 0;
    size_t completed = 0;
    size_t total = my_indices.size();
    uint64_t sqes = 0;
    uint64_t submits = 0;
    uint64_t cqes = 0;
    uint32_t in_flight_cqes = 0;
    int open_flags = raw_open_flags & ~O_CLOEXEC;
    bool is_append = (raw_open_flags & O_APPEND) != 0;

    auto has_active_path = [&](std::string_view p) -> bool {
        if (!has_dup_paths) return false;
        for (uint32_t k = 0; k < SHARD_MAX_CHAINS; ++k) {
            if (slots[k].active && job->items[slots[k].item_idx].path == p) {
                return true;
            }
        }
        return false;
    };

    while (completed < total) {
        while (cursor < total && free_top > 0 && io_uring_sq_space_left(&w.ring) >= chain_len) {
            size_t item_idx = my_indices[cursor];
            BatchFileItem& item = job->items[item_idx];
            if (has_active_path(item.path)) {
                break;
            }
            cursor++;

            if (item.write_len > MAX_IO_CHUNK) {
                FinishWriteFallback(job, item, raw_open_flags, job->mode, job->flush_after_write, 0, false);
                completed++;
                continue;
            }

            uint32_t slot = free_slots[--free_top];

            ShardChainSlot& st = slots[slot];
            st.item_idx = item_idx;
            st.stage = 0;
            st.err = 0;
            st.err_sys = BATCH_SYS_OPEN;
            st.io_bytes = 0;
            st.active = true;
            st.opened_ok = false;

            struct io_uring_sqe* s1 = io_uring_get_sqe(&w.ring);
            int eff_dir_fd = (item.override_dir_fd >= 0) ? item.override_dir_fd : job->dir_fd;
            PrepOpenDirectSqe(
                s1, job->use_openat2, eff_dir_fd, item.path.c_str(),
                open_flags, job->mode, job->resolve_flags, &st.how, slot
            );
            s1->flags |= IOSQE_IO_LINK;
            io_uring_sqe_set_data64(s1, slot);

            struct io_uring_sqe* s2 = io_uring_get_sqe(&w.ring);
            io_uring_prep_write(
                s2,
                static_cast<int>(slot),
                item.write_ptr,
                static_cast<unsigned int>(item.write_len),
                is_append ? static_cast<uint64_t>(-1) : 0ULL
            );
            s2->flags |= IOSQE_FIXED_FILE | IOSQE_IO_HARDLINK;
            io_uring_sqe_set_data64(s2, slot);

            if (job->flush_after_write) {
                struct io_uring_sqe* s3 = io_uring_get_sqe(&w.ring);
                io_uring_prep_fsync(s3, static_cast<int>(slot), 0);
                s3->flags |= IOSQE_FIXED_FILE | IOSQE_IO_HARDLINK;
                io_uring_sqe_set_data64(s3, slot);
            }

            struct io_uring_sqe* s_close = io_uring_get_sqe(&w.ring);
            io_uring_prep_close_direct(s_close, slot);
            io_uring_sqe_set_data64(s_close, slot);

            sqes += chain_len;
            in_flight_cqes += chain_len;
        }

        if (completed >= total) break;

        unsigned wait_nr = (cursor >= total)
            ? in_flight_cqes
            : (in_flight_cqes >= 12U ? 12U : in_flight_cqes);
        if (wait_nr == 0U) wait_nr = 1U;

        int sret = -EINTR;
        while ((sret = io_uring_submit_and_wait(&w.ring, wait_nr)) == -EINTR) {
            if (stop_flag.load(std::memory_order_acquire)) break;
        }
        if (sret < 0) {
            (void)AbortShardRingAfterError(w, in_flight_cqes, stop_flag);
            int fatal_err = (sret == -EINTR) ? ECANCELED : -sret;
            for (uint32_t k = 0; k < SHARD_MAX_CHAINS; ++k) {
                if (slots[k].active) {
                    job->items[slots[k].item_idx].saved_errno = fatal_err;
                    job->items[slots[k].item_idx].syscall_id = BATCH_SYS_WRITE;
                    slots[k].active = false;
                    completed++;
                }
            }
            while (cursor < total) {
                size_t rem_idx = my_indices[cursor++];
                job->items[rem_idx].saved_errno = fatal_err;
                job->items[rem_idx].syscall_id = BATCH_SYS_WRITE;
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
            if (URING_UNLIKELY(slot >= SHARD_MAX_CHAINS)) continue;
            int res = cqe->res;
            ShardChainSlot& st = slots[slot];
            int cur_stage = st.stage++;

            if (cur_stage == 0) {
                if (res >= 0) {
                    st.opened_ok = true;
                } else if (st.err == 0) {
                    st.err = -res;
                    st.err_sys = BATCH_SYS_OPEN;
                }
            } else if (cur_stage == 1) {
                if (res < 0) {
                    if (st.err == 0 && -res != ECANCELED) {
                        st.err = -res;
                        st.err_sys = BATCH_SYS_WRITE;
                    }
                } else {
                    st.io_bytes = static_cast<size_t>(res);
                }
            } else if (job->flush_after_write && cur_stage == 2) {
                if (res < 0 && st.err == 0 && -res != ECANCELED) {
                    st.err = -res;
                    st.err_sys = BATCH_SYS_FSYNC;
                }
            } else {
                BatchFileItem& item = job->items[st.item_idx];
                if (IsRetryableRingErrno(st.err) || (st.err == 0 && st.io_bytes < item.write_len)) {
                    bool already_opened = st.opened_ok;
                    size_t already_written = (st.err == 0 || st.err_sys == BATCH_SYS_FSYNC || st.err_sys == BATCH_SYS_WRITE)
                        ? st.io_bytes
                        : 0;
                    (void)deferred_fallbacks.push_back({st.item_idx, already_written, already_opened});
                } else if (st.err != 0) {
                    item.saved_errno = st.err;
                    item.syscall_id = st.err_sys;
                }
                st.active = false;
                free_slots[free_top++] = slot;
                completed++;
            }
        }
        if (count > 0) {
            io_uring_cq_advance(&w.ring, count);
            in_flight_cqes = (count >= in_flight_cqes) ? 0U : (in_flight_cqes - count);
        }
        if (!deferred_fallbacks.empty()) {
            for (const auto& fb : deferred_fallbacks) {
                FinishWriteFallback(job, job->items[fb.item_idx], raw_open_flags, job->mode, job->flush_after_write,
                    fb.already_written, fb.already_opened);
            }
            deferred_fallbacks.clear();
        }
    }

    (void)shard_id;
    job->AddRingMetrics(sqes, submits, cqes);
}

static inline void RunShardWrite(uint32_t shard_id, ShardWorker& w, ShardedBatchJob* job, const std::atomic<bool>& stop_flag) {
    std::vector<size_t> my_indices;
    my_indices.reserve(job->items.size() / SHARD_COUNT + 4);
    for (size_t i = 0; i < job->items.size(); ++i) {
        if (job->items[i].target_shard == shard_id) {
            my_indices.push_back(i);
        }
    }
    if (my_indices.empty()) return;

    if (!job->atomic_write) {
        RunShardWriteCore(shard_id, w, job, my_indices, job->open_flags, stop_flag);
        return;
    }

    static constexpr size_t MAX_ATOMIC_WAVE_FDS = 256;
    static std::atomic<uint64_t> g_atomic_seq{0};
    size_t total = my_indices.size();
    std::vector<ScopedFd> owned_parent_fds;
    std::unordered_map<std::string, int> parent_fd_cache;

    size_t pos = 0;
    while (pos < total) {
        owned_parent_fds.clear();
        parent_fd_cache.clear();
        std::vector<std::string> orig_paths;
        std::vector<std::string> tmp_paths;
        std::vector<std::string> rename_targets;
        std::vector<int> item_dir_fds;
        std::vector<size_t> active_indices;

        while (pos < total) {
            if (job->use_openat2 && owned_parent_fds.size() >= MAX_ATOMIC_WAVE_FDS) {
                break;
            }
            size_t idx = my_indices[pos++];
            std::string orig = std::move(job->items[idx].path);
            uint64_t seq = g_atomic_seq.fetch_add(1, std::memory_order_relaxed);
            if (job->use_openat2) {
                int parent_fd = -1;
                std::string base_name;
                int prep_err = 0;
                BatchSyscallId prep_sys = BATCH_SYS_OPENAT2;
                if (!PrepareBeneathAtomicParent(
                        job->dir_fd,
                        job->resolve_flags,
                        orig,
                        owned_parent_fds,
                        parent_fd_cache,
                        &parent_fd,
                        &base_name,
                        &prep_err,
                        &prep_sys
                    )) {
                    job->items[idx].saved_errno = prep_err;
                    job->items[idx].syscall_id = prep_sys;
                    job->items[idx].path = std::move(orig);
                    continue;
                }
                item_dir_fds.push_back(parent_fd);
                job->items[idx].override_dir_fd = parent_fd;
                std::string tmp = MakeTempBasename(shard_id, seq);
                job->items[idx].path = tmp;
                tmp_paths.push_back(std::move(tmp));
                rename_targets.push_back(std::move(base_name));
            } else {
                item_dir_fds.push_back(job->dir_fd);
                std::string tmp = MakeIntraDirTempPath(orig, shard_id, seq);
                job->items[idx].path = tmp;
                tmp_paths.push_back(std::move(tmp));
                rename_targets.push_back(orig);
            }
            orig_paths.push_back(std::move(orig));
            active_indices.push_back(idx);
        }

        if (active_indices.empty()) continue;

        RunShardWriteCore(shard_id, w, job, active_indices, O_WRONLY | O_CREAT | O_EXCL, stop_flag);

        std::vector<AtomicRenameEntry> rename_entries;
        rename_entries.reserve(active_indices.size());
        for (size_t k = 0; k < active_indices.size(); ++k) {
            size_t idx = active_indices[k];
            job->items[idx].path = std::move(orig_paths[k]);
            job->items[idx].override_dir_fd = -1;
            if (job->items[idx].saved_errno == 0) {
                rename_entries.push_back(AtomicRenameEntry{
                    idx,
                    item_dir_fds[k],
                    std::move(tmp_paths[k]),
                    std::move(rename_targets[k]),
                });
            } else {
                CleanupAtomicTempFile(item_dir_fds[k], tmp_paths[k]);
            }
        }

        RenameAtomicBatchOnRing(w, job, rename_entries, stop_flag);
    }
}

#endif // URING_FS_INTERNAL_SHARD_OPS_HPP

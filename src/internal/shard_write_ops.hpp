#ifndef URING_FS_INTERNAL_SHARD_WRITE_OPS_HPP
#define URING_FS_INTERNAL_SHARD_WRITE_OPS_HPP

#include "shard_atomic_write.hpp"
#include "shard_ring_batch.hpp"

static inline void RunShardWriteCore(
    uint32_t shard_id,
    ShardWorker& w,
    ShardedBatchJob* job,
    const std::vector<size_t>& my_indices,
    int raw_open_flags,
    const std::atomic<bool>& stop_flag
) {
    if (my_indices.empty()) return;

    const auto& wp = job->write_payload();
    if (!w.ring_ok || !w.direct_ok) {
        for (size_t idx : my_indices) {
            FinishWriteFallback(job, job->items[idx], raw_open_flags, wp.mode, wp.flush_after_write, 0, false);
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

    struct WriteFallbackTask {
        size_t item_idx;
        size_t already_written;
        bool already_opened;
    };
    InplaceVector<WriteFallbackTask, SHARD_MAX_CHAINS> deferred_fallbacks;

    const uint32_t chain_len = wp.flush_after_write ? 4U : 3U;
    const int open_flags = raw_open_flags & ~O_CLOEXEC;
    const bool is_append = (raw_open_flags & O_APPEND) != 0;
    uint64_t sqes = 0;
    uint64_t submits = 0;
    uint64_t cqes = 0;

    RunShardLinkedChainBatch(
        w,
        my_indices.size(),
        SHARD_MAX_CHAINS,
        chain_len,
        stop_flag,
        &sqes,
        &submits,
        &cqes,
        [&](size_t pos, const ShardChainSlot* slots) -> bool {
            if (!has_dup_paths) return true;
            std::string_view p = job->items[my_indices[pos]].path;
            for (uint32_t k = 0; k < SHARD_MAX_CHAINS; ++k) {
                if (slots[k].active && job->items[my_indices[slots[k].item_idx]].path == p) {
                    return false;
                }
            }
            return true;
        },
        [&](size_t pos) -> bool {
            BatchFileItem& item = job->items[my_indices[pos]];
            if (item.write_len > MAX_IO_CHUNK) {
                FinishWriteFallback(job, item, raw_open_flags, wp.mode, wp.flush_after_write, 0, false);
                return true;
            }
            return false;
        },
        [&](uint32_t slot, size_t pos, ShardChainSlot& st) {
            BatchFileItem& item = job->items[my_indices[pos]];
            struct io_uring_sqe* s1 = io_uring_get_sqe(&w.ring);
            int eff_dir_fd = (item.override_dir_fd >= 0) ? item.override_dir_fd : job->dir_fd;
            PrepOpenDirectSqe(
                s1, job->use_openat2, eff_dir_fd, item.path.c_str(),
                open_flags, wp.mode, job->resolve_flags, &st.how, slot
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

            if (wp.flush_after_write) {
                struct io_uring_sqe* s3 = io_uring_get_sqe(&w.ring);
                io_uring_prep_fsync(s3, static_cast<int>(slot), 0);
                s3->flags |= IOSQE_FIXED_FILE | IOSQE_IO_HARDLINK;
                io_uring_sqe_set_data64(s3, slot);
            }

            struct io_uring_sqe* s_close = io_uring_get_sqe(&w.ring);
            io_uring_prep_close_direct(s_close, slot);
            io_uring_sqe_set_data64(s_close, slot);
        },
        [&](uint32_t /*slot*/, ShardChainSlot& st, int cur_stage, int res) {
            if (cur_stage == 0) {
                if (res >= 0) {
                    st.opened_ok = true;
                } else if (st.err == 0) {
                    st.err = -res;
                    st.err_sys = BatchSyscallId::Open;
                }
            } else if (cur_stage == 1) {
                if (res < 0) {
                    if (st.err == 0 && (st.opened_ok || -res != ECANCELED)) {
                        st.err = -res;
                        st.err_sys = BatchSyscallId::Write;
                    }
                } else {
                    st.io_bytes = static_cast<size_t>(res);
                }
            } else if (wp.flush_after_write && cur_stage == 2) {
                if (res < 0 && st.err == 0 && (st.opened_ok || -res != ECANCELED)) {
                    st.err = -res;
                    st.err_sys = BatchSyscallId::Fsync;
                }
            }
        },
        [&](uint32_t /*slot*/, ShardChainSlot& st) {
            size_t item_idx = my_indices[st.item_idx];
            BatchFileItem& item = job->items[item_idx];
            if (IsRetryableRingErrno(st.err) || (st.err == 0 && st.io_bytes < item.write_len)) {
                bool already_opened = st.opened_ok;
                size_t already_written = (st.err == 0 || st.err_sys == BatchSyscallId::Fsync || st.err_sys == BatchSyscallId::Write)
                    ? st.io_bytes
                    : 0;
                (void)deferred_fallbacks.push_back({item_idx, already_written, already_opened});
            } else if (st.err != 0) {
                item.saved_errno = st.err;
                item.syscall_id = st.err_sys;
            }
        },
        [&]() {
            if (!deferred_fallbacks.empty()) {
                for (const auto& fb : deferred_fallbacks) {
                    FinishWriteFallback(job, job->items[fb.item_idx], raw_open_flags, wp.mode, wp.flush_after_write,
                        fb.already_written, fb.already_opened);
                }
                deferred_fallbacks.clear();
            }
        },
        [&](size_t pos, int fatal_err) {
            BatchFileItem& item = job->items[my_indices[pos]];
            item.saved_errno = fatal_err;
            item.syscall_id = BatchSyscallId::Write;
        }
    );

    (void)shard_id;
    job->AddRingMetrics(sqes, submits, cqes);
}

static inline void RunShardWrite(uint32_t shard_id, ShardWorker& w, ShardedBatchJob* job, const std::atomic<bool>& stop_flag) {
    std::vector<size_t> my_indices = job->CollectShardIndices(shard_id);
    if (my_indices.empty()) return;

    const auto& wp = job->write_payload();
    if (!wp.atomic_write) {
        RunShardWriteCore(shard_id, w, job, my_indices, wp.open_flags, stop_flag);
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
                BatchSyscallId prep_sys = BatchSyscallId::Openat2;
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

#endif // URING_FS_INTERNAL_SHARD_WRITE_OPS_HPP

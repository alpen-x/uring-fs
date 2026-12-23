#ifndef URING_FS_INTERNAL_SHARD_READ_OPS_HPP
#define URING_FS_INTERNAL_SHARD_READ_OPS_HPP

#include "shard_ring_batch.hpp"

static inline void RunShardRead(
    uint32_t shard_id,
    ShardWorker& w,
    ShardedBatchJob* job,
    const std::atomic<bool>& stop_flag
) {
    std::vector<size_t> my_indices = job->CollectShardIndices(shard_id);
    if (my_indices.empty()) return;

    ShardSlab local_slab;
    size_t opt_size = job->read_payload().optimistic_read_size;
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

    InplaceVector<size_t, SHARD_MAX_CHAINS> deferred_fallbacks;
    size_t total = my_indices.size();
    uint64_t sqes = 0;
    uint64_t submits = 0;
    uint64_t cqes = 0;

    RunShardLinkedChainBatch(
        w,
        total,
        max_chains,
        3U,
        stop_flag,
        &sqes,
        &submits,
        &cqes,
        [&](size_t /*pos*/, const ShardChainSlot* /*slots*/) { return true; },
        [&](size_t /*pos*/) { return false; },
        [&](uint32_t slot, size_t pos, ShardChainSlot& st) {
            BatchFileItem& item = job->items[my_indices[pos]];

            struct io_uring_sqe* s1 = io_uring_get_sqe(&w.ring);
            PrepOpenDirectSqe(
                s1, job->use_openat2, job->dir_fd, item.path.c_str(),
                O_RDONLY, 0, job->resolve_flags, &st.how, slot
            );
            s1->flags |= IOSQE_IO_LINK;
            io_uring_sqe_set_data64(s1, slot);

            struct io_uring_sqe* s2 = io_uring_get_sqe(&w.ring);
            io_uring_prep_read(
                s2, static_cast<int>(slot),
                w.scratch + static_cast<size_t>(slot) * opt_size,
                static_cast<unsigned int>(opt_size), 0
            );
            s2->flags |= IOSQE_FIXED_FILE | IOSQE_IO_HARDLINK;
            io_uring_sqe_set_data64(s2, slot);

            struct io_uring_sqe* s3 = io_uring_get_sqe(&w.ring);
            io_uring_prep_close_direct(s3, slot);
            io_uring_sqe_set_data64(s3, slot);
        },
        [&](uint32_t /*slot*/, ShardChainSlot& st, int cur_stage, int res) {
            if (cur_stage == 0) {
                if (res >= 0) {
                    st.opened_ok = true;
                } else if (st.err == 0) {
                    st.err = -res;
                    st.err_sys = BatchSyscallId::Open;
                }
            } else {
                if (res < 0) {
                    if (st.err == 0 && (st.opened_ok || -res != ECANCELED)) {
                        st.err = -res;
                        st.err_sys = BatchSyscallId::Read;
                    }
                } else {
                    st.io_bytes = static_cast<size_t>(res);
                }
            }
        },
        [&](uint32_t slot, ShardChainSlot& st) {
            size_t item_idx = my_indices[st.item_idx];
            BatchFileItem& item = job->items[item_idx];
            const char* slot_buf = w.scratch + static_cast<size_t>(slot) * opt_size;
            if (IsRetryableRingErrno(st.err) || (st.err == 0 && st.io_bytes == opt_size)) {
                (void)deferred_fallbacks.push_back(item_idx);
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
                    item.syscall_id = BatchSyscallId::Read;
                } else {
                    item.shard_idx = static_cast<int32_t>(shard_id);
                    item.slab_offset = off;
                    item.bytes_read = st.io_bytes;
                }
            }
        },
        [&]() {
            if (!deferred_fallbacks.empty()) {
                for (size_t fb_idx : deferred_fallbacks) {
                    FinishReadFallback(job, job->items[fb_idx], local_slab, static_cast<int32_t>(shard_id));
                }
                deferred_fallbacks.clear();
            }
        },
        [&](size_t pos, int fatal_err) {
            BatchFileItem& item = job->items[my_indices[pos]];
            item.saved_errno = fatal_err;
            item.syscall_id = BatchSyscallId::Read;
        }
    );

    job->slabs[shard_id] = std::move(local_slab);
    job->AddRingMetrics(sqes, submits, cqes);
}

#endif // URING_FS_INTERNAL_SHARD_READ_OPS_HPP

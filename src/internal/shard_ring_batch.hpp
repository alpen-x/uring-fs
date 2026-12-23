#ifndef URING_FS_INTERNAL_SHARD_RING_BATCH_HPP
#define URING_FS_INTERNAL_SHARD_RING_BATCH_HPP

#include "shard_fallbacks.hpp"

template <typename PrepFn, typename OnCqeFn, typename OnFatalFn>
static inline void RunRingItemBatch(
    ShardWorker& w,
    size_t total,
    const std::atomic<bool>& stop_flag,
    uint64_t* out_sqes,
    uint64_t* out_submits,
    uint64_t* out_cqes,
    PrepFn&& prep_sqe,
    OnCqeFn&& on_cqe,
    OnFatalFn&& on_fatal
) {
    if (total == 0) return;
    struct io_uring* ring = &w.ring;

    InplaceVector<uint32_t, SHARD_MAX_CHAINS> free_slots;
    for (uint32_t s = 0; s < SHARD_MAX_CHAINS; ++s) {
        (void)free_slots.push_back(SHARD_MAX_CHAINS - 1U - s);
    }

    size_t slot_item[SHARD_MAX_CHAINS]{};
    bool slot_active[SHARD_MAX_CHAINS]{};
    size_t cursor = 0;
    size_t completed = 0;
    uint32_t in_flight = 0;

    while (completed < total) {
        while (cursor < total && !free_slots.empty() && io_uring_sq_space_left(ring) >= 1) {
            uint32_t slot = free_slots.back();
            free_slots.pop_back();
            size_t pos = cursor++;
            slot_item[slot] = pos;
            slot_active[slot] = true;

            struct io_uring_sqe* sqe = io_uring_get_sqe(ring);
            prep_sqe(sqe, slot, pos);
            io_uring_sqe_set_data64(sqe, slot);
            (*out_sqes)++;
            in_flight++;
        }

        unsigned wait_nr = (cursor >= total) ? in_flight : (in_flight >= 16U ? 16U : in_flight);
        if (wait_nr == 0U) wait_nr = 1U;

        int sret = -EINTR;
        while ((sret = io_uring_submit_and_wait(ring, wait_nr)) == -EINTR) {
            if (stop_flag.load(std::memory_order_acquire)) break;
        }
        if (URING_UNLIKELY(sret < 0)) {
            (void)AbortShardRingAfterError(w, in_flight, stop_flag);
            int fatal_err = (sret == -EINTR) ? ECANCELED : -sret;
            for (uint32_t k = 0; k < SHARD_MAX_CHAINS; ++k) {
                if (slot_active[k]) {
                    on_fatal(slot_item[k], fatal_err);
                    slot_active[k] = false;
                    completed++;
                }
            }
            while (cursor < total) {
                on_fatal(cursor++, fatal_err);
                completed++;
            }
            break;
        }
        (*out_submits)++;

        struct io_uring_cqe* cqe = nullptr;
        unsigned head = 0;
        unsigned count = 0;
        io_uring_for_each_cqe(ring, head, cqe) {
            count++;
            (*out_cqes)++;
            uint32_t slot = static_cast<uint32_t>(io_uring_cqe_get_data64(cqe));
            if (URING_UNLIKELY(slot >= SHARD_MAX_CHAINS || !slot_active[slot])) {
                continue;
            }
            size_t pos = slot_item[slot];
            slot_active[slot] = false;
            on_cqe(slot, pos, cqe->res);
            (void)free_slots.push_back(slot);
            completed++;
        }
        if (count > 0) {
            io_uring_cq_advance(ring, count);
            in_flight = (count >= in_flight) ? 0U : (in_flight - count);
        }
    }
}

template <typename CanIssueFn, typename ShouldSkipFn, typename PrepChainFn, typename OnStageCqeFn, typename OnChainDoneFn, typename DrainFallbacksFn, typename OnFatalFn>
static inline void RunShardLinkedChainBatch(
    ShardWorker& w,
    size_t total,
    uint32_t max_chains,
    uint32_t chain_len,
    const std::atomic<bool>& stop_flag,
    uint64_t* out_sqes,
    uint64_t* out_submits,
    uint64_t* out_cqes,
    CanIssueFn&& can_issue,
    ShouldSkipFn&& should_skip,
    PrepChainFn&& prep_chain,
    OnStageCqeFn&& on_stage_cqe,
    OnChainDoneFn&& on_chain_done,
    DrainFallbacksFn&& drain_fallbacks,
    OnFatalFn&& on_fatal
) {
    if (total == 0) return;

    ShardChainSlot slots[SHARD_MAX_CHAINS];
    uint32_t free_slots[SHARD_MAX_CHAINS];
    uint32_t free_top = max_chains;
    for (uint32_t s = 0; s < max_chains; ++s) {
        free_slots[s] = max_chains - 1U - s;
    }

    size_t cursor = 0;
    size_t completed = 0;
    uint32_t in_flight_cqes = 0;
    const unsigned max_wait = (max_chains <= 4U) ? 3U : 12U;

    while (completed < total) {
        while (cursor < total && free_top > 0 && io_uring_sq_space_left(&w.ring) >= chain_len) {
            if (!can_issue(cursor, slots)) {
                break;
            }
            if (should_skip(cursor)) {
                cursor++;
                completed++;
                continue;
            }
            size_t pos = cursor++;
            uint32_t slot = free_slots[--free_top];

            ShardChainSlot& st = slots[slot];
            st.item_idx = pos;
            st.stage = 0;
            st.err = 0;
            st.err_sys = BatchSyscallId::Open;
            st.io_bytes = 0;
            st.active = true;
            st.opened_ok = false;

            prep_chain(slot, pos, st);
            *out_sqes += chain_len;
            in_flight_cqes += chain_len;
        }

        if (completed >= total) break;

        unsigned wait_nr = (cursor >= total)
            ? in_flight_cqes
            : (in_flight_cqes >= max_wait ? max_wait : in_flight_cqes);
        if (wait_nr == 0U) wait_nr = 1U;

        int sret = -EINTR;
        while ((sret = io_uring_submit_and_wait(&w.ring, wait_nr)) == -EINTR) {
            if (stop_flag.load(std::memory_order_acquire)) break;
        }
        if (URING_UNLIKELY(sret < 0)) {
            (void)AbortShardRingAfterError(w, in_flight_cqes, stop_flag);
            int fatal_err = (sret == -EINTR) ? ECANCELED : -sret;
            for (uint32_t k = 0; k < max_chains; ++k) {
                if (slots[k].active) {
                    on_fatal(slots[k].item_idx, fatal_err);
                    slots[k].active = false;
                    completed++;
                }
            }
            while (cursor < total) {
                on_fatal(cursor++, fatal_err);
                completed++;
            }
            break;
        }
        (*out_submits)++;

        struct io_uring_cqe* cqe = nullptr;
        unsigned head = 0;
        unsigned count = 0;
        io_uring_for_each_cqe(&w.ring, head, cqe) {
            count++;
            (*out_cqes)++;
            uint64_t raw_slot = io_uring_cqe_get_data64(cqe);
            if (URING_UNLIKELY(raw_slot >= max_chains || !slots[raw_slot].active)) continue;
            uint32_t slot = static_cast<uint32_t>(raw_slot);
            ShardChainSlot& st = slots[slot];
            int cur_stage = st.stage++;
            if (static_cast<uint32_t>(cur_stage) + 1U < chain_len) {
                on_stage_cqe(slot, st, cur_stage, cqe->res);
            } else {
                on_chain_done(slot, st);
                st.active = false;
                free_slots[free_top++] = slot;
                completed++;
            }
        }
        if (count > 0) {
            io_uring_cq_advance(&w.ring, count);
            in_flight_cqes = (count >= in_flight_cqes) ? 0U : (in_flight_cqes - count);
        }
        drain_fallbacks();
    }
}

#endif // URING_FS_INTERNAL_SHARD_RING_BATCH_HPP

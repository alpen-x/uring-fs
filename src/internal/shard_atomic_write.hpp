#ifndef URING_FS_INTERNAL_SHARD_ATOMIC_WRITE_HPP
#define URING_FS_INTERNAL_SHARD_ATOMIC_WRITE_HPP

#include "shard_fallbacks.hpp"

static inline std::string MakeIntraDirTempPath(
    const std::string& target_path,
    uint32_t shard_id,
    uint64_t seq
) {
    size_t slash = target_path.rfind('/');
    std::string prefix = (slash == std::string::npos) ? std::string() : target_path.substr(0, slash + 1);
    return prefix + ".uring-tmp-" + std::to_string(static_cast<long>(getpid())) +
        "-" + std::to_string(shard_id) + "-" + std::to_string(seq);
}

static inline void CleanupAtomicTempFile(int dir_fd, const std::string& tmp_path) {
    (void)unlinkat(dir_fd, tmp_path.c_str(), 0);
}

static inline void RenameAtomicBatchOnRing(
    ShardWorker& w,
    ShardedBatchJob* job,
    const std::vector<size_t>& ok_indices,
    const std::vector<std::string>& tmp_paths,
    const std::atomic<bool>& stop_flag
) {
    if (ok_indices.empty()) return;

    auto rename_fallback = [&](size_t item_idx, const std::string& tmp_p) {
        if (::renameat(job->dir_fd, tmp_p.c_str(), job->dir_fd, job->items[item_idx].path.c_str()) < 0) {
            job->items[item_idx].saved_errno = errno;
            job->items[item_idx].syscall_id = BATCH_SYS_WRITE;
            CleanupAtomicTempFile(job->dir_fd, tmp_p);
        }
    };

    if (!w.ring_ok) {
        for (size_t k = 0; k < ok_indices.size(); ++k) {
            rename_fallback(ok_indices[k], tmp_paths[k]);
        }
        return;
    }

    size_t slot_pos[SHARD_MAX_CHAINS]{};
    uint32_t free_slots[SHARD_MAX_CHAINS];
    uint32_t free_top = SHARD_MAX_CHAINS;
    for (uint32_t s = 0; s < SHARD_MAX_CHAINS; ++s) {
        free_slots[s] = SHARD_MAX_CHAINS - 1U - s;
    }

    size_t cursor = 0;
    size_t completed = 0;
    size_t total = ok_indices.size();
    uint64_t sqes = 0;
    uint64_t submits = 0;
    uint64_t cqes = 0;
    uint32_t in_flight = 0;

    while (completed < total) {
        while (cursor < total && free_top > 0 && io_uring_sq_space_left(&w.ring) >= 1) {
            uint32_t slot = free_slots[--free_top];
            size_t pos = cursor++;
            size_t item_idx = ok_indices[pos];
            slot_pos[slot] = pos;
            struct io_uring_sqe* sqe = io_uring_get_sqe(&w.ring);
            io_uring_prep_renameat(
                sqe,
                job->dir_fd,
                tmp_paths[pos].c_str(),
                job->dir_fd,
                job->items[item_idx].path.c_str(),
                0
            );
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
                size_t rem_pos = cursor++;
                size_t rem_idx = ok_indices[rem_pos];
                job->items[rem_idx].saved_errno = fatal_err;
                job->items[rem_idx].syscall_id = BATCH_SYS_WRITE;
                CleanupAtomicTempFile(job->dir_fd, tmp_paths[rem_pos]);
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
            size_t pos = slot_pos[slot];
            size_t item_idx = ok_indices[pos];
            if (cqe->res < 0) {
                int err = -cqe->res;
                if (err == EAGAIN || err == EINTR || err == ENOSYS) {
                    rename_fallback(item_idx, tmp_paths[pos]);
                } else {
                    job->items[item_idx].saved_errno = err;
                    job->items[item_idx].syscall_id = BATCH_SYS_WRITE;
                    CleanupAtomicTempFile(job->dir_fd, tmp_paths[pos]);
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

    job->total_sqes.fetch_add(sqes, std::memory_order_relaxed);
    job->total_submits.fetch_add(submits, std::memory_order_relaxed);
    job->total_cqes.fetch_add(cqes, std::memory_order_relaxed);
}

#endif // URING_FS_INTERNAL_SHARD_ATOMIC_WRITE_HPP

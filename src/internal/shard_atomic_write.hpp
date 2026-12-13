#ifndef URING_FS_INTERNAL_SHARD_ATOMIC_WRITE_HPP
#define URING_FS_INTERNAL_SHARD_ATOMIC_WRITE_HPP

#include "shard_ring_batch.hpp"

static inline std::string MakeIntraDirTempPath(
    std::string_view target_path,
    uint32_t shard_id,
    uint64_t seq
) {
    size_t slash = target_path.rfind('/');
    std::string prefix = (slash == std::string_view::npos) ? std::string() : std::string(target_path.substr(0, slash + 1));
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

    uint64_t sqes = 0;
    uint64_t submits = 0;
    uint64_t cqes = 0;

    RunRingItemBatch(
        &w.ring,
        ok_indices.size(),
        stop_flag,
        &sqes,
        &submits,
        &cqes,
        [&](struct io_uring_sqe* sqe, uint32_t /*slot*/, size_t pos) {
            size_t item_idx = ok_indices[pos];
            io_uring_prep_renameat(
                sqe,
                job->dir_fd,
                tmp_paths[pos].c_str(),
                job->dir_fd,
                job->items[item_idx].path.c_str(),
                0
            );
        },
        [&](uint32_t /*slot*/, size_t pos, int res) {
            if (res >= 0) return;
            size_t item_idx = ok_indices[pos];
            int err = -res;
            if (IsRetryableRingErrno(err)) {
                rename_fallback(item_idx, tmp_paths[pos]);
            } else {
                job->items[item_idx].saved_errno = err;
                job->items[item_idx].syscall_id = BATCH_SYS_WRITE;
                CleanupAtomicTempFile(job->dir_fd, tmp_paths[pos]);
            }
        },
        [&](size_t pos, int fatal_err) {
            size_t item_idx = ok_indices[pos];
            job->items[item_idx].saved_errno = fatal_err;
            job->items[item_idx].syscall_id = BATCH_SYS_WRITE;
            CleanupAtomicTempFile(job->dir_fd, tmp_paths[pos]);
        }
    );

    job->AddRingMetrics(sqes, submits, cqes);
}

#endif // URING_FS_INTERNAL_SHARD_ATOMIC_WRITE_HPP

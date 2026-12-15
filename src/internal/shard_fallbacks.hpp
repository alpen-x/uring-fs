#ifndef URING_FS_INTERNAL_SHARD_FALLBACKS_HPP
#define URING_FS_INTERNAL_SHARD_FALLBACKS_HPP

#include "shard_slab.hpp"

struct ShardChainSlot {
    size_t item_idx = 0;
    int stage = 0;
    int err = 0;
    BatchSyscallId err_sys = BATCH_SYS_OPEN;
    size_t io_bytes = 0;
    bool active = false;
    bool opened_ok = false;
    struct open_how how{};
};

struct alignas(64) ShardWorker {
    std::thread thread;
    struct io_uring ring{};
    bool ring_ok = false;
    bool direct_ok = false;
    char* scratch = nullptr;
    size_t scratch_cap_bytes = 0;

    ShardWorker() = default;
    ~ShardWorker() {
        ExitRing();
        FreeScratch();
    }
    ShardWorker(const ShardWorker&) = delete;
    ShardWorker& operator=(const ShardWorker&) = delete;

    inline bool EnsureScratch(size_t opt_size, uint32_t max_chains) {
        if (opt_size == 0 || max_chains == 0) return true;
        static constexpr size_t MAX_SCRATCH_BYTES = 64ULL * 1024ULL * 1024ULL;
        if (opt_size > MAX_SCRATCH_BYTES / max_chains) {
            return false;
        }
        size_t needed = static_cast<size_t>(max_chains) * opt_size;
        if (scratch != nullptr && scratch_cap_bytes >= needed) {
            if (scratch_cap_bytes > 16ULL * 1024ULL * 1024ULL && needed <= 4ULL * 1024ULL * 1024ULL) {
                char* shrunk = static_cast<char*>(std::realloc(scratch, needed));
                if (shrunk != nullptr) {
                    scratch = shrunk;
                    scratch_cap_bytes = needed;
                }
            }
            return true;
        }
        char* next = static_cast<char*>(std::realloc(scratch, needed));
        if (!next) return false;
        scratch = next;
        scratch_cap_bytes = needed;
        return true;
    }

    inline void FreeScratch() {
        if (scratch != nullptr) {
            std::free(scratch);
            scratch = nullptr;
        }
        scratch_cap_bytes = 0;
    }

    inline void ExitRing() {
        if (ring_ok) {
            io_uring_queue_exit(&ring);
            ring_ok = false;
            direct_ok = false;
        }
    }

    inline void InitRing(bool restrictions_enabled, bool require_restrictions) {
        ExitRing();
        if (restrictions_enabled) {
            int ret = InitRingWithBestFlags(SHARD_RING_DEPTH, &ring, IORING_SETUP_R_DISABLED);
            if (ret == 0) {
                uint32_t allowed = 0;
                if (ApplyRingRestrictions(&ring, &allowed) == 0) {
                    ring_ok = true;
                    direct_ok = (io_uring_register_files_sparse(&ring, SHARD_RING_DEPTH) == 0);
                    return;
                }
                io_uring_queue_exit(&ring);
            }
            if (require_restrictions) {
                ring_ok = false;
                direct_ok = false;
                return;
            }
        }
        if (InitRingWithBestFlags(SHARD_RING_DEPTH, &ring, 0) == 0) {
            ring_ok = true;
            direct_ok = (io_uring_register_files_sparse(&ring, SHARD_RING_DEPTH) == 0);
        }
    }
};

template <typename OnCqeFn>
static inline bool AbortShardRingAfterError(
    ShardWorker& w,
    uint32_t in_flight,
    const std::atomic<bool>& stop_flag,
    OnCqeFn&& on_cqe
) {
    bool drained = DrainRingForShutdown(&w.ring, in_flight, 250, std::forward<OnCqeFn>(on_cqe));
    if (!drained) {
        w.ring_ok = false;
        w.direct_ok = false;
    } else if (!stop_flag.load(std::memory_order_acquire)) {
        w.ExitRing();
    }
    return drained;
}

static inline bool AbortShardRingAfterError(
    ShardWorker& w,
    uint32_t in_flight,
    const std::atomic<bool>& stop_flag
) {
    return AbortShardRingAfterError(w, in_flight, stop_flag, [](uint64_t, int32_t) {});
}

static inline int OpenShardFallbackFd(
    const ShardedBatchJob* job,
    const char* target_path,
    int eff_flags,
    mode_t mode,
    int override_dir_fd = -1
) {
    if (job && job->use_openat2) {
        struct open_how how{};
        PopulateOpenHow(&how, eff_flags, mode, job->resolve_flags, false);
        int dfd = (override_dir_fd >= 0) ? override_dir_fd : job->dir_fd;
        long ret = -1;
        do {
            ret = syscall(SYS_openat2, dfd, target_path, &how, sizeof(how));
        } while (ret < 0 && errno == EINTR);
        return static_cast<int>(ret);
    }
    int fd = -1;
    do {
        fd = open(target_path, eff_flags | O_CLOEXEC, mode);
    } while (fd < 0 && errno == EINTR);
    return fd;
}

static inline void FinishReadFallback(
    const ShardedBatchJob* job,
    BatchFileItem& item,
    ShardSlab& slab,
    int32_t shard_id
) {
    ScopedFd fd(OpenShardFallbackFd(job, item.path.c_str(), O_RDONLY, 0));
    if (fd.fd < 0) {
        item.saved_errno = errno;
        item.syscall_id = BATCH_SYS_OPEN;
        return;
    }
    struct stat st{};
    if (fstat(fd.fd, &st) < 0) {
        item.saved_errno = errno;
        item.syscall_id = BATCH_SYS_FSTAT;
        return;
    }
    if (S_ISDIR(st.st_mode)) {
        item.saved_errno = EISDIR;
        item.syscall_id = BATCH_SYS_READ;
        return;
    }
    if (st.st_size < 0) {
        item.saved_errno = EIO;
        item.syscall_id = BATCH_SYS_FSTAT;
        return;
    }
    size_t total_size = static_cast<size_t>(st.st_size);
    if (total_size == 0) {
        // Virtual files (/proc/*, /sys/*) report st_size == 0; stream until EOF.
        size_t start_off = slab.len;
        size_t copied = 0;
        char tmp[65536];
        while (true) {
            ssize_t r = read(fd.fd, tmp, sizeof(tmp));
            if (r < 0) {
                if (errno == EINTR) continue;
                item.saved_errno = errno;
                item.syscall_id = BATCH_SYS_READ;
                slab.len = start_off;
                return;
            }
            if (r == 0) break;
            size_t dummy_off = 0;
            if (!slab.Append(tmp, static_cast<size_t>(r), &dummy_off)) {
                item.saved_errno = ENOMEM;
                item.syscall_id = BATCH_SYS_READ;
                slab.len = start_off;
                return;
            }
            copied += static_cast<size_t>(r);
        }
        item.shard_idx = shard_id;
        item.slab_offset = start_off;
        item.bytes_read = copied;
        return;
    }

    size_t start_off = slab.len;
    if (!slab.ReserveExtra(total_size)) {
        item.saved_errno = ENOMEM;
        item.syscall_id = BATCH_SYS_READ;
        return;
    }
    size_t copied = 0;
    while (copied < total_size) {
        size_t rem = total_size - copied;
        size_t chunk = rem > MAX_IO_CHUNK ? MAX_IO_CHUNK : rem;
        ssize_t r = pread(fd.fd, slab.data + start_off + copied, chunk, static_cast<off_t>(copied));
        if (r < 0) {
            if (errno == EINTR) continue;
            item.saved_errno = errno;
            item.syscall_id = BATCH_SYS_READ;
            return;
        }
        if (r == 0) break;
        copied += static_cast<size_t>(r);
    }
    slab.len = start_off + copied;
    item.shard_idx = shard_id;
    item.slab_offset = start_off;
    item.bytes_read = copied;
}

static inline void FinishWriteFallback(
    const ShardedBatchJob* job,
    BatchFileItem& item,
    int open_flags,
    mode_t mode,
    bool flush_after_write,
    size_t already_written,
    bool already_opened
) {
    int eff_flags = open_flags;
    if (already_opened) {
        eff_flags &= ~(O_CREAT | O_EXCL | O_TRUNC);
    }
    ScopedFd fd(OpenShardFallbackFd(job, item.path.c_str(), eff_flags, mode, item.override_dir_fd));
    if (fd.fd < 0) {
        item.saved_errno = errno;
        item.syscall_id = BATCH_SYS_OPEN;
        return;
    }
    size_t written = already_written;
    if (written > item.write_len) written = item.write_len;
    bool is_append = (open_flags & O_APPEND) != 0;
    while (written < item.write_len) {
        size_t rem = item.write_len - written;
        size_t chunk = rem > MAX_IO_CHUNK ? MAX_IO_CHUNK : rem;
        ssize_t w = is_append
            ? write(fd.fd, item.write_ptr + written, chunk)
            : pwrite(fd.fd, item.write_ptr + written, chunk, static_cast<off_t>(written));
        if (w < 0) {
            if (errno == EINTR) continue;
            item.saved_errno = errno;
            item.syscall_id = BATCH_SYS_WRITE;
            return;
        }
        if (w == 0) {
            item.saved_errno = EIO;
            item.syscall_id = BATCH_SYS_WRITE;
            return;
        }
        written += static_cast<size_t>(w);
    }
    if (flush_after_write) {
        int fret = -1;
        do {
            fret = fsync(fd.fd);
        } while (fret < 0 && errno == EINTR);
        if (fret < 0) {
            item.saved_errno = errno;
            item.syscall_id = BATCH_SYS_FSYNC;
            return;
        }
    }
}

#endif // URING_FS_INTERNAL_SHARD_FALLBACKS_HPP

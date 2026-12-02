#ifndef URING_FS_INTERNAL_SHARDED_RING_POOL_HPP
#define URING_FS_INTERNAL_SHARDED_RING_POOL_HPP

#include "ring_types.hpp"
#include <atomic>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>

static constexpr uint32_t SHARD_COUNT = 4;
static constexpr uint32_t SHARD_RING_DEPTH = 256;
static constexpr uint32_t SHARD_MAX_CHAINS = 64;

enum BatchSyscallId : int32_t {
    BATCH_SYS_OPEN = 0,
    BATCH_SYS_READ = 1,
    BATCH_SYS_FSTAT = 2,
    BATCH_SYS_WRITE = 3,
    BATCH_SYS_FSYNC = 4,
    BATCH_SYS_CLOSE = 5,
};

struct BatchFileItem {
    std::string path;
    const char* write_ptr = nullptr;
    std::string owned_utf8;
    size_t write_len = 0;
    uint32_t target_shard = 0;
    int32_t shard_idx = 0;
    size_t slab_offset = 0;
    size_t bytes_read = 0;
    int saved_errno = 0;
    BatchSyscallId syscall_id = BATCH_SYS_OPEN;
};

struct ShardSlab {
    char* data = nullptr;
    size_t len = 0;
    size_t cap = 0;

    inline bool ReserveExtra(size_t extra) {
        if (extra == 0) return true;
        if (len + extra <= cap) return true;
        size_t next_cap = cap ? cap * 2 : 65536;
        while (next_cap < len + extra) {
            next_cap *= 2;
        }
        char* next = static_cast<char*>(std::realloc(data, next_cap));
        if (!next) return false;
        data = next;
        cap = next_cap;
        return true;
    }

    inline bool Append(const char* src, size_t n, size_t* out_offset) {
        *out_offset = len;
        if (n == 0) return true;
        if (!ReserveExtra(n)) return false;
        std::memcpy(data + len, src, n);
        len += n;
        return true;
    }

    inline void Free() {
        if (data != nullptr) {
            std::free(data);
            data = nullptr;
        }
        len = 0;
        cap = 0;
    }
};

struct ShardedBatchJob {
    Napi::Env env;
    Napi::Promise::Deferred deferred;
    bool is_write = false;
    int open_flags = O_RDONLY;
    mode_t mode = 0666;
    bool flush_after_write = false;
    size_t optimistic_read_size = 65536;
    std::vector<BatchFileItem> items;
    std::vector<Napi::ObjectReference> pinned_refs;
    ShardSlab slabs[SHARD_COUNT];
    std::atomic<uint32_t> pending_shards{SHARD_COUNT};
    std::atomic<uint64_t> total_sqes{0};
    std::atomic<uint64_t> total_submits{0};
    std::atomic<uint64_t> total_cqes{0};

    ShardedBatchJob(Napi::Env e)
        : env(e), deferred(Napi::Promise::Deferred::New(e)) {}

    ~ShardedBatchJob() {
        for (uint32_t i = 0; i < SHARD_COUNT; ++i) {
            slabs[i].Free();
        }
        for (auto& ref : pinned_refs) {
            if (!ref.IsEmpty()) {
                ref.Reset();
            }
        }
    }
};

struct ShardChainSlot {
    int item_idx = -1;
    int stage = 0;
    int err = 0;
    BatchSyscallId err_sys = BATCH_SYS_OPEN;
    size_t io_bytes = 0;
    bool active = false;
};

struct ShardWorker {
    std::thread thread;
    struct io_uring ring{};
    bool ring_ok = false;
    bool direct_ok = false;
    char* scratch = nullptr;
    size_t scratch_cap_bytes = 0;

    inline bool EnsureScratch(size_t opt_size, uint32_t max_chains) {
        size_t needed = static_cast<size_t>(max_chains) * opt_size;
        if (needed == 0) return true;
        if (scratch != nullptr && scratch_cap_bytes >= needed) {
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

    inline void InitRing(bool restrictions_enabled) {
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
        }
        if (InitRingWithBestFlags(SHARD_RING_DEPTH, &ring, 0) == 0) {
            ring_ok = true;
            direct_ok = (io_uring_register_files_sparse(&ring, SHARD_RING_DEPTH) == 0);
        }
    }
};

static inline uint32_t Fnv1aShard(const std::string& path) {
    uint32_t h = 2166136261U;
    for (char c : path) {
        h ^= static_cast<uint32_t>(static_cast<unsigned char>(c));
        h *= 16777619U;
    }
    return h % SHARD_COUNT;
}

class ShardedRingPool {
public:
    ShardedRingPool() = default;
    ~ShardedRingPool() {
        StopThreads();
    }
    ShardedRingPool(const ShardedRingPool&) = delete;
    ShardedRingPool& operator=(const ShardedRingPool&) = delete;

    inline bool Init(uv_loop_t* loop, void* ctx_ptr, uv_async_cb complete_cb, bool restrictions_enabled) {
        if (!loop || !complete_cb) return false;
        async_handle_ = new uv_async_t();
        async_handle_->data = ctx_ptr;
        if (uv_async_init(loop, async_handle_, complete_cb) != 0) {
            delete async_handle_;
            async_handle_ = nullptr;
            return false;
        }
        uv_unref(reinterpret_cast<uv_handle_t*>(async_handle_));

        {
            std::lock_guard<std::mutex> lk(work_mtx_);
            stop_ = false;
            reinit_restrictions_ = restrictions_enabled;
            init_done_ = 0;
        }

        for (uint32_t s = 0; s < SHARD_COUNT; ++s) {
            workers_[s].thread = std::thread(&ShardedRingPool::WorkerLoop, this, s);
        }

        std::unique_lock<std::mutex> lk(work_mtx_);
        cv_init_.wait(lk, [this]() { return init_done_ == SHARD_COUNT; });
        ready_ = true;
        for (uint32_t s = 0; s < SHARD_COUNT; ++s) {
            if (!workers_[s].ring_ok || !workers_[s].direct_ok) {
                ready_ = false;
                break;
            }
        }
        return ready_;
    }

    inline bool IsReady() const {
        return ready_;
    }

    inline bool HasActiveWork() const {
        return active_batches_.load(std::memory_order_acquire) > 0;
    }

    inline void Submit(ShardedBatchJob* job) {
        active_batches_.fetch_add(1, std::memory_order_acq_rel);
        if (async_handle_ != nullptr) {
            uv_ref(reinterpret_cast<uv_handle_t*>(async_handle_));
        }
        {
            std::lock_guard<std::mutex> lk(work_mtx_);
            for (uint32_t s = 0; s < SHARD_COUNT; ++s) {
                shard_queues_[s].push_back(job);
            }
        }
        cv_work_.notify_all();
    }

    inline std::vector<ShardedBatchJob*> DrainCompleted() {
        std::vector<ShardedBatchJob*> out;
        {
            std::lock_guard<std::mutex> lk(done_mtx_);
            out.swap(completed_jobs_);
        }
        uint64_t remaining = active_batches_.load(std::memory_order_acquire);
        if (remaining == 0 && async_handle_ != nullptr) {
            uv_unref(reinterpret_cast<uv_handle_t*>(async_handle_));
        }
        return out;
    }

    inline void NotifyBatchResolved() {
        uint64_t prev = active_batches_.fetch_sub(1, std::memory_order_acq_rel);
        if (prev == 1 && async_handle_ != nullptr) {
            uv_unref(reinterpret_cast<uv_handle_t*>(async_handle_));
        }
    }

    inline void ReinitRings(bool restrictions_enabled) {
        if (!ready_) return;
        std::unique_lock<std::mutex> lk(work_mtx_);
        if (stop_) return;
        reinit_restrictions_ = restrictions_enabled;
        reinit_done_ = 0;
        reinit_gen_++;
        cv_work_.notify_all();
        cv_init_.wait(lk, [this]() { return reinit_done_ == SHARD_COUNT || stop_; });
    }

    inline void StopThreads() {
        {
            std::lock_guard<std::mutex> lk(work_mtx_);
            if (stop_) return;
            stop_ = true;
            for (uint32_t s = 0; s < SHARD_COUNT; ++s) {
                shard_queues_[s].clear();
            }
        }
        cv_work_.notify_all();
        for (uint32_t s = 0; s < SHARD_COUNT; ++s) {
            if (workers_[s].thread.joinable()) {
                workers_[s].thread.join();
            }
        }
        {
            std::lock_guard<std::mutex> lk(done_mtx_);
            for (ShardedBatchJob* job : completed_jobs_) {
                delete job;
            }
            completed_jobs_.clear();
        }
        active_batches_.store(0, std::memory_order_release);
        ready_ = false;
    }

    inline uv_async_t* TakeAsyncHandle() {
        uv_async_t* h = async_handle_;
        async_handle_ = nullptr;
        return h;
    }

private:
    ShardWorker workers_[SHARD_COUNT];
    std::deque<ShardedBatchJob*> shard_queues_[SHARD_COUNT];
    std::vector<ShardedBatchJob*> completed_jobs_;
    std::mutex work_mtx_;
    std::mutex done_mtx_;
    std::condition_variable cv_work_;
    std::condition_variable cv_init_;
    uv_async_t* async_handle_ = nullptr;
    std::atomic<uint64_t> active_batches_{0};
    bool ready_ = false;
    bool stop_ = true;
    bool reinit_restrictions_ = true;
    uint32_t init_done_ = 0;
    uint32_t reinit_done_ = 0;
    uint64_t reinit_gen_ = 0;

    static void FinishReadFallback(
        BatchFileItem& item,
        ShardSlab& slab,
        int32_t shard_id,
        const char* initial_buf,
        size_t initial_bytes
    ) {
        int fd = open(item.path.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd < 0) {
            item.saved_errno = errno;
            item.syscall_id = BATCH_SYS_OPEN;
            return;
        }
        struct stat st{};
        if (fstat(fd, &st) < 0) {
            item.saved_errno = errno;
            item.syscall_id = BATCH_SYS_FSTAT;
            close(fd);
            return;
        }
        if (S_ISDIR(st.st_mode)) {
            item.saved_errno = EISDIR;
            item.syscall_id = BATCH_SYS_READ;
            close(fd);
            return;
        }
        size_t total_size = static_cast<size_t>(st.st_size);
        if (total_size == 0) {
            item.shard_idx = shard_id;
            item.slab_offset = slab.len;
            item.bytes_read = 0;
            close(fd);
            return;
        }
        if (initial_bytes > 0 && initial_bytes >= total_size) {
            size_t off = 0;
            if (!slab.Append(initial_buf, total_size, &off)) {
                item.saved_errno = ENOMEM;
                item.syscall_id = BATCH_SYS_READ;
            } else {
                item.shard_idx = shard_id;
                item.slab_offset = off;
                item.bytes_read = total_size;
            }
            close(fd);
            return;
        }

        size_t start_off = slab.len;
        if (!slab.ReserveExtra(total_size)) {
            item.saved_errno = ENOMEM;
            item.syscall_id = BATCH_SYS_READ;
            close(fd);
            return;
        }
        size_t copied = 0;
        if (initial_bytes > 0) {
            std::memcpy(slab.data + start_off, initial_buf, initial_bytes);
            copied = initial_bytes;
        }
        while (copied < total_size) {
            size_t rem = total_size - copied;
            size_t chunk = rem > MAX_IO_CHUNK ? MAX_IO_CHUNK : rem;
            ssize_t r = pread(fd, slab.data + start_off + copied, chunk, static_cast<off_t>(copied));
            if (r < 0) {
                if (errno == EINTR) continue;
                item.saved_errno = errno;
                item.syscall_id = BATCH_SYS_READ;
                close(fd);
                return;
            }
            if (r == 0) break;
            copied += static_cast<size_t>(r);
        }
        slab.len = start_off + copied;
        item.shard_idx = shard_id;
        item.slab_offset = start_off;
        item.bytes_read = copied;
        close(fd);
    }

    static void FinishWriteFallback(
        BatchFileItem& item,
        int open_flags,
        mode_t mode,
        bool flush_after_write
    ) {
        int fd = open(item.path.c_str(), open_flags | O_CLOEXEC, mode);
        if (fd < 0) {
            item.saved_errno = errno;
            item.syscall_id = BATCH_SYS_OPEN;
            return;
        }
        size_t written = 0;
        bool is_append = (open_flags & O_APPEND) != 0;
        while (written < item.write_len) {
            size_t rem = item.write_len - written;
            size_t chunk = rem > MAX_IO_CHUNK ? MAX_IO_CHUNK : rem;
            ssize_t w = is_append
                ? write(fd, item.write_ptr + written, chunk)
                : pwrite(fd, item.write_ptr + written, chunk, static_cast<off_t>(written));
            if (w < 0) {
                if (errno == EINTR) continue;
                item.saved_errno = errno;
                item.syscall_id = BATCH_SYS_WRITE;
                close(fd);
                return;
            }
            if (w == 0) {
                item.saved_errno = EIO;
                item.syscall_id = BATCH_SYS_WRITE;
                close(fd);
                return;
            }
            written += static_cast<size_t>(w);
        }
        if (flush_after_write && fsync(fd) < 0) {
            item.saved_errno = errno;
            item.syscall_id = BATCH_SYS_FSYNC;
            close(fd);
            return;
        }
        close(fd);
    }

    static void RunShardRead(uint32_t shard_id, ShardWorker& w, ShardedBatchJob* job) {
        std::vector<int> my_indices;
        my_indices.reserve(job->items.size() / SHARD_COUNT + 4);
        for (size_t i = 0; i < job->items.size(); ++i) {
            if (job->items[i].target_shard == shard_id) {
                my_indices.push_back(static_cast<int>(i));
            }
        }
        if (my_indices.empty()) return;

        size_t opt_size = job->optimistic_read_size;
        uint32_t max_chains = SHARD_MAX_CHAINS;
        if (opt_size > 16384) {
            size_t target = (1024ULL * 1024ULL) / opt_size;
            if (target < 4) target = 4;
            if (target < max_chains) max_chains = static_cast<uint32_t>(target);
        }
        if (opt_size == 0 || !w.ring_ok || !w.direct_ok || !w.EnsureScratch(opt_size, max_chains)) {
            for (int idx : my_indices) {
                FinishReadFallback(job->items[static_cast<size_t>(idx)], job->slabs[shard_id], static_cast<int32_t>(shard_id), nullptr, 0);
            }
            return;
        }

        ShardChainSlot slots[SHARD_MAX_CHAINS];
        std::vector<uint32_t> free_slots;
        free_slots.reserve(max_chains);
        for (int s = static_cast<int>(max_chains) - 1; s >= 0; --s) {
            free_slots.push_back(static_cast<uint32_t>(s));
        }

        size_t cursor = 0;
        size_t completed = 0;
        size_t total = my_indices.size();
        uint64_t sqes = 0;
        uint64_t submits = 0;
        uint64_t cqes = 0;
        uint32_t in_flight_cqes = 0;

        while (completed < total) {
            while (cursor < total && !free_slots.empty() && io_uring_sq_space_left(&w.ring) >= 3) {
                uint32_t slot = free_slots.back();
                free_slots.pop_back();
                int item_idx = my_indices[cursor++];
                BatchFileItem& item = job->items[static_cast<size_t>(item_idx)];

                ShardChainSlot& st = slots[slot];
                st.item_idx = item_idx;
                st.stage = 0;
                st.err = 0;
                st.err_sys = BATCH_SYS_OPEN;
                st.io_bytes = 0;
                st.active = true;

                struct io_uring_sqe* s1 = io_uring_get_sqe(&w.ring);
                io_uring_prep_openat_direct(s1, AT_FDCWD, item.path.c_str(), O_RDONLY, 0, slot);
                s1->flags |= IOSQE_IO_LINK;
                io_uring_sqe_set_data64(s1, slot);

                struct io_uring_sqe* s2 = io_uring_get_sqe(&w.ring);
                io_uring_prep_read(s2, static_cast<int>(slot), w.scratch + static_cast<size_t>(slot) * opt_size, static_cast<unsigned int>(opt_size), 0);
                s2->flags |= IOSQE_FIXED_FILE | IOSQE_IO_LINK;
                io_uring_sqe_set_data64(s2, slot);

                struct io_uring_sqe* s3 = io_uring_get_sqe(&w.ring);
                io_uring_prep_close_direct(s3, slot);
                io_uring_sqe_set_data64(s3, slot);

                sqes += 3;
                in_flight_cqes += 3;
            }

            unsigned wait_nr = (in_flight_cqes >= 12U) ? 12U : in_flight_cqes;
            if (wait_nr == 0U) wait_nr = 1U;
            int sret = -EINTR;
            for (int attempt = 0; attempt < 8 && sret == -EINTR; ++attempt) {
                sret = io_uring_submit_and_wait(&w.ring, wait_nr);
            }
            if (sret >= 0) {
                submits++;
            }

            struct io_uring_cqe* cqe = nullptr;
            unsigned head = 0;
            unsigned count = 0;
            io_uring_for_each_cqe(&w.ring, head, cqe) {
                count++;
                cqes++;
                uint32_t slot = static_cast<uint32_t>(io_uring_cqe_get_data64(cqe));
                int res = cqe->res;
                ShardChainSlot& st = slots[slot];
                int cur_stage = st.stage++;

                if (cur_stage == 0) {
                    if (res < 0 && st.err == 0) {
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
                    BatchFileItem& item = job->items[static_cast<size_t>(st.item_idx)];
                    const char* slot_buf = w.scratch + static_cast<size_t>(slot) * opt_size;
                    if (st.err == EAGAIN || (st.err == 0 && st.io_bytes == opt_size)) {
                        FinishReadFallback(item, job->slabs[shard_id], static_cast<int32_t>(shard_id),
                            (st.err == 0) ? slot_buf : nullptr, (st.err == 0) ? st.io_bytes : 0);
                    } else if (st.err != 0) {
                        item.saved_errno = st.err;
                        item.syscall_id = st.err_sys;
                    } else {
                        if (job->slabs[shard_id].cap == 0 && st.io_bytes > 0) {
                            (void)job->slabs[shard_id].ReserveExtra(total * st.io_bytes);
                        }
                        size_t off = 0;
                        if (!job->slabs[shard_id].Append(slot_buf, st.io_bytes, &off)) {
                            item.saved_errno = ENOMEM;
                            item.syscall_id = BATCH_SYS_READ;
                        } else {
                            item.shard_idx = static_cast<int32_t>(shard_id);
                            item.slab_offset = off;
                            item.bytes_read = st.io_bytes;
                        }
                    }
                    st.active = false;
                    free_slots.push_back(slot);
                    completed++;
                }
            }
            if (count > 0) {
                io_uring_cq_advance(&w.ring, count);
                in_flight_cqes = (count >= in_flight_cqes) ? 0U : (in_flight_cqes - count);
            }
        }

        job->total_sqes.fetch_add(sqes, std::memory_order_relaxed);
        job->total_submits.fetch_add(submits, std::memory_order_relaxed);
        job->total_cqes.fetch_add(cqes, std::memory_order_relaxed);
    }

    static void RunShardWrite(uint32_t shard_id, ShardWorker& w, ShardedBatchJob* job) {
        std::vector<int> my_indices;
        my_indices.reserve(job->items.size() / SHARD_COUNT + 4);
        for (size_t i = 0; i < job->items.size(); ++i) {
            if (job->items[i].target_shard == shard_id) {
                my_indices.push_back(static_cast<int>(i));
            }
        }
        if (my_indices.empty()) return;

        if (!w.ring_ok || !w.direct_ok) {
            for (int idx : my_indices) {
                FinishWriteFallback(job->items[static_cast<size_t>(idx)], job->open_flags, job->mode, job->flush_after_write);
            }
            return;
        }

        const uint32_t chain_len = job->flush_after_write ? 4U : 3U;
        ShardChainSlot slots[SHARD_MAX_CHAINS];
        std::vector<uint32_t> free_slots;
        free_slots.reserve(SHARD_MAX_CHAINS);
        for (int s = static_cast<int>(SHARD_MAX_CHAINS) - 1; s >= 0; --s) {
            free_slots.push_back(static_cast<uint32_t>(s));
        }

        size_t cursor = 0;
        size_t completed = 0;
        size_t total = my_indices.size();
        uint64_t sqes = 0;
        uint64_t submits = 0;
        uint64_t cqes = 0;
        uint32_t in_flight_cqes = 0;
        int open_flags = job->open_flags & ~O_CLOEXEC;
        bool is_append = (job->open_flags & O_APPEND) != 0;

        while (completed < total) {
            while (cursor < total && !free_slots.empty() && io_uring_sq_space_left(&w.ring) >= chain_len) {
                int item_idx = my_indices[cursor++];
                BatchFileItem& item = job->items[static_cast<size_t>(item_idx)];
                if (item.write_len > MAX_IO_CHUNK) {
                    FinishWriteFallback(item, job->open_flags, job->mode, job->flush_after_write);
                    completed++;
                    continue;
                }

                uint32_t slot = free_slots.back();
                free_slots.pop_back();

                ShardChainSlot& st = slots[slot];
                st.item_idx = item_idx;
                st.stage = 0;
                st.err = 0;
                st.err_sys = BATCH_SYS_OPEN;
                st.io_bytes = 0;
                st.active = true;

                struct io_uring_sqe* s1 = io_uring_get_sqe(&w.ring);
                io_uring_prep_openat_direct(s1, AT_FDCWD, item.path.c_str(), open_flags, job->mode, slot);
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
                s2->flags |= IOSQE_FIXED_FILE | IOSQE_IO_LINK;
                io_uring_sqe_set_data64(s2, slot);

                if (job->flush_after_write) {
                    struct io_uring_sqe* s3 = io_uring_get_sqe(&w.ring);
                    io_uring_prep_fsync(s3, static_cast<int>(slot), 0);
                    s3->flags |= IOSQE_FIXED_FILE | IOSQE_IO_LINK;
                    io_uring_sqe_set_data64(s3, slot);
                }

                struct io_uring_sqe* s_close = io_uring_get_sqe(&w.ring);
                io_uring_prep_close_direct(s_close, slot);
                io_uring_sqe_set_data64(s_close, slot);

                sqes += chain_len;
                in_flight_cqes += chain_len;
            }

            if (completed >= total) break;

            unsigned wait_nr = (in_flight_cqes >= 12U) ? 12U : in_flight_cqes;
            if (wait_nr == 0U) wait_nr = 1U;
            int sret = -EINTR;
            for (int attempt = 0; attempt < 8 && sret == -EINTR; ++attempt) {
                sret = io_uring_submit_and_wait(&w.ring, wait_nr);
            }
            if (sret >= 0) {
                submits++;
            }

            struct io_uring_cqe* cqe = nullptr;
            unsigned head = 0;
            unsigned count = 0;
            io_uring_for_each_cqe(&w.ring, head, cqe) {
                count++;
                cqes++;
                uint32_t slot = static_cast<uint32_t>(io_uring_cqe_get_data64(cqe));
                int res = cqe->res;
                ShardChainSlot& st = slots[slot];
                int cur_stage = st.stage++;

                if (cur_stage == 0) {
                    if (res < 0 && st.err == 0) {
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
                    BatchFileItem& item = job->items[static_cast<size_t>(st.item_idx)];
                    if (st.err == EAGAIN || (st.err == 0 && st.io_bytes < item.write_len)) {
                        FinishWriteFallback(item, job->open_flags, job->mode, job->flush_after_write);
                    } else if (st.err != 0) {
                        item.saved_errno = st.err;
                        item.syscall_id = st.err_sys;
                    }
                    st.active = false;
                    free_slots.push_back(slot);
                    completed++;
                }
            }
            if (count > 0) {
                io_uring_cq_advance(&w.ring, count);
                in_flight_cqes = (count >= in_flight_cqes) ? 0U : (in_flight_cqes - count);
            }
        }

        job->total_sqes.fetch_add(sqes, std::memory_order_relaxed);
        job->total_submits.fetch_add(submits, std::memory_order_relaxed);
        job->total_cqes.fetch_add(cqes, std::memory_order_relaxed);
    }

    inline void WorkerLoop(uint32_t shard_id) {
        ShardWorker& w = workers_[shard_id];
        uint64_t local_reinit_gen = 0;
        {
            std::unique_lock<std::mutex> lk(work_mtx_);
            bool restr = reinit_restrictions_;
            local_reinit_gen = reinit_gen_;
            lk.unlock();

            w.InitRing(restr);

            lk.lock();
            init_done_++;
            if (init_done_ == SHARD_COUNT) {
                cv_init_.notify_all();
            }
        }

        while (true) {
            ShardedBatchJob* job = nullptr;
            bool do_reinit = false;
            bool next_restr = false;
            {
                std::unique_lock<std::mutex> lk(work_mtx_);
                cv_work_.wait(lk, [this, shard_id, local_reinit_gen]() {
                    return stop_ || local_reinit_gen != reinit_gen_ || !shard_queues_[shard_id].empty();
                });
                if (stop_) {
                    break;
                }
                if (local_reinit_gen != reinit_gen_) {
                    local_reinit_gen = reinit_gen_;
                    next_restr = reinit_restrictions_;
                    do_reinit = true;
                } else {
                    job = shard_queues_[shard_id].front();
                    shard_queues_[shard_id].pop_front();
                }
            }

            if (do_reinit) {
                w.InitRing(next_restr);
                std::lock_guard<std::mutex> lk(work_mtx_);
                reinit_done_++;
                if (reinit_done_ == SHARD_COUNT) {
                    cv_init_.notify_all();
                }
                continue;
            }

            if (job) {
                if (job->is_write) {
                    RunShardWrite(shard_id, w, job);
                } else {
                    RunShardRead(shard_id, w, job);
                }
                if (job->pending_shards.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                    {
                        std::lock_guard<std::mutex> lk(done_mtx_);
                        completed_jobs_.push_back(job);
                    }
                    if (async_handle_ != nullptr) {
                        uv_async_send(async_handle_);
                    }
                }
            }
        }

        w.ExitRing();
        w.FreeScratch();
    }
};

#endif // URING_FS_INTERNAL_SHARDED_RING_POOL_HPP

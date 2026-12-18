#ifndef URING_FS_INTERNAL_SHARDED_RING_POOL_HPP
#define URING_FS_INTERNAL_SHARDED_RING_POOL_HPP

#include "posix_offload.hpp"

[[nodiscard]] static inline uint32_t Fnv1aShard(std::string_view path) noexcept {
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

    inline bool Init(
        uv_loop_t* loop,
        void* ctx_ptr,
        uv_async_cb complete_cb,
        bool restrictions_enabled,
        bool require_restrictions,
        int attach_wq_fd = -1
    ) {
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
            stop_flag_.store(false, std::memory_order_release);
            reinit_restrictions_ = restrictions_enabled;
            require_restrictions_ = require_restrictions;
            attach_wq_fd_ = attach_wq_fd;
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
        lk.unlock();

        if (!ready_) {
            StopThreads();
        }
        return ready_;
    }

    inline bool IsReady() const {
        return ready_;
    }

    inline bool IsWqAttached() const {
        if (!ready_) return false;
        for (uint32_t s = 0; s < SHARD_COUNT; ++s) {
            if (!workers_[s].wq_attached) return false;
        }
        return true;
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
            std::lock_guard<std::mutex> lk(done_mtx_);
            live_jobs_.insert(job);
        }
        {
            std::lock_guard<std::mutex> lk(work_mtx_);
            for (uint32_t s = 0; s < SHARD_COUNT; ++s) {
                shard_queues_[s].push_back(job);
            }
        }
        for (uint32_t s = 0; s < SHARD_COUNT; ++s) {
            cv_shards_[s].notify_one();
        }
    }

    inline void SubmitSingleShard(ShardedBatchJob* job, uint32_t shard_id) {
        job->pending_shards.store(1, std::memory_order_release);
        active_batches_.fetch_add(1, std::memory_order_acq_rel);
        if (async_handle_ != nullptr) {
            uv_ref(reinterpret_cast<uv_handle_t*>(async_handle_));
        }
        {
            std::lock_guard<std::mutex> lk(done_mtx_);
            live_jobs_.insert(job);
        }
        uint32_t target = shard_id % SHARD_COUNT;
        {
            std::lock_guard<std::mutex> lk(work_mtx_);
            shard_queues_[target].push_back(job);
        }
        cv_shards_[target].notify_one();
    }

    inline std::vector<ShardedBatchJob*> DrainCompleted() {
        std::vector<ShardedBatchJob*> out;
        {
            std::lock_guard<std::mutex> lk(done_mtx_);
            out.swap(completed_jobs_);
            for (ShardedBatchJob* job : out) {
                live_jobs_.erase(job);
            }
        }
        if (!out.empty()) {
            uint64_t drained = static_cast<uint64_t>(out.size());
            uint64_t prev = active_batches_.fetch_sub(drained, std::memory_order_acq_rel);
            if (prev <= drained && async_handle_ != nullptr) {
                uv_unref(reinterpret_cast<uv_handle_t*>(async_handle_));
            }
        } else {
            uint64_t remaining = active_batches_.load(std::memory_order_acquire);
            if (remaining == 0 && async_handle_ != nullptr) {
                uv_unref(reinterpret_cast<uv_handle_t*>(async_handle_));
            }
        }
        return out;
    }

    inline bool ReinitRings(bool restrictions_enabled, bool require_restrictions, int attach_wq_fd = -1) {
        if (!ready_) return false;
        std::unique_lock<std::mutex> lk(work_mtx_);
        if (stop_) return false;
        reinit_restrictions_ = restrictions_enabled;
        require_restrictions_ = require_restrictions;
        attach_wq_fd_ = attach_wq_fd;
        reinit_done_ = 0;
        reinit_gen_++;
        for (uint32_t s = 0; s < SHARD_COUNT; ++s) {
            cv_shards_[s].notify_one();
        }
        cv_init_.wait(lk, [this]() { return reinit_done_ == SHARD_COUNT || stop_; });
        bool all_ok = !stop_;
        if (all_ok) {
            for (uint32_t s = 0; s < SHARD_COUNT; ++s) {
                if (!workers_[s].ring_ok || !workers_[s].direct_ok) {
                    all_ok = false;
                    break;
                }
            }
        }
        ready_ = all_ok;
        return ready_;
    }

    inline void StopThreads() {
        {
            std::lock_guard<std::mutex> lk(work_mtx_);
            if (stop_) return;
            stop_ = true;
            stop_flag_.store(true, std::memory_order_release);
            for (uint32_t s = 0; s < SHARD_COUNT; ++s) {
                shard_queues_[s].clear();
            }
        }
        for (uint32_t s = 0; s < SHARD_COUNT; ++s) {
            cv_shards_[s].notify_one();
        }
        cv_init_.notify_all();
        for (uint32_t s = 0; s < SHARD_COUNT; ++s) {
            if (workers_[s].thread.joinable()) {
                workers_[s].thread.join();
            }
        }
        {
            std::lock_guard<std::mutex> lk(done_mtx_);
            for (ShardedBatchJob* job : live_jobs_) {
                delete job;
            }
            live_jobs_.clear();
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
    std::unordered_set<ShardedBatchJob*> live_jobs_;
    std::mutex work_mtx_;
    std::mutex done_mtx_;
    std::condition_variable cv_shards_[SHARD_COUNT];
    std::condition_variable cv_init_;
    uv_async_t* async_handle_ = nullptr;
    std::atomic<uint64_t> active_batches_{0};
    std::atomic<bool> stop_flag_{true};
    bool ready_ = false;
    bool stop_ = true;
    bool reinit_restrictions_ = true;
    bool require_restrictions_ = false;
    int attach_wq_fd_ = -1;
    uint32_t init_done_ = 0;
    uint32_t reinit_done_ = 0;
    uint64_t reinit_gen_ = 0;


    inline void WorkerLoop(uint32_t shard_id) {
        ShardWorker& w = workers_[shard_id];
        uint64_t local_reinit_gen = 0;
        {
            std::unique_lock<std::mutex> lk(work_mtx_);
            bool restr = reinit_restrictions_;
            bool req_restr = require_restrictions_;
            int wq_fd = attach_wq_fd_;
            local_reinit_gen = reinit_gen_;
            lk.unlock();

            w.InitRing(restr, req_restr, wq_fd);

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
            bool next_req_restr = false;
            int next_wq_fd = -1;
            {
                std::unique_lock<std::mutex> lk(work_mtx_);
                cv_shards_[shard_id].wait(lk, [this, shard_id, local_reinit_gen]() {
                    return stop_ || local_reinit_gen != reinit_gen_ || !shard_queues_[shard_id].empty();
                });
                if (stop_) {
                    break;
                }
                if (local_reinit_gen != reinit_gen_) {
                    local_reinit_gen = reinit_gen_;
                    next_restr = reinit_restrictions_;
                    next_req_restr = require_restrictions_;
                    next_wq_fd = attach_wq_fd_;
                    do_reinit = true;
                } else {
                    job = shard_queues_[shard_id].front();
                    shard_queues_[shard_id].pop_front();
                }
            }

            if (do_reinit) {
                w.InitRing(next_restr, next_req_restr, next_wq_fd);
                std::lock_guard<std::mutex> lk(work_mtx_);
                reinit_done_++;
                if (reinit_done_ == SHARD_COUNT) {
                    cv_init_.notify_all();
                }
                continue;
            }

            if (job) {
                std::visit(Overloaded{
                    [&](BatchWritePayload&)   { RunShardWrite(shard_id, w, job, stop_flag_); },
                    [&](BatchStatxPayload&)   { RunShardStatx(shard_id, w, job, stop_flag_); },
                    [&](BatchReaddirPayload&) { RunShardReaddir(shard_id, w, job, stop_flag_); },
                    [&](BatchPosixPayload&)   { RunShardPosix(shard_id, w, job, stop_flag_); },
                    [&](BatchReadPayload&)    { RunShardRead(shard_id, w, job, stop_flag_); },
                }, job->payload);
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

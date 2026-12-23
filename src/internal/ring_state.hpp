#ifndef URING_FS_INTERNAL_RING_STATE_HPP
#define URING_FS_INTERNAL_RING_STATE_HPP

#include "ring_init_restrictions.hpp"
#include "ring_types.hpp"
#include "ring_tables.hpp"
#include "fixed_buffers.hpp"
#include "sharded_ring_pool.hpp"

struct RingContext {
    static constexpr int SHUTDOWN_DRAIN_TIMEOUT_MS = 250;
    struct io_uring ring = {};
    bool ring_supported = false;
    bool restrictions_enabled_config = true;
    bool ring_restrictions_supported = false;
    uint32_t restricted_opcodes_count = 0;
    bool cached_probe_restricted = false;
    int cached_probe_errno = -ENOSYS;
    bool ftruncate_supported = false;
    DirectSlotTable direct_slots;
    FixedBufferArena fixed_buffers;
    size_t default_optimistic_read_size = DEFAULT_OPTIMISTIC_READ_SIZE;
    OptimisticBufferPool optimistic_pool;

    napi_env napi_env_raw = nullptr;
    uv_loop_t* loop = nullptr;
    uv_poll_t* poll_handle = nullptr;
    uv_prepare_t* prepare_handle = nullptr;
    uv_check_t* check_handle = nullptr;
    napi_async_context async_context = nullptr;

    bool handles_initialized = false;
    bool poll_refd = false;
    bool flush_hooks_active = false;
    bool in_poll_callback = false;
    bool shutting_down = false;
    std::string unsupported_reason;

    uid_t ring_euid = 0;
    gid_t ring_egid = 0;

    uint64_t active_requests = 0;
    uint32_t in_flight_sqes = 0;
    uint32_t unsubmitted_sqes = 0;

    std::deque<IORequest*> pending_queue;
    std::deque<IORequest*> pending_pair2_queue;
    IORequest* live_requests_head = nullptr;
    uint64_t next_cancel_token = 0;
    uint64_t last_cancel_token = 0;
    FlatCancelMap cancel_map;
    RingStats stats;
    uint32_t pending_uv_closes = 0;
    napi_async_cleanup_hook_handle async_cleanup_handle = nullptr;
    std::unique_ptr<ShardedRingPool> shard_pool;

#ifdef URING_FS_ENABLE_FAULT_INJECTION
    FaultInjectionConfig fault_injection;
#endif

    RingContext() = default;
    ~RingContext() {
        Shutdown(nullptr);
    }
    RingContext(const RingContext&) = delete;
    RingContext& operator=(const RingContext&) = delete;
    RingContext(RingContext&&) = delete;
    RingContext& operator=(RingContext&&) = delete;

    static void OnUvHandleClosed(uv_handle_t* h) {
        RingContext* ctx = static_cast<RingContext*>(h->data);
        h->data = nullptr;
        switch (h->type) {
            case UV_PREPARE:
                delete reinterpret_cast<uv_prepare_t*>(h);
                break;
            case UV_CHECK:
                delete reinterpret_cast<uv_check_t*>(h);
                break;
            case UV_POLL:
                delete reinterpret_cast<uv_poll_t*>(h);
                break;
            case UV_ASYNC:
                delete reinterpret_cast<uv_async_t*>(h);
                break;
            default:
                break;
        }
        if (ctx != nullptr) {
            if (ctx->pending_uv_closes > 0) {
                ctx->pending_uv_closes--;
            }
            if (ctx->pending_uv_closes == 0 && ctx->async_cleanup_handle != nullptr) {
                napi_async_cleanup_hook_handle ch = ctx->async_cleanup_handle;
                ctx->async_cleanup_handle = nullptr;
                napi_remove_async_cleanup_hook(ch);
            }
        }
    }

    template <typename HandleT>
    inline void CloseUvHandle(HandleT*& handle) noexcept {
        if (handle == nullptr) return;
        HandleT* h = handle;
        handle = nullptr;
        h->data = this;
        pending_uv_closes++;
        uv_close(reinterpret_cast<uv_handle_t*>(h), OnUvHandleClosed);
    }

    inline void RecordBatchSubmission(size_t weight) noexcept {
        active_requests += weight;
        stats.total_requests += weight;
        if (active_requests > stats.peak_in_flight) {
            stats.peak_in_flight = active_requests;
        }
    }

    inline void TeardownShardPool() {
        if (shard_pool) {
            shard_pool->StopThreads();
            uv_async_t* ah = shard_pool->TakeAsyncHandle();
            CloseUvHandle(ah);
            shard_pool.reset();
        }
    }

    inline void Shutdown(napi_env env, napi_async_cleanup_hook_handle cleanup_handle = nullptr) {
        shutting_down = true;
        TeardownShardPool();
        if (handles_initialized) {
            if (flush_hooks_active) {
                if (prepare_handle) uv_prepare_stop(prepare_handle);
                if (check_handle) uv_check_stop(check_handle);
                flush_hooks_active = false;
            }
            CloseUvHandle(prepare_handle);
            CloseUvHandle(check_handle);
            if (poll_handle) uv_poll_stop(poll_handle);
            CloseUvHandle(poll_handle);
            handles_initialized = false;
        }
        bool ring_quiescent = true;
        if (ring_supported) {
            ring_quiescent = DrainRingForShutdown(&ring, in_flight_sqes, SHUTDOWN_DRAIN_TIMEOUT_MS, [](uint64_t user_data, int32_t res) {
                if (user_data == 0 || (user_data & 1ULL) != 0ULL) return;
                IORequest* req = reinterpret_cast<IORequest*>(static_cast<uintptr_t>(user_data));
                if (req->is_linked_chain) return;
                if (req->stage == STAGE_CLOSE && res != -ECANCELED) {
                    req->fd = -1;
                } else if ((req->stage == STAGE_OPEN || req->stage == STAGE_OPEN_DIRFD || req->stage == STAGE_OPEN_DEST) && res >= 0) {
                    ::close(res);
                }
            });
            fixed_buffers.Shutdown(&ring, env, ring_quiescent);
            io_uring_queue_exit(&ring);
            ring_supported = false;
        } else {
            fixed_buffers.Shutdown(nullptr, env, true);
        }
        pending_pair2_queue.clear();
        pending_queue.clear();
        if (ring_quiescent) {
            while (live_requests_head != nullptr) {
                delete live_requests_head;
            }
        } else {
            // The kernel may still write into request buffers: leak them deliberately instead of a UAF.
            live_requests_head = nullptr;
        }
        cancel_map.clear();
        last_cancel_token = 0;
        if (async_context != nullptr && env != nullptr) {
            napi_async_destroy(env, async_context);
            async_context = nullptr;
        }
        active_requests = 0;
        in_flight_sqes = 0;
        unsubmitted_sqes = 0;
#ifdef URING_FS_ENABLE_FAULT_INJECTION
        fault_injection = FaultInjectionConfig{};
#endif
        optimistic_pool.Clear();
        direct_slots.Reset();
        ring_restrictions_supported = false;
        restricted_opcodes_count = 0;
        cached_probe_restricted = false;
        cached_probe_errno = -ENOSYS;
        ftruncate_supported = false;
        unsupported_reason.clear();
        if (cleanup_handle != nullptr) {
            if (pending_uv_closes == 0) {
                napi_remove_async_cleanup_hook(cleanup_handle);
            } else {
                async_cleanup_handle = cleanup_handle;
            }
        }
    }
};

static_assert(
    !std::is_copy_constructible<RingContext>::value &&
    !std::is_copy_assignable<RingContext>::value &&
    !std::is_move_constructible<RingContext>::value &&
    !std::is_move_assignable<RingContext>::value,
    "RingContext must be non-copyable and non-movable"
);

static inline RingContext* GetContext(Napi::Env env) {
    return env.GetInstanceData<RingContext>();
}

static void OnPollReadable(uv_poll_t* handle, int status, int events);
static void OnPrepareFlush(uv_prepare_t* handle);
static void OnCheckFlush(uv_check_t* handle);
static void ScheduleStage(IORequest* req);
static void DrainPendingQueue(RingContext* ctx, std::vector<IORequest*>* deferred_rejects = nullptr);

static inline int InitRingWithRestrictionsAndBestFlags(RingContext* ctx, unsigned depth) {
    ctx->ring_restrictions_supported = false;
    ctx->restricted_opcodes_count = 0;
    ctx->cached_probe_restricted = false;
    ctx->cached_probe_errno = -ENOSYS;
    ctx->ftruncate_supported = false;
    ctx->direct_slots.Reset();

    int ret = InitRingRestrictedOrPlain(
        depth,
        &ctx->ring,
        ctx->restrictions_enabled_config,
        false,
        -1,
        &ctx->ring_restrictions_supported,
        &ctx->restricted_opcodes_count
    );
    if (ret == 0) {
        ctx->direct_slots.Init(&ctx->ring);
        ProbeDisallowedOpcodeIdle(&ctx->ring, &ctx->cached_probe_restricted, &ctx->cached_probe_errno);
        if (!ctx->ring_restrictions_supported || ctx->restricted_opcodes_count >= ALLOWED_URING_FS_OPCODES_COUNT_69) {
            struct io_uring_probe* probe = io_uring_get_probe_ring(&ctx->ring);
            if (probe != nullptr) {
                ctx->ftruncate_supported = (io_uring_opcode_supported(probe, IORING_OP_FTRUNCATE) != 0);
                io_uring_free_probe(probe);
            }
        }
    }
    return ret;
}

#include "io_request_lifecycle.hpp"
#include "ring_lifecycle.hpp"

#endif // URING_FS_INTERNAL_RING_STATE_HPP

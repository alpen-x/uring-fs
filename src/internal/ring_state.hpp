#ifndef URING_FS_INTERNAL_RING_STATE_HPP
#define URING_FS_INTERNAL_RING_STATE_HPP

#include "ring_types.hpp"
#include "ring_tables.hpp"
#include "sharded_ring_pool.hpp"
#include <unordered_map>

struct RingContext {
    static constexpr int SHUTDOWN_DRAIN_TIMEOUT_MS = 250;
    struct io_uring ring = {};
    bool ring_supported = false;
    bool restrictions_enabled_config = true;
    bool ring_restrictions_supported = false;
    uint32_t restricted_opcodes_count = 0;
    bool cached_probe_restricted = false;
    int cached_probe_errno = -ENOSYS;
    DirectSlotTable direct_slots;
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
    std::unordered_map<uint64_t, IORequest*> cancel_map;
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
            io_uring_queue_exit(&ring);
            ring_supported = false;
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
static void DrainPendingQueue(RingContext* ctx);

static inline int InitRingWithRestrictionsAndBestFlags(RingContext* ctx, unsigned depth) {
    ctx->ring_restrictions_supported = false;
    ctx->restricted_opcodes_count = 0;
    ctx->cached_probe_restricted = false;
    ctx->cached_probe_errno = -ENOSYS;
    ctx->direct_slots.Reset();

    if (ctx->restrictions_enabled_config) {
        int ret = InitRingWithBestFlags(depth, &ctx->ring, IORING_SETUP_R_DISABLED);
        if (ret == 0) {
            uint32_t registered_count = 0;
            int rret = ApplyRingRestrictions(&ctx->ring, &registered_count);
            if (rret == 0) {
                ctx->ring_restrictions_supported = true;
                ctx->restricted_opcodes_count = registered_count;
                ctx->direct_slots.Init(&ctx->ring);
                ProbeDisallowedOpcodeIdle(&ctx->ring, &ctx->cached_probe_restricted, &ctx->cached_probe_errno);
                return 0;
            }
            io_uring_queue_exit(&ctx->ring);
            ctx->direct_slots.Reset();
        }
    }

    int ret = InitRingWithBestFlags(depth, &ctx->ring, 0);
    if (ret == 0) {
        ctx->direct_slots.Init(&ctx->ring);
        ProbeDisallowedOpcodeIdle(&ctx->ring, &ctx->cached_probe_restricted, &ctx->cached_probe_errno);
    }
    return ret;
}

static inline bool AllocateReadBuffer(IORequest* req) {
    if (req->buffer != nullptr) {
        return true;
    }
    RingContext* ctx = req->ctx;
    if (!ctx) {
        return false;
    }
    if (req->size <= ctx->default_optimistic_read_size && ctx->default_optimistic_read_size > 0) {
        req->buffer = ctx->optimistic_pool.Acquire(ctx->default_optimistic_read_size, ctx->default_optimistic_read_size);
        req->buffer_capacity = req->buffer ? ctx->default_optimistic_read_size : 0;
    } else {
        size_t alloc_size = req->size > 0 ? req->size : 1;
        req->buffer = static_cast<char*>(std::malloc(alloc_size));
        req->buffer_capacity = req->buffer ? alloc_size : 0;
    }
    return req->buffer != nullptr;
}

inline IORequest::IORequest(RingContext* c, Napi::Env e, OperationType o, RequestStage initial_stage, std::string p)
    : ctx(c),
      env(e),
      deferred(Napi::Promise::Deferred::New(e)),
      op(o),
      stage(initial_stage),
      path(std::move(p)),
      fd(-1),
      dest_fd(-1),
      open_flags(0),
      copy_flags(0),
      access_mode(0),
      fsync_flags(0),
      flush_after_write(false),
      mode(0666),
      direct_slot(-1),
      is_linked_chain(false),
      pending_linked_cqes(0),
      linked_stage_index(0),
      open_succeeded(false),
      needs_retry(false),
      skip_linked(false),
      owns_descriptor(true),
      buffer_is_external(false),
      optimistic_read(false),
      optimistic_read_size(0),
      buffer(nullptr),
      buffer_capacity(0),
      write_ptr(nullptr),
      size(0),
      offset(0),
      file_offset(0),
      write_offset(0),
      splice_in_pipe(0),
      falloc_mode(0),
      fadvise_advice(0),
      current_slice_idx(0),
      saved_errno(0),
      failed_syscall(nullptr) {
    pipefd[0] = -1;
    pipefd[1] = -1;
    stx.stx_mask = 0;
    stx.stx_mode = 0;
    stx.stx_size = 0;
    prev_live = nullptr;
    if (ctx != nullptr) {
        cancel_token = ++ctx->next_cancel_token;
        ctx->cancel_map.emplace(cancel_token, this);
        next_live = ctx->live_requests_head;
        if (ctx->live_requests_head != nullptr) {
            ctx->live_requests_head->prev_live = this;
        }
        ctx->live_requests_head = this;
    } else {
        next_live = nullptr;
    }
}

inline IORequest::~IORequest() {
    if (ctx != nullptr && cancel_token != 0) {
        ctx->cancel_map.erase(cancel_token);
        cancel_token = 0;
    }
    if (prev_live != nullptr) {
        prev_live->next_live = next_live;
    } else if (ctx != nullptr && ctx->live_requests_head == this) {
        ctx->live_requests_head = next_live;
    }
    if (next_live != nullptr) {
        next_live->prev_live = prev_live;
    }
    prev_live = nullptr;
    next_live = nullptr;

    if (buffer != nullptr && !buffer_is_external) {
        if (ctx != nullptr) {
            ctx->optimistic_pool.Release(buffer, buffer_capacity, ctx->default_optimistic_read_size);
        } else {
            std::free(buffer);
        }
        buffer = nullptr;
    }
    for (auto& s : batch_slices) {
        if (s.buffer != nullptr) {
            std::free(s.buffer);
            s.buffer = nullptr;
        }
    }
    if (owns_descriptor) {
        if (direct_slot >= 0 && direct_slot < DIRECT_FD_TABLE_SIZE &&
            ctx != nullptr && ctx->ring_supported && ctx->direct_slots.supported) {
            int empty_fd = -1;
            io_uring_register_files_update(&ctx->ring, static_cast<unsigned>(direct_slot), &empty_fd, 1);
            ctx->direct_slots.Free(direct_slot);
            direct_slot = -1;
        }
        if (fd >= 0) {
            close(fd);
            fd = -1;
        }
        if (dest_fd >= 0) {
            close(dest_fd);
            dest_fd = -1;
        }
    }
    if (owns_dir_fd && dir_fd >= 0) {
        close(dir_fd);
        dir_fd = AT_FDCWD;
        owns_dir_fd = false;
    }
    if (pipefd[0] >= 0) {
        close(pipefd[0]);
        pipefd[0] = -1;
    }
    if (pipefd[1] >= 0) {
        close(pipefd[1]);
        pipefd[1] = -1;
    }
    if (!write_buf_ref.IsEmpty()) {
        write_buf_ref.Reset();
    }
}


#include "ring_lifecycle.hpp"

#endif // URING_FS_INTERNAL_RING_STATE_HPP

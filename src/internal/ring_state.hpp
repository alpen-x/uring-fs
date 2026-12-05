#ifndef URING_FS_INTERNAL_RING_STATE_HPP
#define URING_FS_INTERNAL_RING_STATE_HPP

#include "ring_types.hpp"
#include "sharded_ring_pool.hpp"
#include <memory>

struct DirectSlotTable {
    bool supported = false;
    std::vector<int> free_list;
    bool allocated[DIRECT_FD_TABLE_SIZE] = { false };
    bool is_handle[DIRECT_FD_TABLE_SIZE] = { false };

    DirectSlotTable() = default;
    ~DirectSlotTable() = default;
    DirectSlotTable(const DirectSlotTable&) = delete;
    DirectSlotTable& operator=(const DirectSlotTable&) = delete;
    DirectSlotTable(DirectSlotTable&&) = delete;
    DirectSlotTable& operator=(DirectSlotTable&&) = delete;

    inline void Reset() {
        supported = false;
        free_list.clear();
        for (int i = 0; i < DIRECT_FD_TABLE_SIZE; ++i) {
            allocated[i] = false;
            is_handle[i] = false;
        }
    }

    inline void Init(struct io_uring* r) {
        Reset();
        if (r == nullptr) {
            return;
        }
        int ret = io_uring_register_files_sparse(r, DIRECT_FD_TABLE_SIZE);
        if (ret == 0) {
            supported = true;
            free_list.reserve(DIRECT_FD_TABLE_SIZE);
            for (int i = DIRECT_FD_TABLE_SIZE - 1; i >= 0; --i) {
                free_list.push_back(i);
            }
        }
    }

    inline int Allocate(bool for_handle = false) {
        if (!supported || free_list.empty()) {
            return -1;
        }
        int slot = free_list.back();
        free_list.pop_back();
        allocated[slot] = true;
        is_handle[slot] = for_handle;
        return slot;
    }

    inline void Free(int slot) {
        if (slot >= 0 && slot < DIRECT_FD_TABLE_SIZE && allocated[slot]) {
            allocated[slot] = false;
            is_handle[slot] = false;
            free_list.push_back(slot);
        }
    }

    inline bool IsValidHandleSlot(int slot) const {
        return supported && slot >= 0 && slot < DIRECT_FD_TABLE_SIZE && allocated[slot] && is_handle[slot];
    }

    inline size_t InUse() const {
        return supported ? (static_cast<size_t>(DIRECT_FD_TABLE_SIZE) - free_list.size()) : 0;
    }

    inline size_t FreeCount() const {
        return supported ? free_list.size() : 0;
    }

    inline bool AnyInUse() const {
        return supported && free_list.size() < static_cast<size_t>(DIRECT_FD_TABLE_SIZE);
    }
};

static_assert(
    !std::is_copy_constructible<DirectSlotTable>::value &&
    !std::is_copy_assignable<DirectSlotTable>::value &&
    !std::is_move_constructible<DirectSlotTable>::value &&
    !std::is_move_assignable<DirectSlotTable>::value,
    "DirectSlotTable must be non-copyable and non-movable"
);

struct OptimisticBufferPool {
    std::vector<char*> buffers;
    size_t pooled_size = 0;

    OptimisticBufferPool() = default;
    ~OptimisticBufferPool() {
        Clear();
    }
    OptimisticBufferPool(const OptimisticBufferPool&) = delete;
    OptimisticBufferPool& operator=(const OptimisticBufferPool&) = delete;
    OptimisticBufferPool(OptimisticBufferPool&&) = delete;
    OptimisticBufferPool& operator=(OptimisticBufferPool&&) = delete;

    inline void Clear() {
        for (char* buf : buffers) {
            std::free(buf);
        }
        buffers.clear();
    }

    inline char* Acquire(size_t size, size_t default_size) {
        if (size > 0 && size == default_size) {
            if (pooled_size != default_size) {
                Clear();
                pooled_size = default_size;
            }
            if (!buffers.empty()) {
                char* buf = buffers.back();
                buffers.pop_back();
                return buf;
            }
        }
        return static_cast<char*>(std::malloc(size));
    }

    inline void Release(char* buf, size_t capacity, size_t default_size) {
        if (!buf) return;
        if (capacity > 0 &&
            capacity == default_size &&
            pooled_size == default_size &&
            buffers.size() < MAX_POOLED_BUFFERS &&
            (buffers.size() + 1) * capacity <= MAX_POOLED_BYTES) {
            buffers.push_back(buf);
        } else {
            std::free(buf);
        }
    }
};

static_assert(
    !std::is_copy_constructible<OptimisticBufferPool>::value &&
    !std::is_copy_assignable<OptimisticBufferPool>::value &&
    !std::is_move_constructible<OptimisticBufferPool>::value &&
    !std::is_move_assignable<OptimisticBufferPool>::value,
    "OptimisticBufferPool must be non-copyable and non-movable"
);

#ifdef URING_FS_ENABLE_FAULT_INJECTION
struct FaultInjectionConfig {
    bool active = false;
    int next_cqe1_errno = 0;
    int next_write_short_bytes = 0;
    bool next_write_zero = false;
    int next_pair2_short_bytes = 0;
    int next_read_at_short_bytes = 0;

    inline void UpdateActive() {
        active = (next_cqe1_errno != 0) ||
                 (next_write_short_bytes > 0) ||
                 next_write_zero ||
                 (next_pair2_short_bytes > 0) ||
                 (next_read_at_short_bytes > 0);
    }
};
#endif

struct RingContext {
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

    inline void Shutdown(napi_env env, napi_async_cleanup_hook_handle cleanup_handle = nullptr) {
        shutting_down = true;
        if (shard_pool) {
            shard_pool->StopThreads();
            uv_async_t* ah = shard_pool->TakeAsyncHandle();
            if (ah != nullptr) {
                ah->data = this;
                pending_uv_closes++;
                uv_close(reinterpret_cast<uv_handle_t*>(ah), OnUvHandleClosed);
            }
            shard_pool.reset();
        }
        if (handles_initialized) {
            if (flush_hooks_active) {
                if (prepare_handle) uv_prepare_stop(prepare_handle);
                if (check_handle) uv_check_stop(check_handle);
                flush_hooks_active = false;
            }
            if (prepare_handle) {
                uv_prepare_t* h = prepare_handle;
                prepare_handle = nullptr;
                h->data = this;
                pending_uv_closes++;
                uv_close(reinterpret_cast<uv_handle_t*>(h), OnUvHandleClosed);
            }
            if (check_handle) {
                uv_check_t* h = check_handle;
                check_handle = nullptr;
                h->data = this;
                pending_uv_closes++;
                uv_close(reinterpret_cast<uv_handle_t*>(h), OnUvHandleClosed);
            }
            if (poll_handle) {
                uv_poll_t* h = poll_handle;
                poll_handle = nullptr;
                h->data = this;
                uv_poll_stop(h);
                pending_uv_closes++;
                uv_close(reinterpret_cast<uv_handle_t*>(h), OnUvHandleClosed);
            }
            handles_initialized = false;
        }
        if (ring_supported) {
            io_uring_queue_exit(&ring);
            ring_supported = false;
        }
        pending_pair2_queue.clear();
        pending_queue.clear();
        while (live_requests_head != nullptr) {
            delete live_requests_head;
        }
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
        if (direct_slot >= 0 && ctx != nullptr && ctx->ring_supported && ctx->direct_slots.supported) {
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

static void DisarmPrepareHookIfNeeded(RingContext* ctx) {
    if (ctx->flush_hooks_active && ctx->handles_initialized && ctx->prepare_handle && ctx->check_handle) {
        uv_prepare_stop(ctx->prepare_handle);
        uv_check_stop(ctx->check_handle);
        ctx->flush_hooks_active = false;
    }
}

static void ArmPrepareHookIfNeeded(RingContext* ctx) {
    if (!ctx->in_poll_callback && !ctx->flush_hooks_active && ctx->handles_initialized && ctx->prepare_handle && ctx->check_handle) {
        uv_prepare_start(ctx->prepare_handle, OnPrepareFlush);
        uv_check_start(ctx->check_handle, OnCheckFlush);
        ctx->flush_hooks_active = true;
    }
}

static void FlushSubmissions(RingContext* ctx) {
    if (ctx->unsubmitted_sqes == 0 || !ctx->ring_supported) {
        return;
    }
    int ret = -EINTR;
    for (int attempt = 0; attempt < 8; ++attempt) {
        ret = io_uring_submit(&ctx->ring);
        if (ret != -EINTR) {
            break;
        }
    }
    if (ret >= 0) {
        ctx->stats.total_submit_syscalls++;
        if (static_cast<uint32_t>(ret) <= ctx->unsubmitted_sqes) {
            ctx->unsubmitted_sqes -= static_cast<uint32_t>(ret);
        } else {
            ctx->unsubmitted_sqes = 0;
        }
    } else if (ret != -EBUSY) {
        ctx->unsubmitted_sqes = 0;
        DisarmPrepareHookIfNeeded(ctx);
    }
}

static void EnqueueAsyncClose(RingContext* ctx, int fd) {
    if (fd < 0) return;
    if (!ctx || !ctx->ring_supported || ctx->in_flight_sqes >= ctx->stats.queue_depth) {
        close(fd);
        return;
    }
    struct io_uring_sqe* sqe = io_uring_get_sqe(&ctx->ring);
    if (!sqe && ctx->unsubmitted_sqes > 0) {
        FlushSubmissions(ctx);
        sqe = io_uring_get_sqe(&ctx->ring);
    }
    if (sqe) {
        io_uring_prep_close(sqe, fd);
        io_uring_sqe_set_data(sqe, nullptr);
        ctx->unsubmitted_sqes++;
        ctx->in_flight_sqes++;
        ctx->stats.total_sqes_prepared++;
    } else {
        close(fd);
    }
}

// Fire-and-forget close for a direct descriptor slot.
// Encodes `(slot << 1) | 1ULL` in CQE user_data so the slot is returned to the free list
// only after the kernel confirms the direct descriptor is closed.
static void EnqueueAsyncCloseDirect(RingContext* ctx, int slot) {
    if (slot < 0) return;
    if (!ctx || !ctx->ring_supported || ctx->in_flight_sqes >= ctx->stats.queue_depth) {
        if (ctx && ctx->ring_supported) {
            int empty_fd = -1;
            io_uring_register_files_update(&ctx->ring, static_cast<unsigned>(slot), &empty_fd, 1);
            ctx->direct_slots.Free(slot);
        }
        return;
    }
    struct io_uring_sqe* sqe = io_uring_get_sqe(&ctx->ring);
    if (!sqe && ctx->unsubmitted_sqes > 0) {
        FlushSubmissions(ctx);
        sqe = io_uring_get_sqe(&ctx->ring);
    }
    if (sqe) {
        io_uring_prep_close_direct(sqe, static_cast<unsigned>(slot));
        uint64_t tagged_slot = (static_cast<uint64_t>(static_cast<uint32_t>(slot)) << 1) | 1ULL;
        io_uring_sqe_set_data64(sqe, tagged_slot);
        ctx->unsubmitted_sqes++;
        ctx->in_flight_sqes++;
        ctx->stats.total_sqes_prepared++;
    } else {
        int empty_fd = -1;
        io_uring_register_files_update(&ctx->ring, static_cast<unsigned>(slot), &empty_fd, 1);
        ctx->direct_slots.Free(slot);
    }
}

static void CloseCopyPipes(IORequest* req) {
    if (req->pipefd[0] >= 0) {
        close(req->pipefd[0]);
        req->pipefd[0] = -1;
    }
    if (req->pipefd[1] >= 0) {
        close(req->pipefd[1]);
        req->pipefd[1] = -1;
    }
}

static void ClosePollHandle(RingContext* ctx) {
    if (ctx->poll_handle != nullptr) {
        uv_poll_t* old_poll = ctx->poll_handle;
        ctx->poll_handle = nullptr;
        old_poll->data = ctx;
        uv_poll_stop(old_poll);
        ctx->pending_uv_closes++;
        uv_close(reinterpret_cast<uv_handle_t*>(old_poll), RingContext::OnUvHandleClosed);
    }
}

static void InitPollHandle(RingContext* ctx) {
    ctx->poll_handle = new uv_poll_t();
    ctx->poll_handle->data = ctx;
    uv_poll_init(ctx->loop, ctx->poll_handle, ctx->ring.ring_fd);
    uv_poll_start(ctx->poll_handle, UV_READABLE, OnPollReadable);
    if (!ctx->poll_refd) {
        uv_unref(reinterpret_cast<uv_handle_t*>(ctx->poll_handle));
    }
}

static void RefEventLoopIfNeeded(RingContext* ctx) {
    if (!ctx->poll_refd && ctx->handles_initialized && ctx->poll_handle != nullptr) {
        uv_ref(reinterpret_cast<uv_handle_t*>(ctx->poll_handle));
        ctx->poll_refd = true;
    }
    if (ctx->active_requests > ctx->stats.peak_in_flight) {
        ctx->stats.peak_in_flight = ctx->active_requests;
    }
}

static void UnrefEventLoopIfIdle(RingContext* ctx) {
    if (ctx->active_requests == 0 && ctx->in_flight_sqes == 0 &&
        (!ctx->shard_pool || !ctx->shard_pool->HasActiveWork()) &&
        ctx->poll_refd && ctx->handles_initialized && ctx->poll_handle != nullptr) {
        uv_unref(reinterpret_cast<uv_handle_t*>(ctx->poll_handle));
        ctx->poll_refd = false;
    }
}

// Safely tears down and re-initializes the io_uring instance if no operations or live direct-FD
// handles are active. Used both for credential resets (CVE-2024-22017) and runtime configure({ restrictions }).
static bool ReinitIdleRing(RingContext* ctx, bool is_credential_reset = false) {
    if (!ctx || !ctx->ring_supported) return false;

    if (ctx->unsubmitted_sqes > 0) {
        FlushSubmissions(ctx);
    }

    if (ctx->active_requests > 0 || ctx->in_flight_sqes > 0 || ctx->direct_slots.AnyInUse() ||
        (ctx->shard_pool && ctx->shard_pool->HasActiveWork())) {
        return false;
    }

    ClosePollHandle(ctx);
    io_uring_queue_exit(&ctx->ring);

    int ret = InitRingWithRestrictionsAndBestFlags(ctx, ctx->stats.queue_depth);
    if (ret < 0) {
        ctx->ring_supported = false;
        ctx->ring_restrictions_supported = false;
        ctx->restricted_opcodes_count = 0;
        ctx->direct_slots.Reset();
        if (ctx->shard_pool) {
            ctx->shard_pool->StopThreads();
            uv_async_t* ah = ctx->shard_pool->TakeAsyncHandle();
            if (ah != nullptr) {
                ah->data = ctx;
                ctx->pending_uv_closes++;
                uv_close(reinterpret_cast<uv_handle_t*>(ah), RingContext::OnUvHandleClosed);
            }
            ctx->shard_pool.reset();
        }
        if (is_credential_reset) {
            ctx->unsupported_reason = std::string("Failed to reinitialize io_uring after UID/GID change: ") + uv_strerror(ret);
        }
        return false;
    }

    ctx->ring_euid = geteuid();
    ctx->ring_egid = getegid();
    if (is_credential_reset) {
        ctx->stats.credential_resets++;
    }

    InitPollHandle(ctx);
    if (ctx->shard_pool) {
        if (!ctx->shard_pool->ReinitRings(ctx->restrictions_enabled_config, ctx->ring_restrictions_supported)) {
            ctx->shard_pool->StopThreads();
            uv_async_t* ah = ctx->shard_pool->TakeAsyncHandle();
            if (ah != nullptr) {
                ah->data = ctx;
                ctx->pending_uv_closes++;
                uv_close(reinterpret_cast<uv_handle_t*>(ah), RingContext::OnUvHandleClosed);
            }
            ctx->shard_pool.reset();
        }
    }
    return true;
}

// Mitigates CVE-2024-22017: If the process changed UID/GID (e.g. via setuid/setgid) and no operations
// or live direct-FD handles are active, tears down and re-initializes the io_uring instance.
static bool EnsureCredentialsSafe(RingContext* ctx) {
    if (!ctx || !ctx->ring_supported) return false;

    uid_t cur_uid = geteuid();
    gid_t cur_gid = getegid();
    if (cur_uid == ctx->ring_euid && cur_gid == ctx->ring_egid) {
        return true;
    }

    return ReinitIdleRing(ctx, true);
}

#endif // URING_FS_INTERNAL_RING_STATE_HPP

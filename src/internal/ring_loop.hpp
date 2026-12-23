#ifndef URING_FS_INTERNAL_RING_LOOP_HPP
#define URING_FS_INTERNAL_RING_LOOP_HPP

#include "napi_parse.hpp"
#include "completions_stages.hpp"
#include "shard_complete.hpp"

static inline void RejectWithPendingExceptionOrErrno(IORequest* req, const char* syscall) {
    if (req->env.IsExceptionPending()) {
        Napi::Error err = req->env.GetAndClearPendingException();
        if (!err.IsEmpty()) {
            req->deferred.Reject(err.Value());
            return;
        }
    }
    req->deferred.Reject(CreateErrnoError(req->env, ENOMEM, syscall, req->path, req->dest_path));
}

static inline void ResolveBufferOrReject(IORequest* req, Napi::Buffer<char> out) {
    if (req->env.IsExceptionPending()) {
        RejectWithPendingExceptionOrErrno(req, "read");
    } else {
        req->deferred.Resolve(out);
    }
}

static inline void MaterializeReadBufferResult(RingContext* ctx, IORequest* req) {
    if (req->fixed_slot >= 0) {
        Napi::Buffer<char> out = (req->size == 0 || !req->buffer)
            ? Napi::Buffer<char>::New(req->env, 0)
            : Napi::Buffer<char>::Copy(req->env, req->buffer, req->size);
        ResolveBufferOrReject(req, out);
        ctx->fixed_buffers.ReleaseAndDrainIdle(
            req->fixed_lease_id, &ctx->ring, ctx->ring_supported, req->env
        );
        req->fixed_slot = -1;
        req->fixed_lease_id = 0;
        return;
    }
    if (req->size == 0 || !req->buffer) {
        ResolveBufferOrReject(req, Napi::Buffer<char>::New(req->env, 0));
        return;
    }
    if (req->buffer_capacity > 0 &&
        req->buffer_capacity == ctx->default_optimistic_read_size &&
        req->size <= ctx->default_optimistic_read_size &&
        req->size <= OPTIMISTIC_COPY_THRESHOLD) {
        ResolveBufferOrReject(req, Napi::Buffer<char>::Copy(req->env, req->buffer, req->size));
        return;
    }
    char* raw_buf = req->buffer;
    size_t len = req->size;
    if (req->buffer_capacity > len) {
        char* shrunk = static_cast<char*>(std::realloc(raw_buf, len));
        if (shrunk) {
            raw_buf = shrunk;
            req->buffer = shrunk;
            req->buffer_capacity = len;
        }
    }
    Napi::Buffer<char> out = Napi::Buffer<char>::New(
        req->env, raw_buf, len, [](Napi::Env, char* data) { std::free(data); }
    );
    if (req->env.IsExceptionPending()) {
        RejectWithPendingExceptionOrErrno(req, "read");
        return;
    }
    req->buffer = nullptr;
    req->buffer_capacity = 0;
    req->deferred.Resolve(out);
}

static inline void ResolveSuccessfulRequest(RingContext* ctx, IORequest* req) {
    switch (req->op) {
        case OP_READ_FILE:
        case OP_READ_AT:
        case OP_FH_READ_AT:
            MaterializeReadBufferResult(ctx, req);
            return;
        case OP_READ_VIEW:
        case OP_FH_READ_VIEW_AT: {
            Napi::Object leaseObj = Napi::Object::New(req->env);
            leaseObj.Set("slot", Napi::Number::New(req->env, req->fixed_slot));
            leaseObj.Set("leaseId", Napi::Number::New(req->env, static_cast<double>(req->fixed_lease_id)));
            leaseObj.Set("bytesRead", Napi::Number::New(req->env, static_cast<double>(req->size)));
            if (req->env.IsExceptionPending()) {
                RejectWithPendingExceptionOrErrno(req, "read");
                return;
            }
            req->fixed_slot = -1;
            req->fixed_lease_id = 0;
            req->deferred.Resolve(leaseObj);
            return;
        }
        case OP_READ_BATCH_AT: {
            Napi::Array arr = Napi::Array::New(req->env, req->batch_slices.size());
            for (size_t i = 0; i < req->batch_slices.size(); ++i) {
                const auto& s = req->batch_slices[i];
                Napi::Buffer<char> slice_buf = (s.bytes_read == 0 || !s.buffer)
                    ? Napi::Buffer<char>::New(req->env, 0)
                    : Napi::Buffer<char>::Copy(req->env, s.buffer, s.bytes_read);
                if (req->env.IsExceptionPending()) {
                    RejectWithPendingExceptionOrErrno(req, "read");
                    return;
                }
                arr.Set(static_cast<uint32_t>(i), slice_buf);
            }
            req->deferred.Resolve(arr);
            return;
        }
        case OP_FH_OPEN: {
            Napi::Object handleObj = Napi::Object::New(req->env);
            handleObj.Set("fd", Napi::Number::New(req->env, req->fd));
            handleObj.Set("directSlot", Napi::Number::New(req->env, req->direct_slot));
            if (req->env.IsExceptionPending()) {
                if (req->direct_slot >= 0) {
                    EnqueueAsyncCloseDirect(ctx, req->direct_slot);
                    req->direct_slot = -1;
                }
                if (req->fd >= 0) {
                    EnqueueAsyncClose(ctx, req->fd);
                    req->fd = -1;
                }
                RejectWithPendingExceptionOrErrno(req, "open");
                return;
            }
            req->deferred.Resolve(handleObj);
            return;
        }
        case OP_FH_READ: {
            if (!CopyStagedReadToView(req)) {
                req->deferred.Reject(CreateErrnoError(req->env, EINVAL, "read", req->path));
                return;
            }
            req->deferred.Resolve(Napi::Number::New(req->env, static_cast<double>(req->size)));
            return;
        }
        case OP_READV:
        case OP_FH_READV: {
            if (!CopyStagedReadvToViews(req)) {
                req->deferred.Reject(CreateErrnoError(req->env, EINVAL, "readv", req->path));
                return;
            }
            req->deferred.Resolve(Napi::Number::New(req->env, static_cast<double>(req->size)));
            return;
        }
        case OP_WRITE_FILE:
        case OP_WRITEV:
        case OP_FH_WRITE:
        case OP_FH_WRITEV:
            req->deferred.Resolve(Napi::Number::New(req->env, static_cast<double>(req->size)));
            return;
        case OP_STAT:
        case OP_LSTAT:
        case OP_FH_STAT:
            req->deferred.Resolve(BuildStatObject(req->env, req->stx));
            return;
        default:
            req->deferred.Resolve(req->env.Undefined());
            return;
    }
}

static inline void ResolveFinishedRequests(RingContext* ctx, std::vector<IORequest*>& finished_requests) {
    if (finished_requests.empty()) return;

    Napi::Env cb_env(ctx->napi_env_raw);
    Napi::HandleScope handle_scope(cb_env);
    Napi::CallbackScope callback_scope(cb_env, ctx->async_context);

    for (IORequest* req : finished_requests) {
        if (!req->delegated_to_shard) {
            if (req->saved_errno != 0) {
                req->deferred.Reject(
                    CreateErrnoError(req->env, req->saved_errno, req->failed_syscall, req->path, req->dest_path)
                );
            } else {
                ResolveSuccessfulRequest(ctx, req);
            }
            if (req->owns_dir_fd && req->dir_fd >= 0) {
                EnqueueAsyncClose(ctx, req->dir_fd);
                req->dir_fd = AT_FDCWD;
                req->owns_dir_fd = false;
            }
        }
        delete req;
        if (ctx->active_requests > 0) {
            ctx->active_requests--;
        }
    }
}

static void ProcessCompletions(RingContext* ctx) {
    if (!ctx || ctx->in_poll_callback || !ctx->ring_supported || ctx->shutting_down) {
        return;
    }
    ctx->in_poll_callback = true;

    std::vector<IORequest*> finished_requests;
    finished_requests.reserve(128);
    std::vector<ReapedCqe> reaped;
    reaped.reserve(128);
    int passes = 0;

    if (RingHasCqOverflow(&ctx->ring)) {
        ctx->stats.cq_overflows++;
        (void)io_uring_get_events(&ctx->ring);
    }
    if (RingNeedsTaskRun(&ctx->ring)) {
        (void)io_uring_get_events(&ctx->ring);
    }

    while (io_uring_cq_ready(&ctx->ring) > 0 && passes < 64) {
        passes++;
        reaped.clear();
        struct io_uring_cqe* cqe;
        unsigned head;

        io_uring_for_each_cqe(&ctx->ring, head, cqe) {
            reaped.push_back({ io_uring_cqe_get_data64(cqe), cqe->res });
        }

        if (!reaped.empty()) {
            unsigned reaped_count = static_cast<unsigned>(reaped.size());
            io_uring_cq_advance(&ctx->ring, reaped_count);
            ctx->stats.total_cqes_reaped += reaped_count;
            ctx->in_flight_sqes = (ctx->in_flight_sqes >= reaped_count) ? (ctx->in_flight_sqes - reaped_count) : 0;

            for (const ReapedCqe& item : reaped) {
                uint64_t raw_data = item.data;
                if (raw_data == 0 || raw_data == LIBURING_UDATA_TIMEOUT) continue;
                if (raw_data & 1ULL) {
                    ctx->direct_slots.Free(static_cast<int>(raw_data >> 1));
                    continue;
                }

                IORequest* req = reinterpret_cast<IORequest*>(static_cast<uintptr_t>(raw_data));
                int res = item.res;
#ifdef URING_FS_ENABLE_FAULT_INJECTION
                if (URING_UNLIKELY(ctx->fault_injection.active)) {
                    if (ctx->fault_injection.next_cqe1_errno != 0 &&
                        req->is_linked_chain &&
                        req->linked_stage_index == 1) {
                        res = -ctx->fault_injection.next_cqe1_errno;
                        ctx->fault_injection.next_cqe1_errno = 0;
                        ctx->fault_injection.UpdateActive();
                    } else if (ctx->fault_injection.next_write_zero &&
                               ((req->is_linked_chain && req->linked_stage_index == 1 &&
                                 ((req->op == OP_WRITE_FILE && req->size > 0) || req->op == OP_WRITEV)) ||
                                (!req->is_linked_chain && (req->stage == STAGE_WRITE || req->stage == STAGE_WRITEV)))) {
                        res = 0;
                        ctx->fault_injection.next_write_zero = false;
                        ctx->fault_injection.UpdateActive();
                    } else if (ctx->fault_injection.next_write_short_bytes > 0 &&
                               ((req->is_linked_chain && req->op == OP_WRITE_FILE && req->size > 0 && req->linked_stage_index == 1) ||
                                (!req->is_linked_chain && req->op == OP_WRITE_FILE && req->stage == STAGE_WRITE)) &&
                               res > ctx->fault_injection.next_write_short_bytes) {
                        res = ctx->fault_injection.next_write_short_bytes;
                        ctx->fault_injection.next_write_short_bytes = 0;
                        ctx->fault_injection.UpdateActive();
                    } else if (ctx->fault_injection.next_pair2_short_bytes > 0 &&
                               req->is_linked_chain &&
                               req->op == OP_READ_FILE &&
                               req->stage == STAGE_READ_DIRECT_PAIR2 &&
                               req->linked_stage_index == 0 &&
                               res > ctx->fault_injection.next_pair2_short_bytes) {
                        res = ctx->fault_injection.next_pair2_short_bytes;
                        ctx->fault_injection.next_pair2_short_bytes = 0;
                        ctx->fault_injection.UpdateActive();
                    } else if (ctx->fault_injection.next_read_at_short_bytes > 0 &&
                               ((req->is_linked_chain && (req->op == OP_READ_AT || req->op == OP_READ_VIEW) && req->linked_stage_index == 1) ||
                                (!req->is_linked_chain && (req->op == OP_READ_AT || req->op == OP_FH_READ_AT || req->op == OP_READ_VIEW || req->op == OP_FH_READ_VIEW_AT) && req->stage == STAGE_READ)) &&
                               res > ctx->fault_injection.next_read_at_short_bytes) {
                        res = ctx->fault_injection.next_read_at_short_bytes;
                        req->continue_short_read = true;
                        ctx->fault_injection.next_read_at_short_bytes = 0;
                        ctx->fault_injection.UpdateActive();
                    }
                }
#endif
                if (req->is_linked_chain) {
                    HandleLinkedCqe(req, res, finished_requests);
                } else {
                    HandleUnlinkedStage(req, res, finished_requests);
                }
            }
        }

        if (RingHasCqOverflow(&ctx->ring)) {
            ctx->stats.cq_overflows++;
            (void)io_uring_get_events(&ctx->ring);
        }
        DrainPendingQueue(ctx, &finished_requests);
        FlushSubmissions(ctx);
        if (io_uring_cq_ready(&ctx->ring) == 0 && RingNeedsTaskRun(&ctx->ring)) {
            (void)io_uring_get_events(&ctx->ring);
        }
    }

    ctx->in_poll_callback = false;
    ResolveFinishedRequests(ctx, finished_requests);
    if (ctx->shutting_down) {
        return;
    }

    DrainPendingQueue(ctx);
    FlushSubmissions(ctx);

    if (ctx->pending_queue.empty() && ctx->pending_pair2_queue.empty() && ctx->unsubmitted_sqes == 0) {
        DisarmPrepareHookIfNeeded(ctx);
    } else {
        ArmPrepareHookIfNeeded(ctx);
    }

    UnrefEventLoopIfIdle(ctx);
}

static void OnPollReadable(uv_poll_t* handle, int status, int events) {
    (void)events;
    RingContext* ctx = static_cast<RingContext*>(handle->data);
    if (!ctx || ctx->shutting_down || status < 0) return;
    ProcessCompletions(ctx);
}

static void OnShardPoolComplete(uv_async_t* handle) {
    RingContext* ctx = static_cast<RingContext*>(handle->data);
    if (!ctx || ctx->shutting_down || !ctx->shard_pool) return;

    std::vector<ShardedBatchJob*> done = ctx->shard_pool->DrainCompleted();
    for (ShardedBatchJob* raw : done) {
        std::unique_ptr<ShardedBatchJob> job(raw);
        if (ctx->shutting_down) continue;
        ResolveShardBatchJob(ctx, job.get());
    }
    if (!ctx->shutting_down) {
        UnrefEventLoopIfIdle(ctx);
    }
}

#endif // URING_FS_INTERNAL_RING_LOOP_HPP

#ifndef URING_FS_INTERNAL_RING_LOOP_HPP
#define URING_FS_INTERNAL_RING_LOOP_HPP

#include "completions_stages.hpp"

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

static inline void ResolveFinishedRequests(RingContext* ctx, std::vector<IORequest*>& finished_requests) {
    if (finished_requests.empty()) return;

    Napi::Env cb_env(ctx->napi_env_raw);
    Napi::HandleScope handle_scope(cb_env);
    Napi::CallbackScope callback_scope(cb_env, ctx->async_context);

    for (IORequest* req : finished_requests) {
        if (req->saved_errno != 0) {
            req->deferred.Reject(
                CreateErrnoError(req->env, req->saved_errno, req->failed_syscall, req->path, req->dest_path)
            );
        } else {
            switch (req->op) {
                case OP_READ_FILE:
                case OP_READ_AT:
                case OP_FH_READ_AT: {
                    if (req->size == 0 || !req->buffer) {
                        Napi::Buffer<char> out = Napi::Buffer<char>::New(req->env, 0);
                        if (req->env.IsExceptionPending()) {
                            RejectWithPendingExceptionOrErrno(req, "read");
                        } else {
                            req->deferred.Resolve(out);
                        }
                    } else if (req->buffer_capacity > 0 &&
                               req->buffer_capacity == ctx->default_optimistic_read_size &&
                               req->size <= ctx->default_optimistic_read_size &&
                               req->size <= OPTIMISTIC_COPY_THRESHOLD) {
                        Napi::Buffer<char> out = Napi::Buffer<char>::Copy(req->env, req->buffer, req->size);
                        if (req->env.IsExceptionPending()) {
                            RejectWithPendingExceptionOrErrno(req, "read");
                        } else {
                            req->deferred.Resolve(out);
                        }
                    } else {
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
                        } else {
                            req->buffer = nullptr;
                            req->buffer_capacity = 0;
                            req->deferred.Resolve(out);
                        }
                    }
                    break;
                }
                case OP_READ_BATCH_AT: {
                    Napi::Array arr = Napi::Array::New(req->env, req->batch_slices.size());
                    bool failed = false;
                    for (size_t i = 0; i < req->batch_slices.size(); ++i) {
                        const auto& s = req->batch_slices[i];
                        Napi::Buffer<char> slice_buf = (s.bytes_read == 0 || !s.buffer)
                            ? Napi::Buffer<char>::New(req->env, 0)
                            : Napi::Buffer<char>::Copy(req->env, s.buffer, s.bytes_read);
                        if (req->env.IsExceptionPending()) {
                            RejectWithPendingExceptionOrErrno(req, "read");
                            failed = true;
                            break;
                        }
                        arr.Set(static_cast<uint32_t>(i), slice_buf);
                    }
                    if (!failed) {
                        req->deferred.Resolve(arr);
                    }
                    break;
                }
                case OP_FH_OPEN: {
                    Napi::Object handleObj = Napi::Object::New(req->env);
                    handleObj.Set("fd", Napi::Number::New(req->env, req->fd));
                    handleObj.Set("directSlot", Napi::Number::New(req->env, req->direct_slot));
                    req->deferred.Resolve(handleObj);
                    break;
                }
                case OP_WRITE_FILE:
                case OP_WRITEV:
                case OP_READV:
                case OP_FH_READ:
                case OP_FH_WRITE:
                case OP_FH_READV:
                case OP_FH_WRITEV:
                    req->deferred.Resolve(Napi::Number::New(req->env, static_cast<double>(req->size)));
                    break;
                case OP_STAT:
                case OP_LSTAT:
                case OP_FH_STAT:
                    req->deferred.Resolve(BuildStatObject(req->env, req->stx));
                    break;
                default:
                    req->deferred.Resolve(req->env.Undefined());
                    break;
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
                if (raw_data == 0) continue;
                if (raw_data & 1ULL) {
                    ctx->direct_slots.Free(static_cast<int>(raw_data >> 1));
                    continue;
                }

                IORequest* req = reinterpret_cast<IORequest*>(static_cast<uintptr_t>(raw_data));
                int res = item.res;
#ifdef URING_FS_ENABLE_FAULT_INJECTION
                if (__builtin_expect(ctx->fault_injection.active, 0)) {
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
                               ((req->is_linked_chain && req->op == OP_READ_AT && req->linked_stage_index == 1) ||
                                (!req->is_linked_chain && (req->op == OP_READ_AT || req->op == OP_FH_READ_AT) && req->stage == STAGE_READ)) &&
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
        DrainPendingQueue(ctx);
        FlushSubmissions(ctx);
        if (io_uring_cq_ready(&ctx->ring) == 0 && RingNeedsTaskRun(&ctx->ring)) {
            (void)io_uring_get_events(&ctx->ring);
        }
    }

    ResolveFinishedRequests(ctx, finished_requests);

    DrainPendingQueue(ctx);
    FlushSubmissions(ctx);

    if (ctx->pending_queue.empty() && ctx->pending_pair2_queue.empty() && ctx->unsubmitted_sqes == 0) {
        DisarmPrepareHookIfNeeded(ctx);
    } else {
        ArmPrepareHookIfNeeded(ctx);
    }

    UnrefEventLoopIfIdle(ctx);
    ctx->in_poll_callback = false;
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
    for (ShardedBatchJob* job : done) {
        ctx->stats.total_sqes_prepared += job->total_sqes.load(std::memory_order_relaxed);
        ctx->stats.total_submit_syscalls += job->total_submits.load(std::memory_order_relaxed);
        ctx->stats.total_cqes_reaped += job->total_cqes.load(std::memory_order_relaxed);

        size_t n = job->items.size();
        if (ctx->active_requests >= n) {
            ctx->active_requests -= n;
        } else {
            ctx->active_requests = 0;
        }

        Napi::HandleScope scope(job->env);
        Napi::CallbackScope cb_scope(job->env, ctx->async_context);

        auto reject_pending = [&]() {
            if (job->env.IsExceptionPending()) {
                Napi::Error err = job->env.GetAndClearPendingException();
                job->deferred.Reject(err.Value());
            } else {
                job->deferred.Reject(Napi::Error::New(job->env, "Failed to allocate batch completion result").Value());
            }
        };

        if (job->is_write) {
            bool any_err = false;
            for (const auto& it : job->items) {
                if (it.saved_errno != 0) {
                    any_err = true;
                    break;
                }
            }
            if (!any_err) {
                job->deferred.Resolve(job->env.Null());
            } else {
                Napi::Int32Array errs = Napi::Int32Array::New(job->env, n * 2);
                if (job->env.IsExceptionPending()) {
                    reject_pending();
                } else {
                    int32_t* ep = errs.Data();
                    if (ep == nullptr) {
                        reject_pending();
                    } else {
                        for (size_t i = 0; i < n; ++i) {
                            ep[i * 2] = -job->items[i].saved_errno;
                            ep[i * 2 + 1] = static_cast<int32_t>(job->items[i].syscall_id);
                        }
                        job->deferred.Resolve(errs);
                    }
                }
            }
        } else {
            bool failed = false;
            Napi::Array slabs_arr = Napi::Array::New(job->env, SHARD_COUNT);
            if (job->env.IsExceptionPending()) {
                failed = true;
            } else {
                for (uint32_t s = 0; s < SHARD_COUNT; ++s) {
                    if (job->slabs[s].data != nullptr && job->slabs[s].len > 0) {
                        char* raw = job->slabs[s].data;
                        size_t len = job->slabs[s].len;
                        if (len < job->slabs[s].cap) {
                            char* shrunk = static_cast<char*>(std::realloc(raw, len));
                            if (shrunk != nullptr) {
                                raw = shrunk;
                                job->slabs[s].data = shrunk;
                                job->slabs[s].cap = len;
                            }
                        }
                        Napi::Buffer<char> buf = Napi::Buffer<char>::New(
                            job->env,
                            raw,
                            len,
                            [](Napi::Env, char* p) { std::free(p); }
                        );
                        if (job->env.IsExceptionPending()) {
                            failed = true;
                            break;
                        }
                        job->slabs[s].data = nullptr;
                        job->slabs[s].len = 0;
                        job->slabs[s].cap = 0;
                        slabs_arr.Set(s, buf);
                    } else {
                        slabs_arr.Set(s, job->env.Null());
                    }
                }
            }

            if (failed) {
                reject_pending();
            } else {
                Napi::Float64Array meta = Napi::Float64Array::New(job->env, n * 3);
                if (job->env.IsExceptionPending() || meta.Data() == nullptr) {
                    reject_pending();
                } else {
                    double* mp = meta.Data();
                    for (size_t i = 0; i < n; ++i) {
                        const auto& it = job->items[i];
                        if (it.saved_errno != 0) {
                            mp[i * 3] = -static_cast<double>(it.saved_errno);
                            mp[i * 3 + 1] = static_cast<double>(it.syscall_id);
                            mp[i * 3 + 2] = 0.0;
                        } else {
                            mp[i * 3] = static_cast<double>(it.shard_idx);
                            mp[i * 3 + 1] = static_cast<double>(it.slab_offset);
                            mp[i * 3 + 2] = static_cast<double>(it.bytes_read);
                        }
                    }
                    Napi::Object out = Napi::Object::New(job->env);
                    if (job->env.IsExceptionPending()) {
                        reject_pending();
                    } else {
                        out.Set("slabs", slabs_arr);
                        out.Set("meta", meta);
                        job->deferred.Resolve(out);
                    }
                }
            }
        }

        ctx->shard_pool->NotifyBatchResolved();
        delete job;
    }
    UnrefEventLoopIfIdle(ctx);
}

#endif // URING_FS_INTERNAL_RING_LOOP_HPP

#ifndef URING_FS_INTERNAL_CANCEL_OPS_HPP
#define URING_FS_INTERNAL_CANCEL_OPS_HPP

#include "ring_loop.hpp"

static inline bool CancelIORequestByToken(RingContext* ctx, uint64_t token) {
    if (!ctx || !ctx->ring_supported || ctx->shutting_down || token == 0) {
        return false;
    }
    auto it = ctx->cancel_map.find(token);
    if (it == ctx->cancel_map.end()) {
        return false;
    }
    IORequest* req = it->second;
    if (!req || req->cancel_requested) {
        return false;
    }
    req->cancel_requested = true;

    // Case A: Request is still sitting in pending_queue (no SQE submitted yet).
    if (!req->is_linked_chain && req->pending_linked_cqes == 0) {
        for (auto qit = ctx->pending_queue.begin(); qit != ctx->pending_queue.end(); ++qit) {
            if (*qit == req) {
                ctx->pending_queue.erase(qit);
                req->saved_errno = ECANCELED;
                req->failed_syscall = "cancel";
                {
                    Napi::HandleScope scope(req->env);
                    req->deferred.Reject(
                        CreateErrnoError(req->env, ECANCELED, "cancel", req->path, req->dest_path)
                    );
                }
                if (req->owns_dir_fd && req->dir_fd >= 0) {
                    EnqueueAsyncClose(ctx, req->dir_fd);
                    req->dir_fd = AT_FDCWD;
                    req->owns_dir_fd = false;
                }
                delete req;
                if (ctx->active_requests > 0) {
                    ctx->active_requests--;
                }
                ctx->stats.cancel_requests++;
                UnrefEventLoopIfIdle(ctx);
                return true;
            }
        }
    }

    // Case B: Request has active SQE(s) in the kernel.
    // Submit IORING_OP_ASYNC_CANCEL; do NOT delete req until all in-flight CQEs drain.
    if (io_uring_sq_space_left(&ctx->ring) < 1 && ctx->unsubmitted_sqes > 0) {
        FlushSubmissions(ctx);
    }
    struct io_uring_sqe* sqe = io_uring_get_sqe(&ctx->ring);
    if (!sqe) {
        return false;
    }
    io_uring_prep_cancel64(sqe, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(req)), 0);
    io_uring_sqe_set_data64(sqe, 0ULL);
    ctx->unsubmitted_sqes++;
    ctx->in_flight_sqes++;
    ctx->stats.total_sqes_prepared++;
    ctx->stats.cancel_requests++;
    FlushSubmissions(ctx);
    return true;
}

Napi::Value GetLastCancelToken(const Napi::CallbackInfo& info) {
    RingContext* ctx = GetContext(info.Env());
    return Napi::Number::New(info.Env(), static_cast<double>(ctx ? ctx->last_cancel_token : 0ULL));
}

Napi::Value CancelRequestUring(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    if (info.Length() < 1 || !info[0].IsNumber()) {
        return Napi::Boolean::New(env, false);
    }
    int64_t raw = info[0].As<Napi::Number>().Int64Value();
    if (raw <= 0) {
        return Napi::Boolean::New(env, false);
    }
    RingContext* ctx = GetContext(env);
    bool ok = CancelIORequestByToken(ctx, static_cast<uint64_t>(raw));
    return Napi::Boolean::New(env, ok);
}

#endif // URING_FS_INTERNAL_CANCEL_OPS_HPP

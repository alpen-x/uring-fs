#ifndef URING_FS_INTERNAL_SCHEDULER_HPP
#define URING_FS_INTERNAL_SCHEDULER_HPP

#include "linked_sqe_chains.hpp"

static bool TryScheduleSingleSqe(RingContext* ctx, IORequest* req) {
    if (ctx->in_flight_sqes + 1 > ctx->stats.queue_depth) {
        return false;
    }
    struct io_uring_sqe* sqe = io_uring_get_sqe(&ctx->ring);
    if (!sqe && ctx->unsubmitted_sqes > 0) {
        FlushSubmissions(ctx);
        sqe = io_uring_get_sqe(&ctx->ring);
    }
    if (!sqe) {
        return false;
    }
    PrepSqeForRequest(ctx, sqe, req);
    return true;
}

static inline void RejectFatalOom(IORequest* req, bool use_callback_scope = true) {
    RingContext* ctx = req->ctx;
    Napi::HandleScope scope(req->env);
    if (use_callback_scope) {
        Napi::CallbackScope cb_scope(req->env, ctx->async_context);
        req->deferred.Reject(CreateErrnoError(
            req->env,
            req->saved_errno ? req->saved_errno : ENOMEM,
            req->failed_syscall ? req->failed_syscall : "read",
            req->path,
            req->dest_path
        ));
    } else {
        req->deferred.Reject(CreateErrnoError(
            req->env,
            req->saved_errno ? req->saved_errno : ENOMEM,
            req->failed_syscall ? req->failed_syscall : "read",
            req->path,
            req->dest_path
        ));
    }
    delete req;
    if (ctx->active_requests > 0) {
        ctx->active_requests--;
    }
    UnrefEventLoopIfIdle(ctx);
}

static void ScheduleStage(IORequest* req) {
    RingContext* ctx = req->ctx;
    if (req->stage == STAGE_READ_DIRECT_PAIR2) {
        if (ctx->pending_pair2_queue.empty() && TryScheduleLinkedReadPair2(req)) {
            return;
        }
        ctx->pending_pair2_queue.push_back(req);
        ctx->stats.overflow_queued++;
        ArmPrepareHookIfNeeded(ctx);
        return;
    }

    if (req->direct_slot >= 0) {
        if (ctx->pending_pair2_queue.empty() && TryScheduleSingleSqe(ctx, req)) {
            ArmPrepareHookIfNeeded(ctx);
            return;
        }
        ctx->pending_pair2_queue.push_back(req);
        ctx->stats.overflow_queued++;
        ArmPrepareHookIfNeeded(ctx);
        return;
    }

    if (ctx->pending_queue.empty()) {
        LinkSchedResult lres = TryScheduleLinkedForOpen(req);
        if (lres == LinkSchedResult::Scheduled) {
            return;
        }
        if (lres == LinkSchedResult::FatalOom) {
            RejectFatalOom(req, false);
            return;
        }
        if (lres == LinkSchedResult::FallbackUnlinked && TryScheduleSingleSqe(ctx, req)) {
            ArmPrepareHookIfNeeded(ctx);
            return;
        }
    }

    ctx->pending_queue.push_back(req);
    ctx->stats.overflow_queued++;
    ArmPrepareHookIfNeeded(ctx);
}

static void DrainPendingQueue(RingContext* ctx, std::vector<IORequest*>* deferred_rejects) {
    while (!ctx->pending_pair2_queue.empty()) {
        IORequest* req = ctx->pending_pair2_queue.front();
        if (req->stage == STAGE_READ_DIRECT_PAIR2) {
            if (TryScheduleLinkedReadPair2(req)) {
                ctx->pending_pair2_queue.pop_front();
                continue;
            }
            break;
        }
        if (TryScheduleSingleSqe(ctx, req)) {
            ctx->pending_pair2_queue.pop_front();
            continue;
        }
        break;
    }

    while (!ctx->pending_queue.empty()) {
        IORequest* req = ctx->pending_queue.front();
        LinkSchedResult lres = TryScheduleLinkedForOpen(req);
        if (lres == LinkSchedResult::Scheduled) {
            ctx->pending_queue.pop_front();
            continue;
        }
        if (lres == LinkSchedResult::RetryLater) {
            break;
        }
        if (lres == LinkSchedResult::FatalOom) {
            ctx->pending_queue.pop_front();
            if (deferred_rejects != nullptr) {
                if (!req->saved_errno) req->saved_errno = ENOMEM;
                if (!req->failed_syscall) req->failed_syscall = "read";
                deferred_rejects->push_back(req);
            } else {
                RejectFatalOom(req, true);
                if (ctx->shutting_down) return;
            }
            continue;
        }
        if (!TryScheduleSingleSqe(ctx, req)) {
            break;
        }
        ctx->pending_queue.pop_front();
    }
}

static inline void FlushRingHook(RingContext* ctx) {
    if (!ctx || ctx->shutting_down) return;
    DrainPendingQueue(ctx);
    FlushSubmissions(ctx);
    if (ctx->pending_queue.empty() && ctx->pending_pair2_queue.empty() && ctx->unsubmitted_sqes == 0) {
        DisarmPrepareHookIfNeeded(ctx);
    }
}

static void OnPrepareFlush(uv_prepare_t* handle) {
    FlushRingHook(static_cast<RingContext*>(handle->data));
}

static void OnCheckFlush(uv_check_t* handle) {
    FlushRingHook(static_cast<RingContext*>(handle->data));
}


#endif // URING_FS_INTERNAL_SCHEDULER_HPP

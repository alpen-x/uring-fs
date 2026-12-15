#ifndef URING_FS_INTERNAL_SCHEDULER_HPP
#define URING_FS_INTERNAL_SCHEDULER_HPP

#include "sqe_prep.hpp"

static bool HasSqSpaceForChain(RingContext* ctx, uint32_t num_sqes) {
    if (ctx->in_flight_sqes + num_sqes > ctx->stats.queue_depth) {
        return false;
    }
    if (io_uring_sq_space_left(&ctx->ring) < num_sqes && ctx->unsubmitted_sqes > 0) {
        FlushSubmissions(ctx);
    }
    return io_uring_sq_space_left(&ctx->ring) >= num_sqes;
}

static void InitLinkedChainSqes(
    IORequest* req,
    uint32_t num_sqes,
    int slot,
    int open_flags,
    mode_t open_mode,
    struct io_uring_sqe** out_sqes
) {
    RingContext* ctx = req->ctx;
    for (uint32_t i = 0; i < num_sqes; ++i) {
        out_sqes[i] = io_uring_get_sqe(&ctx->ring);
    }

    req->direct_slot = slot;
    req->is_linked_chain = true;
    req->pending_linked_cqes = num_sqes;
    req->linked_stage_index = 0;
    req->open_succeeded = false;
    req->writev_completed = false;
    req->needs_retry = false;
    req->close_canceled = false;

    PrepOpenDirectSqe(
        out_sqes[0], req->use_openat2, req->dir_fd, req->path.c_str(),
        open_flags, open_mode, req->resolve_flags, &req->open_how_buf, static_cast<unsigned>(slot)
    );
    out_sqes[0]->flags |= IOSQE_IO_LINK;
    io_uring_prep_close_direct(out_sqes[num_sqes - 1], static_cast<unsigned>(slot));
}

static LinkSchedResult ReserveLinkedChain(
    IORequest* req,
    uint32_t num_sqes,
    int open_flags,
    mode_t open_mode,
    struct io_uring_sqe** out_sqes
) {
    RingContext* ctx = req->ctx;
    if (!ctx->direct_slots.supported) {
        return LinkSchedResult::FallbackUnlinked;
    }
    if (!HasSqSpaceForChain(ctx, num_sqes)) {
        return LinkSchedResult::RetryLater;
    }
    int slot = ctx->direct_slots.Allocate(false);
    if (slot < 0) {
        return LinkSchedResult::RetryLater;
    }
    InitLinkedChainSqes(req, num_sqes, slot, open_flags, open_mode, out_sqes);
    return LinkSchedResult::Scheduled;
}

static void CommitLinkedSqes(RingContext* ctx, uint32_t num_sqes) {
    ctx->unsubmitted_sqes += num_sqes;
    ctx->in_flight_sqes += num_sqes;
    ctx->stats.total_sqes_prepared += num_sqes;
    ArmPrepareHookIfNeeded(ctx);
}

// Stamps user_data only after every io_uring_prep_* call, so correctness never depends on
// liburing's prep helpers leaving sqe->user_data untouched.
static void CommitLinkedChain(IORequest* req, struct io_uring_sqe** sqes, uint32_t num_sqes) {
    for (uint32_t i = 0; i < num_sqes; ++i) {
        io_uring_sqe_set_data(sqes[i], req);
    }
    CommitLinkedSqes(req->ctx, num_sqes);
}

static LinkSchedResult TryScheduleLinkedWrite(IORequest* req) {
    if (req->size > MAX_IO_CHUNK) return LinkSchedResult::FallbackUnlinked;
    uint32_t needed = (req->size == 0)
        ? (req->flush_after_write ? 3 : 2)
        : (req->flush_after_write ? 4 : 3);
    struct io_uring_sqe* sqes[4];
    LinkSchedResult res = ReserveLinkedChain(req, needed, req->open_flags, req->mode, sqes);
    if (res != LinkSchedResult::Scheduled) {
        return res;
    }
    uint32_t idx = 1;
    if (req->size > 0) {
        uint64_t write_offset = (req->open_flags & O_APPEND) ? static_cast<uint64_t>(-1) : 0;
        io_uring_prep_write(sqes[idx], req->direct_slot, req->write_ptr, static_cast<unsigned>(req->size), write_offset);
        sqes[idx]->flags |= IOSQE_FIXED_FILE | IOSQE_IO_HARDLINK;
        idx++;
    }
    if (req->flush_after_write) {
        io_uring_prep_fsync(sqes[idx], req->direct_slot, req->fsync_flags);
        sqes[idx]->flags |= IOSQE_FIXED_FILE | IOSQE_IO_HARDLINK;
    }
    CommitLinkedChain(req, sqes, needed);
    return LinkSchedResult::Scheduled;
}

static LinkSchedResult TryScheduleLinked3Sqe(
    IORequest* req,
    RequestStage mid_stage,
    int open_flags,
    mode_t open_mode = 0
) {
    struct io_uring_sqe* sqes[3];
    LinkSchedResult res = ReserveLinkedChain(req, 3, open_flags, open_mode, sqes);
    if (res != LinkSchedResult::Scheduled) {
        return res;
    }
    PrepSqeBody(sqes[1], req, mid_stage);
    sqes[1]->flags |= IOSQE_FIXED_FILE | IOSQE_IO_HARDLINK;
    CommitLinkedChain(req, sqes, 3);
    return LinkSchedResult::Scheduled;
}

// Unified Optimization #1 + #2:
// - When optimistic_read_size > 0: links OPENAT_DIRECT(slot) -> READ(slot, optimistic_read_size) in a single submission.
// - When optimistic_read_size == 0: links OPENAT_DIRECT(slot) -> STATX(path) in Pair 1, then READ(slot) -> CLOSE_DIRECT(slot) in Pair 2.
static LinkSchedResult TryScheduleLinkedReadPair1(IORequest* req) {
    RingContext* ctx = req->ctx;
    if (!ctx->direct_slots.supported || (req->use_openat2 && req->optimistic_read_size == 0)) {
        return LinkSchedResult::FallbackUnlinked;
    }
    if (!HasSqSpaceForChain(ctx, 2)) {
        return LinkSchedResult::RetryLater;
    }
    int slot = ctx->direct_slots.Allocate(false);
    if (slot < 0) {
        return LinkSchedResult::RetryLater;
    }
    if (req->optimistic_read_size > 0) {
        req->buffer = ctx->optimistic_pool.Acquire(req->optimistic_read_size, ctx->default_optimistic_read_size);
        if (!req->buffer) {
            ctx->direct_slots.Free(slot);
            req->saved_errno = ENOMEM;
            req->failed_syscall = "read";
            return LinkSchedResult::FatalOom;
        }
        req->buffer_capacity = req->optimistic_read_size;
        req->size = req->optimistic_read_size;
        req->offset = 0;
        req->optimistic_read = true;
    }

    req->direct_slot = slot;
    req->is_linked_chain = true;
    req->pending_linked_cqes = 2;
    req->linked_stage_index = 0;
    req->open_succeeded = false;
    req->writev_completed = false;
    req->needs_retry = false;
    req->close_canceled = false;

    struct io_uring_sqe* sqe0 = io_uring_get_sqe(&ctx->ring);
    PrepOpenDirectSqe(
        sqe0, req->use_openat2, req->dir_fd, req->path.c_str(),
        req->open_flags, req->mode, req->resolve_flags, &req->open_how_buf, static_cast<unsigned>(slot)
    );
    sqe0->flags |= IOSQE_IO_LINK;
    io_uring_sqe_set_data(sqe0, req);

    struct io_uring_sqe* sqe1 = io_uring_get_sqe(&ctx->ring);
    if (req->optimistic_read) {
        size_t opt_len = req->optimistic_read_size > MAX_IO_CHUNK ? static_cast<size_t>(MAX_IO_CHUNK) : req->optimistic_read_size;
        io_uring_prep_read(sqe1, slot, req->buffer, static_cast<unsigned>(opt_len), 0);
        sqe1->flags |= IOSQE_FIXED_FILE;
    } else {
        io_uring_prep_statx(sqe1, AT_FDCWD, req->path.c_str(), 0, STATX_SIZE | STATX_MODE, &req->stx);
    }
    io_uring_sqe_set_data(sqe1, req);

    CommitLinkedSqes(ctx, 2);
    return LinkSchedResult::Scheduled;
}

static LinkSchedResult TryScheduleLinkedReadAt(IORequest* req) {
    RingContext* ctx = req->ctx;
    if (!ctx->direct_slots.supported || req->size > MAX_IO_CHUNK) {
        return LinkSchedResult::FallbackUnlinked;
    }
    if (!HasSqSpaceForChain(ctx, 3)) {
        return LinkSchedResult::RetryLater;
    }
    int slot = ctx->direct_slots.Allocate(false);
    if (slot < 0) {
        return LinkSchedResult::RetryLater;
    }
    if (!AllocateReadBuffer(req)) {
        ctx->direct_slots.Free(slot);
        req->saved_errno = ENOMEM;
        req->failed_syscall = "read";
        return LinkSchedResult::FatalOom;
    }
    struct io_uring_sqe* sqes[3];
    InitLinkedChainSqes(req, 3, slot, req->open_flags, req->mode, sqes);
    req->offset = 0;
    unsigned int chunk = req->size > 0 ? static_cast<unsigned int>(req->size) : 1;
    io_uring_prep_read(sqes[1], req->direct_slot, req->buffer, chunk, req->file_offset);
    sqes[1]->flags |= IOSQE_FIXED_FILE | IOSQE_IO_HARDLINK;
    CommitLinkedChain(req, sqes, 3);
    return LinkSchedResult::Scheduled;
}

static bool TryScheduleLinkedReadPair2(IORequest* req) {
    RingContext* ctx = req->ctx;
    if (!HasSqSpaceForChain(ctx, 2)) {
        return false;
    }
    req->is_linked_chain = true;
    req->pending_linked_cqes = 2;
    req->linked_stage_index = 0;
    req->needs_retry = false;
    req->close_canceled = false;

    size_t remaining = req->size - req->offset;
    unsigned int chunk = remaining > MAX_IO_CHUNK ? static_cast<unsigned int>(MAX_IO_CHUNK) : static_cast<unsigned int>(remaining);

    struct io_uring_sqe* sqe0 = io_uring_get_sqe(&ctx->ring);
    io_uring_prep_read(sqe0, req->direct_slot, req->buffer + req->offset, chunk, req->file_offset + req->offset);
    sqe0->flags |= IOSQE_FIXED_FILE | IOSQE_IO_LINK;
    io_uring_sqe_set_data(sqe0, req);

    struct io_uring_sqe* sqe1 = io_uring_get_sqe(&ctx->ring);
    io_uring_prep_close_direct(sqe1, static_cast<unsigned>(req->direct_slot));
    io_uring_sqe_set_data(sqe1, req);

    CommitLinkedSqes(ctx, 2);
    return true;
}

static constexpr size_t MAX_LINKED_BATCH_SLICES = 30;
static constexpr size_t MAX_LINKED_BATCH_SQES = MAX_LINKED_BATCH_SLICES + 2;

static LinkSchedResult TryScheduleLinkedReadBatchAt(IORequest* req) {
    RingContext* ctx = req->ctx;
    if (!ctx->direct_slots.supported || req->batch_slices.empty() || req->batch_slices.size() > MAX_LINKED_BATCH_SLICES) {
        return LinkSchedResult::FallbackUnlinked;
    }
    for (const auto& s : req->batch_slices) {
        if (s.size > MAX_IO_CHUNK) return LinkSchedResult::FallbackUnlinked;
    }
    uint32_t needed = 2 + static_cast<uint32_t>(req->batch_slices.size());
    if (!HasSqSpaceForChain(ctx, needed)) {
        return LinkSchedResult::RetryLater;
    }
    int slot = ctx->direct_slots.Allocate(false);
    if (slot < 0) {
        return LinkSchedResult::RetryLater;
    }
    bool allocated_here[MAX_LINKED_BATCH_SLICES] = {};
    for (size_t i = 0; i < req->batch_slices.size(); ++i) {
        if (req->batch_slices[i].buffer != nullptr) continue;
        size_t alloc_sz = req->batch_slices[i].size > 0 ? req->batch_slices[i].size : 1;
        req->batch_slices[i].buffer = static_cast<char*>(std::malloc(alloc_sz));
        if (req->batch_slices[i].buffer) {
            allocated_here[i] = true;
            continue;
        }
        for (size_t j = 0; j < i; ++j) {
            if (!allocated_here[j]) continue;
            std::free(req->batch_slices[j].buffer);
            req->batch_slices[j].buffer = nullptr;
        }
        ctx->direct_slots.Free(slot);
        req->saved_errno = ENOMEM;
        req->failed_syscall = "read";
        return LinkSchedResult::FatalOom;
    }
    struct io_uring_sqe* sqes[MAX_LINKED_BATCH_SQES];
    InitLinkedChainSqes(req, needed, slot, req->open_flags, req->mode, sqes);
    for (size_t i = 0; i < req->batch_slices.size(); ++i) {
        unsigned int chunk = req->batch_slices[i].size > 0 ? static_cast<unsigned int>(req->batch_slices[i].size) : 1;
        io_uring_prep_read(sqes[1 + i], req->direct_slot, req->batch_slices[i].buffer, chunk, req->batch_slices[i].file_offset);
        sqes[1 + i]->flags |= IOSQE_FIXED_FILE | IOSQE_IO_HARDLINK;
    }
    CommitLinkedChain(req, sqes, needed);
    return LinkSchedResult::Scheduled;
}

static LinkSchedResult TryScheduleLinkedWritev(IORequest* req) {
    uint32_t needed = req->flush_after_write ? 4 : 3;
    struct io_uring_sqe* sqes[4];
    LinkSchedResult res = ReserveLinkedChain(req, needed, req->open_flags, req->mode, sqes);
    if (res != LinkSchedResult::Scheduled) {
        return res;
    }
    uint64_t write_offset = (req->open_flags & O_APPEND || req->file_offset == static_cast<uint64_t>(-1))
        ? static_cast<uint64_t>(-1)
        : req->file_offset;
    io_uring_prep_writev(sqes[1], req->direct_slot, req->iovecs.data(), static_cast<unsigned>(req->iovecs.size()), write_offset);
    sqes[1]->flags |= IOSQE_FIXED_FILE | IOSQE_IO_HARDLINK;
    if (req->flush_after_write) {
        io_uring_prep_fsync(sqes[2], req->direct_slot, req->fsync_flags);
        sqes[2]->flags |= IOSQE_FIXED_FILE | IOSQE_IO_HARDLINK;
    }
    CommitLinkedChain(req, sqes, needed);
    return LinkSchedResult::Scheduled;
}

static LinkSchedResult TryScheduleLinkedForOpen(IORequest* req) {
    if (req->stage != STAGE_OPEN || req->skip_linked) {
        return LinkSchedResult::FallbackUnlinked;
    }
    switch (req->op) {
        case OP_WRITE_FILE:
            return TryScheduleLinkedWrite(req);
        case OP_FSYNC:
            return TryScheduleLinked3Sqe(req, STAGE_FSYNC, req->open_flags, req->mode);
        case OP_READ_FILE:
            return TryScheduleLinkedReadPair1(req);
        case OP_READ_AT:
            return TryScheduleLinkedReadAt(req);
        case OP_READ_BATCH_AT:
            return TryScheduleLinkedReadBatchAt(req);
        case OP_READV:
            return TryScheduleLinked3Sqe(req, STAGE_READV, req->open_flags, req->mode);
        case OP_WRITEV:
            return TryScheduleLinkedWritev(req);
        case OP_FALLOCATE:
            return TryScheduleLinked3Sqe(req, STAGE_FALLOCATE, req->open_flags, req->mode);
        case OP_FADVISE:
            return TryScheduleLinked3Sqe(req, STAGE_FADVISE, req->open_flags, req->mode);
        default:
            return LinkSchedResult::FallbackUnlinked;
    }
}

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

static inline void RejectFatalOom(IORequest* req) {
    RingContext* ctx = req->ctx;
    Napi::HandleScope scope(req->env);
    Napi::CallbackScope cb_scope(req->env, ctx->async_context);
    req->deferred.Reject(CreateErrnoError(
        req->env,
        req->saved_errno ? req->saved_errno : ENOMEM,
        req->failed_syscall ? req->failed_syscall : "read",
        req->path,
        req->dest_path
    ));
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
            RejectFatalOom(req);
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

static void DrainPendingQueue(RingContext* ctx) {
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
            RejectFatalOom(req);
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

#ifndef URING_FS_INTERNAL_SCHEDULER_HPP
#define URING_FS_INTERNAL_SCHEDULER_HPP

#include "ring_state.hpp"

static void PrepSqeBody(struct io_uring_sqe* sqe, IORequest* req, RequestStage stage) {
    switch (stage) {
        case STAGE_OPEN:
            io_uring_prep_openat(sqe, AT_FDCWD, req->path.c_str(), req->open_flags | O_CLOEXEC, req->mode);
            break;
        case STAGE_OPEN_DIRECT: {
            int open_flags = req->open_flags & ~O_CLOEXEC;
            io_uring_prep_openat_direct(sqe, AT_FDCWD, req->path.c_str(), open_flags, req->mode, static_cast<unsigned>(req->direct_slot));
            break;
        }
        case STAGE_OPEN_DEST: {
            int dflags = O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC;
            if (req->copy_flags & 1) { // COPYFILE_EXCL (UV_FS_COPYFILE_EXCL = 1)
                dflags |= O_EXCL;
            }
            io_uring_prep_openat(sqe, AT_FDCWD, req->dest_path.c_str(), dflags, req->mode);
            break;
        }
        case STAGE_STATX:
            if (req->op == OP_STAT) {
                io_uring_prep_statx(sqe, AT_FDCWD, req->path.c_str(), 0, STATX_BASIC_STATS | STATX_BTIME, &req->stx);
            } else if (req->op == OP_LSTAT) {
                io_uring_prep_statx(sqe, AT_FDCWD, req->path.c_str(), AT_SYMLINK_NOFOLLOW, STATX_BASIC_STATS | STATX_BTIME, &req->stx);
            } else if (req->op == OP_ACCESS) {
                unsigned int mask = (req->access_mode & (R_OK | W_OK | X_OK))
                    ? (STATX_MODE | STATX_UID | STATX_GID)
                    : STATX_TYPE;
                io_uring_prep_statx(sqe, AT_FDCWD, req->path.c_str(), 0, mask, &req->stx);
            } else if (req->op == OP_FH_STAT) {
                io_uring_prep_statx(sqe, req->fd, "", AT_EMPTY_PATH, STATX_BASIC_STATS | STATX_BTIME, &req->stx);
            } else if (req->direct_slot >= 0) {
                io_uring_prep_statx(sqe, AT_FDCWD, req->path.c_str(), 0, STATX_SIZE | STATX_MODE, &req->stx);
            } else {
                io_uring_prep_statx(sqe, req->fd, "", AT_EMPTY_PATH, STATX_SIZE | STATX_MODE, &req->stx);
            }
            break;
        case STAGE_READ: {
            size_t remaining = req->size - req->offset;
            unsigned int chunk = remaining > MAX_IO_CHUNK ? static_cast<unsigned int>(MAX_IO_CHUNK) : static_cast<unsigned int>(remaining);
            if (chunk == 0 && (req->op == OP_READ_AT || req->op == OP_FH_READ_AT || req->op == OP_READ_BATCH_AT)) {
                chunk = 1;
            }
            uint64_t read_offset = (req->file_offset == static_cast<uint64_t>(-1))
                ? static_cast<uint64_t>(-1)
                : (req->file_offset + req->offset);
            if (req->direct_slot >= 0) {
                io_uring_prep_read(sqe, req->direct_slot, req->buffer + req->offset, chunk, read_offset);
                sqe->flags |= IOSQE_FIXED_FILE;
            } else {
                io_uring_prep_read(sqe, req->fd, req->buffer + req->offset, chunk, read_offset);
            }
            break;
        }
        case STAGE_READ_DIRECT_PAIR2:
            break;
        case STAGE_READV: {
            int target = (req->direct_slot >= 0) ? req->direct_slot : req->fd;
            io_uring_prep_readv(sqe, target, req->iovecs.data(), static_cast<unsigned>(req->iovecs.size()), req->file_offset);
            if (req->direct_slot >= 0) {
                sqe->flags |= IOSQE_FIXED_FILE;
            }
            break;
        }
        case STAGE_WRITE: {
            size_t remaining = req->size - req->offset;
            unsigned int chunk = remaining > MAX_IO_CHUNK ? static_cast<unsigned int>(MAX_IO_CHUNK) : static_cast<unsigned int>(remaining);
            uint64_t write_offset = (req->open_flags & O_APPEND || req->file_offset == static_cast<uint64_t>(-1))
                ? static_cast<uint64_t>(-1)
                : (req->file_offset + req->offset);
            if (req->direct_slot >= 0 && req->op != OP_COPY_FILE) {
                io_uring_prep_write(sqe, req->direct_slot, req->write_ptr + req->offset, chunk, write_offset);
                sqe->flags |= IOSQE_FIXED_FILE;
            } else {
                int target_fd = (req->op == OP_COPY_FILE) ? req->dest_fd : req->fd;
                io_uring_prep_write(sqe, target_fd, req->write_ptr + req->offset, chunk, write_offset);
            }
            break;
        }
        case STAGE_WRITEV: {
            int target = (req->direct_slot >= 0) ? req->direct_slot : req->fd;
            uint64_t write_offset = (req->open_flags & O_APPEND || req->file_offset == static_cast<uint64_t>(-1))
                ? static_cast<uint64_t>(-1)
                : req->file_offset;
            io_uring_prep_writev(sqe, target, req->iovecs.data(), static_cast<unsigned>(req->iovecs.size()), write_offset);
            if (req->direct_slot >= 0) {
                sqe->flags |= IOSQE_FIXED_FILE;
            }
            break;
        }
        case STAGE_FALLOCATE: {
            int target = (req->direct_slot >= 0) ? req->direct_slot : req->fd;
            io_uring_prep_fallocate(sqe, target, req->falloc_mode, req->file_offset, req->size);
            if (req->direct_slot >= 0) {
                sqe->flags |= IOSQE_FIXED_FILE;
            }
            break;
        }
        case STAGE_FADVISE: {
            int target = (req->direct_slot >= 0) ? req->direct_slot : req->fd;
            off_t fadv_len = req->size > 0xffffffffULL ? static_cast<off_t>(0xffffffffULL) : static_cast<off_t>(req->size);
            io_uring_prep_fadvise(sqe, target, req->file_offset, fadv_len, req->fadvise_advice);
            if (req->direct_slot >= 0) {
                sqe->flags |= IOSQE_FIXED_FILE;
            }
            break;
        }
        case STAGE_COPY_SPLICE_IN: {
            size_t remaining = req->size - req->offset;
            unsigned int chunk = remaining > MAX_SPLICE_CHUNK ? MAX_SPLICE_CHUNK : static_cast<unsigned int>(remaining);
            io_uring_prep_splice(sqe, req->fd, static_cast<int64_t>(req->offset), req->pipefd[1], -1, chunk, SPLICE_F_MOVE);
            break;
        }
        case STAGE_COPY_SPLICE_OUT: {
            io_uring_prep_splice(
                sqe,
                req->pipefd[0],
                -1,
                req->dest_fd,
                static_cast<int64_t>(req->write_offset),
                static_cast<unsigned int>(req->splice_in_pipe),
                SPLICE_F_MOVE
            );
            break;
        }
        case STAGE_FSYNC:
            if (req->direct_slot >= 0) {
                io_uring_prep_fsync(sqe, req->direct_slot, req->fsync_flags);
                sqe->flags |= IOSQE_FIXED_FILE;
            } else {
                io_uring_prep_fsync(sqe, req->fd, req->fsync_flags);
            }
            break;
        case STAGE_CLOSE:
            io_uring_prep_close(sqe, req->fd);
            break;
        case STAGE_CLOSE_DIRECT:
            io_uring_prep_close_direct(sqe, static_cast<unsigned>(req->direct_slot));
            break;
        case STAGE_UNLINK:
            io_uring_prep_unlinkat(sqe, AT_FDCWD, req->path.c_str(), 0);
            break;
        case STAGE_RMDIR:
            io_uring_prep_unlinkat(sqe, AT_FDCWD, req->path.c_str(), AT_REMOVEDIR);
            break;
        case STAGE_MKDIR:
            io_uring_prep_mkdirat(sqe, AT_FDCWD, req->path.c_str(), req->mode);
            break;
        case STAGE_RENAME:
            io_uring_prep_renameat(sqe, AT_FDCWD, req->path.c_str(), AT_FDCWD, req->dest_path.c_str(), 0);
            break;
        case STAGE_SYMLINK:
            io_uring_prep_symlinkat(sqe, req->path.c_str(), AT_FDCWD, req->dest_path.c_str());
            break;
        case STAGE_LINK:
            io_uring_prep_linkat(sqe, AT_FDCWD, req->path.c_str(), AT_FDCWD, req->dest_path.c_str(), 0);
            break;
    }
}

static void PrepSqeForRequest(RingContext* ctx, struct io_uring_sqe* sqe, IORequest* req) {
    PrepSqeBody(sqe, req, req->stage);
    io_uring_sqe_set_data(sqe, req);
    ctx->unsubmitted_sqes++;
    ctx->in_flight_sqes++;
    ctx->stats.total_sqes_prepared++;
}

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
        io_uring_sqe_set_data(out_sqes[i], req);
    }

    req->direct_slot = slot;
    req->is_linked_chain = true;
    req->pending_linked_cqes = num_sqes;
    req->linked_stage_index = 0;
    req->open_succeeded = false;
    req->needs_retry = false;
    req->close_canceled = false;

    io_uring_prep_openat_direct(
        out_sqes[0], AT_FDCWD, req->path.c_str(), open_flags & ~O_CLOEXEC, open_mode, static_cast<unsigned>(slot)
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
    CommitLinkedSqes(req->ctx, needed);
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
    CommitLinkedSqes(req->ctx, 3);
    return LinkSchedResult::Scheduled;
}

// Unified Optimization #1 + #2:
// - When optimistic_read_size > 0: links OPENAT_DIRECT(slot) -> READ(slot, optimistic_read_size) in a single submission.
// - When optimistic_read_size == 0: links OPENAT_DIRECT(slot) -> STATX(path) in Pair 1, then READ(slot) -> CLOSE_DIRECT(slot) in Pair 2.
static LinkSchedResult TryScheduleLinkedReadPair1(IORequest* req) {
    RingContext* ctx = req->ctx;
    if (!ctx->direct_slots.supported) {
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
    req->needs_retry = false;
    req->close_canceled = false;

    struct io_uring_sqe* sqe0 = io_uring_get_sqe(&ctx->ring);
    io_uring_prep_openat_direct(sqe0, AT_FDCWD, req->path.c_str(), req->open_flags & ~O_CLOEXEC, req->mode, static_cast<unsigned>(slot));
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
    CommitLinkedSqes(ctx, 3);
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

static LinkSchedResult TryScheduleLinkedReadBatchAt(IORequest* req) {
    RingContext* ctx = req->ctx;
    if (!ctx->direct_slots.supported || req->batch_slices.empty() || req->batch_slices.size() > 30) {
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
    for (size_t i = 0; i < req->batch_slices.size(); ++i) {
        if (req->batch_slices[i].buffer == nullptr) {
            size_t alloc_sz = req->batch_slices[i].size > 0 ? req->batch_slices[i].size : 1;
            req->batch_slices[i].buffer = static_cast<char*>(std::malloc(alloc_sz));
            if (!req->batch_slices[i].buffer) {
                for (size_t j = 0; j < i; ++j) {
                    std::free(req->batch_slices[j].buffer);
                    req->batch_slices[j].buffer = nullptr;
                }
                ctx->direct_slots.Free(slot);
                req->saved_errno = ENOMEM;
                req->failed_syscall = "read";
                return LinkSchedResult::FatalOom;
            }
        }
    }
    struct io_uring_sqe* sqes[32];
    InitLinkedChainSqes(req, needed, slot, req->open_flags, req->mode, sqes);
    for (size_t i = 0; i < req->batch_slices.size(); ++i) {
        unsigned int chunk = req->batch_slices[i].size > 0 ? static_cast<unsigned int>(req->batch_slices[i].size) : 1;
        io_uring_prep_read(sqes[1 + i], req->direct_slot, req->batch_slices[i].buffer, chunk, req->batch_slices[i].file_offset);
        sqes[1 + i]->flags |= IOSQE_FIXED_FILE | IOSQE_IO_HARDLINK;
    }
    CommitLinkedSqes(ctx, needed);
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
    CommitLinkedSqes(req->ctx, needed);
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

static void OnPrepareFlush(uv_prepare_t* handle) {
    RingContext* ctx = static_cast<RingContext*>(handle->data);
    if (!ctx || ctx->shutting_down) return;
    ctx->creds_checked_this_tick = false;
    DrainPendingQueue(ctx);
    FlushSubmissions(ctx);
    if (ctx->pending_queue.empty() && ctx->pending_pair2_queue.empty() && ctx->unsubmitted_sqes == 0) {
        DisarmPrepareHookIfNeeded(ctx);
    }
}

static void OnCheckFlush(uv_check_t* handle) {
    RingContext* ctx = static_cast<RingContext*>(handle->data);
    if (!ctx || ctx->shutting_down) return;
    ctx->creds_checked_this_tick = false;
    DrainPendingQueue(ctx);
    FlushSubmissions(ctx);
    if (ctx->pending_queue.empty() && ctx->pending_pair2_queue.empty() && ctx->unsubmitted_sqes == 0) {
        DisarmPrepareHookIfNeeded(ctx);
    }
}

#endif // URING_FS_INTERNAL_SCHEDULER_HPP

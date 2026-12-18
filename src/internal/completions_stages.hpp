#ifndef URING_FS_INTERNAL_COMPLETIONS_STAGES_HPP
#define URING_FS_INTERNAL_COMPLETIONS_STAGES_HPP

#include "completions_copy.hpp"

static inline void HandleStageOpenDirect(
    IORequest* req,
    int res,
    std::vector<IORequest*>& finished_requests
) {
    if (res < 0) {
        req->saved_errno = -res;
        req->failed_syscall = "open";
        req->ctx->direct_slots.Free(req->direct_slot);
        req->direct_slot = -1;
        finished_requests.push_back(req);
        return;
    }
    req->open_succeeded = true;
    if (req->op == OP_WRITE_FILE) {
        req->stage = (req->offset >= req->size)
            ? (req->flush_after_write ? STAGE_FSYNC : STAGE_CLOSE_DIRECT)
            : STAGE_WRITE;
        ScheduleStage(req);
    } else {
        req->owns_descriptor = false;
        finished_requests.push_back(req);
    }
}

static inline void TransitionWriteToNextStage(IORequest* req, RequestStage next_stage) {
    if (req->op == OP_COPY_FILE) {
        req->fd = req->dest_fd;
        req->dest_fd = -1;
    }
    req->stage = next_stage;
    ScheduleStage(req);
}

static inline void HandleStageWrite(
    IORequest* req,
    int res,
    std::vector<IORequest*>& finished_requests
) {
    RequestStage close_stage = (req->direct_slot >= 0) ? STAGE_CLOSE_DIRECT : STAGE_CLOSE;
    if (res < 0) {
        if (-res == EINTR || -res == EAGAIN) {
            ScheduleStage(req);
            return;
        }
        req->saved_errno = -res;
        req->failed_syscall = (req->op == OP_COPY_FILE) ? "copyfile" : "write";
        if (req->op == OP_FH_WRITE) {
            finished_requests.push_back(req);
        } else {
            TransitionWriteToNextStage(req, close_stage);
        }
        return;
    }
    if (req->op == OP_FH_WRITE) {
        req->size = static_cast<size_t>(res);
        finished_requests.push_back(req);
        return;
    }
    if (res == 0 && req->size > 0) {
        req->saved_errno = EIO;
        req->failed_syscall = (req->op == OP_COPY_FILE) ? "copyfile" : "write";
        TransitionWriteToNextStage(req, close_stage);
        return;
    }
    if (req->size > 0) {
        req->offset += static_cast<size_t>(res);
    }
    if (req->offset < req->size) {
        ScheduleStage(req);
    } else {
        TransitionWriteToNextStage(req, req->flush_after_write ? STAGE_FSYNC : close_stage);
    }
}

static inline void HandleStageVectoredOrHint(
    IORequest* req,
    int res,
    std::vector<IORequest*>& finished_requests
) {
    bool is_fh = (req->op == OP_FH_READV || req->op == OP_FH_WRITEV ||
                  req->op == OP_FH_FALLOCATE || req->op == OP_FH_FADVISE);
    if (res < 0) {
        if (-res == EINTR || -res == EAGAIN) {
            ScheduleStage(req);
            return;
        }
        req->saved_errno = -res;
        req->failed_syscall = (req->stage == STAGE_READV) ? "readv"
            : (req->stage == STAGE_WRITEV) ? "writev"
            : (req->stage == STAGE_FALLOCATE) ? "fallocate" : "fadvise";
        if (is_fh) {
            finished_requests.push_back(req);
        } else {
            req->stage = (req->direct_slot >= 0) ? STAGE_CLOSE_DIRECT : STAGE_CLOSE;
            ScheduleStage(req);
        }
        return;
    }
    if (req->stage == STAGE_READV || req->stage == STAGE_WRITEV) {
        req->size = static_cast<size_t>(res);
    }
    if (is_fh) {
        finished_requests.push_back(req);
    } else {
        req->stage = (req->stage == STAGE_WRITEV && req->flush_after_write)
            ? STAGE_FSYNC
            : ((req->direct_slot >= 0) ? STAGE_CLOSE_DIRECT : STAGE_CLOSE);
        ScheduleStage(req);
    }
}

static inline void HandleStageFtruncate(
    IORequest* req,
    int res,
    std::vector<IORequest*>& finished_requests
) {
    if (res < 0) {
        if (-res == EINTR || -res == EAGAIN) {
            ScheduleStage(req);
            return;
        }
        int err = -res;
        if ((err == ENOSYS || err == EINVAL || err == EBADF || err == EACCES) &&
            req->fd >= 0 &&
            req->ctx && req->ctx->shard_pool && req->ctx->shard_pool->IsReady()) {
            auto job = std::make_unique<ShardedBatchJob>(req->env, req->deferred, BatchPosixPayload{});
            auto& pp = job->posix_payload();
            pp.op = PosixOffloadOp::Ftruncate;
            pp.syscall_name = "ftruncate";
            pp.fd = req->fd;
            pp.len = static_cast<int64_t>(req->file_offset);
            job->active_req_weight = 1;
            req->ctx->active_requests += 1;
            req->ctx->shard_pool->SubmitSingleShard(
                job.release(),
                static_cast<uint32_t>(req->fd) % SHARD_COUNT
            );
            req->delegated_to_shard = true;
            finished_requests.push_back(req);
            return;
        }
        req->saved_errno = err;
        req->failed_syscall = "ftruncate";
    }
    finished_requests.push_back(req);
}

static inline void HandleStageFsync(
    IORequest* req,
    int res,
    std::vector<IORequest*>& finished_requests
) {
    if (res < 0 && req->saved_errno == 0) {
        req->saved_errno = -res;
        req->failed_syscall = (req->fsync_flags & IORING_FSYNC_DATASYNC) ? "fdatasync" : "fsync";
    }
    if (req->op == OP_FH_FSYNC) {
        finished_requests.push_back(req);
    } else {
        req->stage = (req->direct_slot >= 0) ? STAGE_CLOSE_DIRECT : STAGE_CLOSE;
        ScheduleStage(req);
    }
}

static inline void HandleStageClose(
    IORequest* req,
    int res,
    std::vector<IORequest*>& finished_requests
) {
    if (res < 0 && req->saved_errno == 0) {
        req->saved_errno = -res;
        req->failed_syscall = "close";
    }
    if (res == -ECANCELED) {
        if (req->stage == STAGE_CLOSE_DIRECT && req->direct_slot >= 0) {
            EnqueueAsyncCloseDirect(req->ctx, req->direct_slot);
            req->direct_slot = -1;
        } else if (req->fd >= 0) {
            EnqueueAsyncClose(req->ctx, req->fd);
            req->fd = -1;
        }
    } else if (req->stage == STAGE_CLOSE_DIRECT) {
        req->ctx->direct_slots.Free(req->direct_slot);
        req->direct_slot = -1;
    } else {
        req->fd = -1;
    }
    finished_requests.push_back(req);
}

static inline void HandleStageSimpleMeta(
    IORequest* req,
    int res,
    std::vector<IORequest*>& finished_requests
) {
    if (res < 0) {
        req->saved_errno = -res;
        req->failed_syscall = (req->stage == STAGE_UNLINK) ? "unlink"
            : (req->stage == STAGE_RMDIR) ? "rmdir"
            : (req->stage == STAGE_MKDIR) ? "mkdir"
            : (req->stage == STAGE_RENAME) ? "rename"
            : (req->stage == STAGE_SYMLINK) ? "symlink" : "link";
    }
    finished_requests.push_back(req);
}

static inline void HandleStageOpenDirFd(
    IORequest* req,
    int res,
    std::vector<IORequest*>& finished_requests
) {
    if (res < 0) {
        req->saved_errno = -res;
        req->failed_syscall = "open";
        req->path = req->dir_path;
        finished_requests.push_back(req);
        return;
    }
    req->dir_fd = res;
    req->owns_dir_fd = true;
    req->stage = STAGE_OPEN;
    ScheduleStage(req);
}

static inline void HandleUnlinkedStage(
    IORequest* req,
    int res,
    std::vector<IORequest*>& finished_requests
) {
    if (req->cancel_requested && req->stage != STAGE_CLOSE && req->stage != STAGE_CLOSE_DIRECT) {
        if (req->stage == STAGE_OPEN && res >= 0) {
            req->fd = res;
        } else if (req->stage == STAGE_OPEN_DIRECT && res >= 0) {
            req->open_succeeded = true;
        } else if (req->stage == STAGE_OPEN_DIRFD && res >= 0) {
            req->dir_fd = res;
            req->owns_dir_fd = true;
        } else if (req->stage == STAGE_OPEN_DEST && res >= 0) {
            req->dest_fd = res;
        }
        CloseCopyPipes(req);
        if (req->dest_fd >= 0) {
            EnqueueAsyncClose(req->ctx, req->dest_fd);
            req->dest_fd = -1;
        }
        req->saved_errno = ECANCELED;
        req->failed_syscall = "cancel";
        if (req->owns_descriptor && req->direct_slot >= 0) {
            req->stage = STAGE_CLOSE_DIRECT;
            ScheduleStage(req);
        } else if (req->owns_descriptor && req->fd >= 0) {
            req->stage = STAGE_CLOSE;
            ScheduleStage(req);
        } else {
            finished_requests.push_back(req);
        }
        return;
    }

    switch (req->stage) {
        case STAGE_OPEN_DIRFD:        HandleStageOpenDirFd(req, res, finished_requests); break;
        case STAGE_OPEN_DIRECT:       HandleStageOpenDirect(req, res, finished_requests); break;
        case STAGE_OPEN:              HandleUnlinkedOpen(req, res, finished_requests); break;
        case STAGE_STATX:             HandleUnlinkedStatx(req, res, finished_requests); break;
        case STAGE_OPEN_DEST:         HandleStageOpenDest(req, res, finished_requests); break;
        case STAGE_COPY_SPLICE_IN:    HandleStageCopySpliceIn(req, res, finished_requests); break;
        case STAGE_COPY_SPLICE_OUT:   HandleStageCopySpliceOut(req, res, finished_requests); break;
        case STAGE_READ_DIRECT_PAIR2: break;
        case STAGE_READ:              HandleUnlinkedRead(req, res, finished_requests); break;
        case STAGE_WRITE:             HandleStageWrite(req, res, finished_requests); break;
        case STAGE_READV:
        case STAGE_WRITEV:
        case STAGE_FALLOCATE:
        case STAGE_FADVISE:           HandleStageVectoredOrHint(req, res, finished_requests); break;
        case STAGE_FTRUNCATE:         HandleStageFtruncate(req, res, finished_requests); break;
        case STAGE_FSYNC:             HandleStageFsync(req, res, finished_requests); break;
        case STAGE_CLOSE:
        case STAGE_CLOSE_DIRECT:      HandleStageClose(req, res, finished_requests); break;
        case STAGE_UNLINK:
        case STAGE_RMDIR:
        case STAGE_MKDIR:
        case STAGE_RENAME:
        case STAGE_SYMLINK:
        case STAGE_LINK:              HandleStageSimpleMeta(req, res, finished_requests); break;
    }
}

#endif // URING_FS_INTERNAL_COMPLETIONS_STAGES_HPP

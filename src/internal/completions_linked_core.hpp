#ifndef URING_FS_INTERNAL_COMPLETIONS_LINKED_CORE_HPP
#define URING_FS_INTERNAL_COMPLETIONS_LINKED_CORE_HPP

#include "scheduler.hpp"

static inline void FinishLinkedWithSlot(IORequest* req, std::vector<IORequest*>& finished_requests) {
    req->ctx->direct_slots.Free(req->direct_slot);
    req->direct_slot = -1;
    finished_requests.push_back(req);
}

static inline void RetryLinkedViaUnlinkedOpen(IORequest* req) {
    if (req->direct_slot >= 0) {
        if (req->close_canceled) {
            EnqueueAsyncCloseDirect(req->ctx, req->direct_slot);
        } else {
            req->ctx->direct_slots.Free(req->direct_slot);
        }
        req->direct_slot = -1;
    }
    req->skip_linked = true;
    req->stage = STAGE_OPEN;
    ScheduleStage(req);
}

static inline void FinalizeLinkedChain(
    IORequest* req,
    std::vector<IORequest*>& finished_requests
) {
    if (!req->open_succeeded) {
        FinishLinkedWithSlot(req, finished_requests);
    } else if (req->close_canceled) {
        req->stage = STAGE_CLOSE_DIRECT;
        ScheduleStage(req);
    } else {
        FinishLinkedWithSlot(req, finished_requests);
    }
}

static inline void RecordLinkedOpenResult(IORequest* req, int res) {
    if (res < 0) {
        req->saved_errno = -res;
        req->failed_syscall = "open";
    } else {
        req->open_succeeded = true;
    }
}

static inline void RecordLinkedCloseResult(IORequest* req, int res) {
    if (res < 0) {
        if (-res == ECANCELED) {
            req->close_canceled = true;
        } else if (req->saved_errno == 0) {
            req->saved_errno = -res;
            req->failed_syscall = "close";
        }
    }
}

static inline void ClassifyLinkedMiddleError(IORequest* req, int res, const char* syscall) {
    if (req->saved_errno != 0) return;
    if (-res == ECANCELED || -res == EINTR || -res == EAGAIN) {
        req->needs_retry = true;
    } else {
        req->saved_errno = -res;
        req->failed_syscall = syscall;
    }
}

static inline void HandleLinkedWriteFile(
    IORequest* req,
    int cqe_idx,
    int res,
    std::vector<IORequest*>& finished_requests
) {
    int close_idx = (req->size == 0)
        ? (req->flush_after_write ? 2 : 1)
        : (req->flush_after_write ? 3 : 2);

    if (cqe_idx == 0) {
        RecordLinkedOpenResult(req, res);
    } else if (req->size > 0 && cqe_idx == 1) {
        if (res < 0) {
            ClassifyLinkedMiddleError(req, res, "write");
        } else if (res == 0) {
            if (req->saved_errno == 0) {
                req->saved_errno = EIO;
                req->failed_syscall = "write";
            }
        } else {
            req->offset += static_cast<size_t>(res);
        }
    } else if (req->flush_after_write && cqe_idx == close_idx - 1) {
        if (res < 0) {
            ClassifyLinkedMiddleError(
                req,
                res,
                (req->fsync_flags & IORING_FSYNC_DATASYNC) ? "fdatasync" : "fsync"
            );
        }
    } else if (cqe_idx == close_idx) {
        RecordLinkedCloseResult(req, res);
    }

    if (req->pending_linked_cqes > 0) return;

    req->is_linked_chain = false;
    if (req->open_succeeded && req->saved_errno == 0 && (req->needs_retry || req->offset < req->size)) {
        req->needs_retry = false;
        if (req->close_canceled) {
            req->stage = (req->offset >= req->size)
                ? (req->flush_after_write ? STAGE_FSYNC : STAGE_CLOSE_DIRECT)
                : STAGE_WRITE;
            ScheduleStage(req);
        } else {
            req->open_flags = O_WRONLY | (req->open_flags & (O_APPEND | O_SYNC | O_DSYNC));
            int next_slot = req->ctx->direct_slots.supported ? req->ctx->direct_slots.Allocate(false) : -1;
            if (next_slot >= 0) {
                req->ctx->direct_slots.Free(req->direct_slot);
                req->direct_slot = next_slot;
                req->skip_linked = true;
                req->stage = STAGE_OPEN_DIRECT;
                ScheduleStage(req);
            } else {
                RetryLinkedViaUnlinkedOpen(req);
            }
        }
        return;
    }
    FinalizeLinkedChain(req, finished_requests);
}

static inline void HandleLinkedSimpleOp(
    IORequest* req,
    int cqe_idx,
    int res,
    std::vector<IORequest*>& finished_requests
) {
    int close_idx = (req->op == OP_WRITEV && req->flush_after_write) ? 3 : 2;

    if (cqe_idx == 0) {
        RecordLinkedOpenResult(req, res);
    } else if (cqe_idx == 1) {
        if (res < 0) {
            const char* syscall = "io_uring";
            switch (req->op) {
                case OP_FSYNC:
                    syscall = (req->fsync_flags & IORING_FSYNC_DATASYNC) ? "fdatasync" : "fsync";
                    break;
                case OP_READV:
                    syscall = "readv";
                    break;
                case OP_WRITEV:
                    syscall = "writev";
                    break;
                case OP_FALLOCATE:
                    syscall = "fallocate";
                    break;
                case OP_FADVISE:
                    syscall = "fadvise";
                    break;
                default:
                    break;
            }
            ClassifyLinkedMiddleError(req, res, syscall);
        } else if (req->op == OP_READV || req->op == OP_WRITEV) {
            req->size = static_cast<size_t>(res);
            if (req->op == OP_WRITEV) {
                req->writev_completed = true;
            }
        }
    } else if (req->op == OP_WRITEV && req->flush_after_write && cqe_idx == 2) {
        if (res < 0) {
            ClassifyLinkedMiddleError(
                req,
                res,
                (req->fsync_flags & IORING_FSYNC_DATASYNC) ? "fdatasync" : "fsync"
            );
        }
    } else if (cqe_idx == close_idx) {
        RecordLinkedCloseResult(req, res);
    }

    if (req->pending_linked_cqes > 0) return;

    req->is_linked_chain = false;
    if (req->open_succeeded && req->saved_errno == 0 && req->needs_retry) {
        req->needs_retry = false;
        if (req->op == OP_WRITEV) {
            req->open_flags &= ~(O_CREAT | O_EXCL | O_TRUNC);
        }
        RetryLinkedViaUnlinkedOpen(req);
        return;
    }
    FinalizeLinkedChain(req, finished_requests);
}

#endif // URING_FS_INTERNAL_COMPLETIONS_LINKED_CORE_HPP

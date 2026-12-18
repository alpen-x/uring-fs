#ifndef URING_FS_INTERNAL_COMPLETIONS_LINKED_READ_HPP
#define URING_FS_INTERNAL_COMPLETIONS_LINKED_READ_HPP

#include "completions_linked_core.hpp"

static inline void HandleLinkedReadAt(
    IORequest* req,
    int cqe_idx,
    int res,
    std::vector<IORequest*>& finished_requests
) {
    if (cqe_idx == 0) {
        RecordLinkedOpenResult(req, res);
    } else if (cqe_idx == 1) {
        if (res < 0) {
            ClassifyLinkedMiddleError(req, res, "read");
        } else if (req->size > 0) {
            req->offset += static_cast<size_t>(res);
        }
    } else if (cqe_idx == 2) {
        RecordLinkedCloseResult(req, res);
    }

    if (req->pending_linked_cqes > 0) return;

    req->is_linked_chain = false;
    bool short_read_cont = (req->offset > 0 && req->offset < req->size &&
                            (req->offset == MAX_IO_CHUNK || req->continue_short_read));
    if (req->open_succeeded && req->saved_errno == 0 && (req->needs_retry || short_read_cont)) {
        req->needs_retry = false;
        req->continue_short_read = false;
        if (req->close_canceled) {
            req->stage = STAGE_READ;
            ScheduleStage(req);
        } else {
            RetryLinkedViaUnlinkedOpen(req);
        }
        return;
    }
    if (req->open_succeeded && req->saved_errno == 0) {
        req->size = req->offset;
    }
    FinalizeLinkedChain(req, finished_requests);
}

static inline void ReleaseOptimisticBuffer(IORequest* req) noexcept {
    if (req->buffer) {
        req->ctx->optimistic_pool.Release(req->buffer, req->buffer_capacity, req->ctx->default_optimistic_read_size);
        req->buffer = nullptr;
        req->buffer_capacity = 0;
    }
}

static inline void FinishWithAsyncCloseDirect(IORequest* req, std::vector<IORequest*>& finished_requests) {
    EnqueueAsyncCloseDirect(req->ctx, req->direct_slot);
    req->direct_slot = -1;
    finished_requests.push_back(req);
}

static inline void HandleLinkedOptimisticRead(
    IORequest* req,
    int cqe_idx,
    int res,
    std::vector<IORequest*>& finished_requests
) {
    if (cqe_idx == 0) {
        RecordLinkedOpenResult(req, res);
    } else if (cqe_idx == 1) {
        if (res < 0) {
            ClassifyLinkedMiddleError(req, res, "read");
        } else {
            req->offset = static_cast<size_t>(res);
        }
    }

    if (req->pending_linked_cqes > 0) return;

    req->is_linked_chain = false;
    req->optimistic_read = false;

    if (!req->open_succeeded) {
        FinishLinkedWithSlot(req, finished_requests);
        return;
    }
    if (req->saved_errno != 0) {
        FinishWithAsyncCloseDirect(req, finished_requests);
        return;
    }
    if (req->needs_retry) {
        req->needs_retry = false;
        req->close_canceled = true; // No CLOSE_DIRECT SQE in optimistic Pair 1; async-close the open slot
        ReleaseOptimisticBuffer(req);
        req->size = 0;
        req->offset = 0;
        RetryLinkedViaUnlinkedOpen(req);
        return;
    }
    if (req->offset < req->optimistic_read_size) {
        req->size = req->offset;
        FinishWithAsyncCloseDirect(req, finished_requests);
        return;
    }
    if (req->use_openat2) {
        ReleaseOptimisticBuffer(req);
        req->close_canceled = true;
        req->optimistic_read_size = 0;
        req->size = 0;
        req->offset = 0;
        RetryLinkedViaUnlinkedOpen(req);
        return;
    }
    req->stage = STAGE_STATX;
    ScheduleStage(req);
}

static inline void HandleLinkedReadFileOpenStat(
    IORequest* req,
    int cqe_idx,
    int res,
    std::vector<IORequest*>& finished_requests
) {
    if (cqe_idx == 0) {
        RecordLinkedOpenResult(req, res);
    } else if (cqe_idx == 1 && res < 0) {
        ClassifyLinkedMiddleError(req, res, "stat");
    }

    if (req->pending_linked_cqes > 0) return;

    req->is_linked_chain = false;
    if (req->open_succeeded && req->saved_errno == 0 && req->needs_retry) {
        req->needs_retry = false;
        if (req->direct_slot >= 0) {
            EnqueueAsyncCloseDirect(req->ctx, req->direct_slot);
            req->direct_slot = -1;
        }
        RetryLinkedViaUnlinkedOpen(req);
        return;
    }
    if (!req->open_succeeded || req->saved_errno != 0) {
        if (req->open_succeeded) {
            EnqueueAsyncCloseDirect(req->ctx, req->direct_slot);
        } else {
            req->ctx->direct_slots.Free(req->direct_slot);
        }
        req->direct_slot = -1;
        finished_requests.push_back(req);
        return;
    }
    if (S_ISDIR(req->stx.stx_mode)) {
        req->saved_errno = EISDIR;
        req->failed_syscall = "read";
        FinishWithAsyncCloseDirect(req, finished_requests);
        return;
    }
    if (req->stx.stx_size == 0) {
        req->size = 0;
        FinishWithAsyncCloseDirect(req, finished_requests);
        return;
    }
    req->size = static_cast<size_t>(req->stx.stx_size);
    req->buffer = static_cast<char*>(std::malloc(req->size));
    if (!req->buffer) {
        req->saved_errno = ENOMEM;
        req->failed_syscall = "read";
        FinishWithAsyncCloseDirect(req, finished_requests);
        return;
    }
    req->buffer_capacity = req->size;
    req->offset = 0;
    req->stage = STAGE_READ_DIRECT_PAIR2;
    ScheduleStage(req);
}

static inline void HandleLinkedReadFile(
    IORequest* req,
    int cqe_idx,
    int res,
    std::vector<IORequest*>& finished_requests
) {
    if (req->optimistic_read) {
        HandleLinkedOptimisticRead(req, cqe_idx, res, finished_requests);
        return;
    }
    if (req->stage == STAGE_OPEN) {
        HandleLinkedReadFileOpenStat(req, cqe_idx, res, finished_requests);
        return;
    }

    // Pair 2: 0: read(remainder), 1: close_direct
    if (cqe_idx == 0) {
        if (res < 0) {
            ClassifyLinkedMiddleError(req, res, "read");
        } else if (res == 0) {
            req->size = req->offset;
        } else {
            req->offset += static_cast<size_t>(res);
        }
    } else if (cqe_idx == 1) {
        RecordLinkedCloseResult(req, res);
    }

    if (req->pending_linked_cqes > 0) return;

    req->is_linked_chain = false;
    if (req->saved_errno == 0 && (req->needs_retry || req->offset < req->size)) {
        req->needs_retry = false;
        if (req->close_canceled) {
            req->stage = STAGE_READ_DIRECT_PAIR2;
            ScheduleStage(req);
        } else {
            RetryLinkedViaUnlinkedOpen(req);
        }
        return;
    }
    if (req->saved_errno == 0) {
        req->size = req->offset;
    }
    FinalizeLinkedChain(req, finished_requests);
}

static inline void HandleLinkedBatchAt(
    IORequest* req,
    int cqe_idx,
    int res,
    std::vector<IORequest*>& finished_requests
) {
    if (cqe_idx == 0) {
        RecordLinkedOpenResult(req, res);
    } else if (cqe_idx <= static_cast<int>(req->batch_slices.size())) {
        size_t slice_idx = static_cast<size_t>(cqe_idx - 1);
        if (res < 0) {
            ClassifyLinkedMiddleError(req, res, "read");
        } else {
            auto& s = req->batch_slices[slice_idx];
            s.bytes_read = (s.size == 0) ? 0 : static_cast<size_t>(res);
            if (s.size > 0 && s.bytes_read == MAX_IO_CHUNK && s.bytes_read < s.size) {
                req->needs_retry = true;
            }
        }
    } else {
        RecordLinkedCloseResult(req, res);
    }

    if (req->pending_linked_cqes > 0) return;

    req->is_linked_chain = false;
    if (req->open_succeeded && req->saved_errno == 0 && req->needs_retry) {
        req->needs_retry = false;
        for (auto& s : req->batch_slices) {
            if (s.buffer) {
                std::free(s.buffer);
                s.buffer = nullptr;
            }
            s.bytes_read = 0;
        }
        RetryLinkedViaUnlinkedOpen(req);
        return;
    }
    FinalizeLinkedChain(req, finished_requests);
}

static inline void HandleLinkedCqe(
    IORequest* req,
    int res,
    std::vector<IORequest*>& finished_requests
) {
    int cqe_idx = req->linked_stage_index++;
    req->pending_linked_cqes--;

    if (req->cancel_requested) {
        if (cqe_idx == 0 && res >= 0 && req->stage == STAGE_OPEN) {
            req->open_succeeded = true;
        }
        if (req->pending_linked_cqes > 0) {
            return;
        }
        bool has_close_sqe = !(req->op == OP_READ_FILE && req->stage == STAGE_OPEN);
        bool close_succeeded = has_close_sqe && (res >= 0);
        req->is_linked_chain = false;
        req->saved_errno = ECANCELED;
        req->failed_syscall = "cancel";
        if (req->direct_slot >= 0) {
            if (req->open_succeeded && !close_succeeded) {
                EnqueueAsyncCloseDirect(req->ctx, req->direct_slot);
            } else {
                req->ctx->direct_slots.Free(req->direct_slot);
            }
            req->direct_slot = -1;
        }
        finished_requests.push_back(req);
        return;
    }

    switch (req->op) {
        case OP_WRITE_FILE:
            HandleLinkedWriteFile(req, cqe_idx, res, finished_requests);
            break;
        case OP_READ_AT:
        case OP_READ_VIEW:
            HandleLinkedReadAt(req, cqe_idx, res, finished_requests);
            break;
        case OP_READ_FILE:
            HandleLinkedReadFile(req, cqe_idx, res, finished_requests);
            break;
        case OP_READ_BATCH_AT:
            HandleLinkedBatchAt(req, cqe_idx, res, finished_requests);
            break;
        default:
            HandleLinkedSimpleOp(req, cqe_idx, res, finished_requests);
            break;
    }
}

#endif // URING_FS_INTERNAL_COMPLETIONS_LINKED_READ_HPP

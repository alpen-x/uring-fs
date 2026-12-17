#ifndef URING_FS_INTERNAL_COMPLETIONS_UNLINKED_READ_HPP
#define URING_FS_INTERNAL_COMPLETIONS_UNLINKED_READ_HPP

#include "ring_state.hpp"

static inline void CloseRequestDescriptor(IORequest* req) {
    if (req->direct_slot >= 0) {
        EnqueueAsyncCloseDirect(req->ctx, req->direct_slot);
        req->direct_slot = -1;
    } else if (req->fd >= 0) {
        EnqueueAsyncClose(req->ctx, req->fd);
        req->fd = -1;
    }
}

static inline void FailAndCloseCopy(
    IORequest* req,
    int err,
    std::vector<IORequest*>& finished_requests
) {
    req->saved_errno = err;
    req->failed_syscall = "copyfile";
    CloseCopyPipes(req);
    EnqueueAsyncClose(req->ctx, req->fd);
    EnqueueAsyncClose(req->ctx, req->dest_fd);
    req->fd = -1;
    req->dest_fd = -1;
    finished_requests.push_back(req);
}

static inline bool AdvanceBatchSlice(IORequest* req) {
    auto& s = req->batch_slices[req->current_slice_idx];
    size_t alloc_sz = s.size > 0 ? s.size : 1;
    s.buffer = static_cast<char*>(std::malloc(alloc_sz));
    if (!s.buffer) {
        req->saved_errno = ENOMEM;
        req->failed_syscall = "read";
        CloseRequestDescriptor(req);
        req->buffer = nullptr;
        return false;
    }
    req->buffer = s.buffer;
    req->buffer_capacity = alloc_sz;
    req->buffer_is_external = true;
    req->size = s.size;
    req->offset = 0;
    req->file_offset = s.file_offset;
    req->stage = STAGE_READ;
    ScheduleStage(req);
    return true;
}

static inline void HandleUnlinkedOpen(
    IORequest* req,
    int res,
    std::vector<IORequest*>& finished_requests
) {
    if (res < 0) {
        req->saved_errno = -res;
        req->failed_syscall = (req->op == OP_COPY_FILE) ? "copyfile" : "open";
        finished_requests.push_back(req);
        return;
    }
    req->fd = res;
    switch (req->op) {
        case OP_READ_FILE:
            if (req->buffer != nullptr && req->size > req->offset) {
                req->stage = STAGE_READ;
                ScheduleStage(req);
            } else if (req->optimistic_read_size > 0) {
                req->buffer = req->ctx->optimistic_pool.Acquire(req->optimistic_read_size, req->ctx->default_optimistic_read_size);
                if (!req->buffer) {
                    req->saved_errno = ENOMEM;
                    req->failed_syscall = "read";
                    CloseRequestDescriptor(req);
                    finished_requests.push_back(req);
                } else {
                    req->buffer_capacity = req->optimistic_read_size;
                    req->size = req->optimistic_read_size;
                    req->offset = 0;
                    req->optimistic_read = true;
                    req->stage = STAGE_READ;
                    ScheduleStage(req);
                }
            } else {
                req->stage = STAGE_STATX;
                ScheduleStage(req);
            }
            break;
        case OP_COPY_FILE:
            req->stage = STAGE_STATX;
            ScheduleStage(req);
            break;
        case OP_FSYNC:
            req->stage = STAGE_FSYNC;
            ScheduleStage(req);
            break;
        case OP_READ_AT:
            if (req->buffer == nullptr) {
                if (!AllocateReadBuffer(req)) {
                    req->saved_errno = ENOMEM;
                    req->failed_syscall = "read";
                    CloseRequestDescriptor(req);
                    finished_requests.push_back(req);
                    return;
                }
                req->offset = 0;
            }
            req->stage = STAGE_READ;
            ScheduleStage(req);
            break;
        case OP_WRITE_FILE:
            req->stage = (req->offset >= req->size)
                ? (req->flush_after_write ? STAGE_FSYNC : STAGE_CLOSE)
                : STAGE_WRITE;
            ScheduleStage(req);
            break;
        case OP_FH_OPEN:
            if (req->ctx->direct_slots.supported && req->ctx->direct_slots.FreeCount() > MAX_HANDLE_DIRECT_SLOTS) {
                int slot = req->ctx->direct_slots.Allocate(true);
                if (slot >= 0) {
                    int uret = io_uring_register_files_update(&req->ctx->ring, static_cast<unsigned>(slot), &req->fd, 1);
                    if (uret == 1) {
                        req->direct_slot = slot;
                    } else {
                        req->ctx->direct_slots.Free(slot);
                    }
                }
            }
            req->owns_descriptor = false;
            finished_requests.push_back(req);
            break;
        case OP_READ_BATCH_AT:
            if (req->batch_slices.empty()) {
                CloseRequestDescriptor(req);
                finished_requests.push_back(req);
            } else {
                req->current_slice_idx = 0;
                if (!AdvanceBatchSlice(req)) {
                    finished_requests.push_back(req);
                }
            }
            break;
        case OP_READV:
            req->stage = STAGE_READV;
            ScheduleStage(req);
            break;
        case OP_WRITEV:
            req->stage = (req->writev_completed && req->flush_after_write) ? STAGE_FSYNC : STAGE_WRITEV;
            ScheduleStage(req);
            break;
        case OP_FALLOCATE:
            req->stage = STAGE_FALLOCATE;
            ScheduleStage(req);
            break;
        case OP_FADVISE:
            req->stage = STAGE_FADVISE;
            ScheduleStage(req);
            break;
        case OP_STAT:
        case OP_LSTAT:
            req->stage = STAGE_STATX;
            ScheduleStage(req);
            break;
        default:
            break;
    }
}

static inline void HandleUnlinkedStatx(
    IORequest* req,
    int res,
    std::vector<IORequest*>& finished_requests
) {
    if (req->op == OP_STAT || req->op == OP_LSTAT || req->op == OP_FH_STAT) {
        if (res < 0) {
            req->saved_errno = -res;
            req->failed_syscall = (req->op == OP_LSTAT) ? "lstat"
                : (req->op == OP_FH_STAT) ? "fstat" : "stat";
        }
        if ((req->op == OP_STAT || req->op == OP_LSTAT) && req->fd >= 0) {
            CloseRequestDescriptor(req);
        }
        finished_requests.push_back(req);
        return;
    }
    if (req->op == OP_ACCESS) {
        if (res < 0) {
            req->saved_errno = -res;
            req->failed_syscall = "access";
        } else if (!CheckAccessPermissions(req->stx, req->access_mode, req->ctx->ring_euid, req->ctx->ring_egid)) {
            req->saved_errno = EACCES;
            req->failed_syscall = "access";
        }
        finished_requests.push_back(req);
        return;
    }
    if (req->op == OP_COPY_FILE) {
        if (res < 0) {
            req->saved_errno = -res;
            req->failed_syscall = "copyfile";
            CloseRequestDescriptor(req);
            finished_requests.push_back(req);
        } else if (S_ISDIR(req->stx.stx_mode)) {
            req->saved_errno = EISDIR;
            req->failed_syscall = "copyfile";
            CloseRequestDescriptor(req);
            finished_requests.push_back(req);
        } else {
            req->size = static_cast<size_t>(req->stx.stx_size);
            req->mode = req->stx.stx_mode & 0777;
            req->stage = STAGE_OPEN_DEST;
            ScheduleStage(req);
        }
        return;
    }

    // OP_READ_FILE statx completion (either after optimistic read overflow or classic fallback)
    if (res < 0) {
        req->saved_errno = -res;
        req->failed_syscall = "fstat";
        CloseRequestDescriptor(req);
        finished_requests.push_back(req);
    } else if (S_ISDIR(req->stx.stx_mode)) {
        req->saved_errno = EISDIR;
        req->failed_syscall = "read";
        CloseRequestDescriptor(req);
        finished_requests.push_back(req);
    } else if (req->buffer != nullptr && req->offset > 0) {
        size_t total_size = static_cast<size_t>(req->stx.stx_size);
        if (total_size <= req->offset) {
            req->size = req->offset;
            CloseRequestDescriptor(req);
            finished_requests.push_back(req);
        } else {
            char* new_buf = static_cast<char*>(std::realloc(req->buffer, total_size));
            if (!new_buf) {
                req->saved_errno = ENOMEM;
                req->failed_syscall = "read";
                CloseRequestDescriptor(req);
                finished_requests.push_back(req);
            } else {
                req->buffer = new_buf;
                req->buffer_capacity = total_size;
                req->size = total_size;
                req->stage = (req->direct_slot >= 0) ? STAGE_READ_DIRECT_PAIR2 : STAGE_READ;
                ScheduleStage(req);
            }
        }
    } else {
        req->size = static_cast<size_t>(req->stx.stx_size);
        if (req->size == 0) {
            CloseRequestDescriptor(req);
            finished_requests.push_back(req);
        } else {
            req->buffer = static_cast<char*>(std::malloc(req->size));
            if (!req->buffer) {
                req->saved_errno = ENOMEM;
                req->failed_syscall = "read";
                CloseRequestDescriptor(req);
                finished_requests.push_back(req);
            } else {
                req->buffer_capacity = req->size;
                req->offset = 0;
                req->stage = STAGE_READ;
                ScheduleStage(req);
            }
        }
    }
}

static inline void HandleUnlinkedRead(
    IORequest* req,
    int res,
    std::vector<IORequest*>& finished_requests
) {
    if (res < 0) {
        if (-res == EINTR || -res == EAGAIN) {
            ScheduleStage(req);
            return;
        }
        req->saved_errno = -res;
        req->failed_syscall = (req->op == OP_COPY_FILE) ? "copyfile" : "read";
        if (req->op != OP_FH_READ && req->op != OP_FH_READ_AT) {
            CloseRequestDescriptor(req);
        }
        if (req->dest_fd >= 0) {
            EnqueueAsyncClose(req->ctx, req->dest_fd);
            req->dest_fd = -1;
        }
        finished_requests.push_back(req);
        return;
    }

    if (req->op == OP_FH_READ) {
        req->size = static_cast<size_t>(res);
        finished_requests.push_back(req);
        return;
    }
    if (req->op == OP_FH_READ_AT) {
        if (req->size == 0) {
            finished_requests.push_back(req);
            return;
        }
        if (res > 0) {
            req->offset += static_cast<size_t>(res);
            if (req->offset > req->size) req->offset = req->size;
            if (req->offset < req->size &&
                (static_cast<size_t>(res) == MAX_IO_CHUNK || req->continue_short_read)) {
                req->continue_short_read = false;
                ScheduleStage(req);
                return;
            }
        }
        req->size = req->offset;
        finished_requests.push_back(req);
        return;
    }
    if (req->op == OP_READ_BATCH_AT) {
        if (res > 0 && req->size > 0) {
            req->offset += static_cast<size_t>(res);
            if (req->offset > req->size) req->offset = req->size;
        }
        if (res > 0 && req->offset < req->size) {
            ScheduleStage(req);
            return;
        }
        req->batch_slices[req->current_slice_idx].bytes_read = req->size > 0 ? req->offset : 0;
        req->current_slice_idx++;
        if (req->current_slice_idx < req->batch_slices.size()) {
            if (!AdvanceBatchSlice(req)) {
                finished_requests.push_back(req);
            }
        } else {
            CloseRequestDescriptor(req);
            req->buffer = nullptr;
            finished_requests.push_back(req);
        }
        return;
    }
    if (req->optimistic_read) {
        req->offset += static_cast<size_t>(res);
        if (static_cast<size_t>(res) < req->optimistic_read_size) {
            req->size = req->offset;
            req->optimistic_read = false;
            CloseRequestDescriptor(req);
            finished_requests.push_back(req);
        } else {
            req->optimistic_read = false;
            req->stage = STAGE_STATX;
            ScheduleStage(req);
        }
        return;
    }

    bool eof = (res == 0);
    if (!eof && req->size > 0) {
        req->offset += static_cast<size_t>(res);
    }
    if (!eof && req->offset < req->size) {
        ScheduleStage(req);
        return;
    }
    if (eof) {
        req->size = req->offset;
    }
    CloseRequestDescriptor(req);
    if (req->op == OP_COPY_FILE) {
        req->write_ptr = req->buffer;
        req->offset = 0;
        req->stage = STAGE_WRITE;
        ScheduleStage(req);
    } else {
        finished_requests.push_back(req);
    }
}

#endif // URING_FS_INTERNAL_COMPLETIONS_UNLINKED_READ_HPP

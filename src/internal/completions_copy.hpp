#ifndef URING_FS_INTERNAL_COMPLETIONS_COPY_HPP
#define URING_FS_INTERNAL_COMPLETIONS_COPY_HPP

#include <sys/ioctl.h>
#include <linux/fs.h>
#ifndef FICLONE
#define FICLONE _IOW(0x94, 9, int)
#endif
#include "completions_unlinked_read.hpp"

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

static inline void ScheduleCopyReadFallback(
    IORequest* req,
    std::vector<IORequest*>& finished_requests
) {
    req->buffer = static_cast<char*>(std::malloc(req->size));
    if (!req->buffer) {
        FailAndCloseCopy(req, ENOMEM, finished_requests);
        return;
    }
    req->buffer_capacity = req->size;
    req->offset = 0;
    req->stage = STAGE_READ;
    ScheduleStage(req);
}

static inline void FinishCopyToClose(IORequest* req) {
    CloseCopyPipes(req);
    EnqueueAsyncClose(req->ctx, req->fd);
    req->fd = req->dest_fd;
    req->dest_fd = -1;
    req->stage = STAGE_CLOSE;
    ScheduleStage(req);
}

static inline void HandleStageOpenDest(
    IORequest* req,
    int res,
    std::vector<IORequest*>& finished_requests
) {
    if (res < 0) {
        req->saved_errno = -res;
        req->failed_syscall = "copyfile";
        CloseRequestDescriptor(req);
        finished_requests.push_back(req);
        return;
    }
    req->dest_fd = res;
    if (req->size == 0) {
        EnqueueAsyncClose(req->ctx, req->fd);
        req->fd = req->dest_fd;
        req->dest_fd = -1;
        req->stage = STAGE_CLOSE;
        ScheduleStage(req);
        return;
    }
    if ((req->copy_flags & (2 | 4)) != 0) {
        int clone_ret = ioctl(req->dest_fd, FICLONE, req->fd);
        if (clone_ret == 0) {
            FinishCopyToClose(req);
            return;
        }
        if ((req->copy_flags & 4) != 0) {
            int clone_err = errno;
            (void)unlink(req->dest_path.c_str());
            FailAndCloseCopy(req, clone_err, finished_requests);
            return;
        }
    }
    if (pipe2(req->pipefd, O_CLOEXEC) == 0) {
        if (req->size > 65536) {
            (void)fcntl(req->pipefd[1], F_SETPIPE_SZ, MAX_SPLICE_CHUNK);
        }
        req->offset = 0;
        req->write_offset = 0;
        req->splice_in_pipe = 0;
        req->stage = STAGE_COPY_SPLICE_IN;
        ScheduleStage(req);
    } else {
        ScheduleCopyReadFallback(req, finished_requests);
    }
}

static inline void HandleStageCopySpliceIn(
    IORequest* req,
    int res,
    std::vector<IORequest*>& finished_requests
) {
    if (res < 0) {
        if (-res == EINTR || -res == EAGAIN) {
            ScheduleStage(req);
        } else if ((-res == EINVAL || -res == ENOSYS) && req->offset == 0) {
            CloseCopyPipes(req);
            ScheduleCopyReadFallback(req, finished_requests);
        } else {
            FailAndCloseCopy(req, -res, finished_requests);
        }
        return;
    }
    if (res == 0) {
        FinishCopyToClose(req);
        return;
    }
    req->offset += static_cast<size_t>(res);
    req->splice_in_pipe = static_cast<size_t>(res);
    req->stage = STAGE_COPY_SPLICE_OUT;
    ScheduleStage(req);
}

static inline void HandleStageCopySpliceOut(
    IORequest* req,
    int res,
    std::vector<IORequest*>& finished_requests
) {
    if (res <= 0) {
        if (res < 0 && (-res == EINTR || -res == EAGAIN)) {
            ScheduleStage(req);
        } else {
            FailAndCloseCopy(req, (res < 0) ? -res : EIO, finished_requests);
        }
        return;
    }
    req->write_offset += static_cast<size_t>(res);
    req->splice_in_pipe -= static_cast<size_t>(res);
    if (req->splice_in_pipe > 0) {
        ScheduleStage(req);
    } else if (req->write_offset < req->size) {
        req->stage = STAGE_COPY_SPLICE_IN;
        ScheduleStage(req);
    } else {
        FinishCopyToClose(req);
    }
}

#endif // URING_FS_INTERNAL_COMPLETIONS_COPY_HPP

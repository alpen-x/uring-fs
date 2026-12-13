#ifndef URING_FS_INTERNAL_SQE_PREP_HPP
#define URING_FS_INTERNAL_SQE_PREP_HPP

#include "ring_state.hpp"

static void PrepSqeBody(struct io_uring_sqe* sqe, IORequest* req, RequestStage stage) {
    switch (stage) {
        case STAGE_OPEN_DIRFD:
            io_uring_prep_openat(sqe, AT_FDCWD, req->dir_path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC, 0);
            break;
        case STAGE_OPEN:
            if (req->use_openat2) {
                PopulateOpenHow(&req->open_how_buf, req->open_flags, req->mode, req->resolve_flags, false);
                io_uring_prep_openat2(sqe, req->dir_fd, req->path.c_str(), &req->open_how_buf);
            } else {
                io_uring_prep_openat(sqe, AT_FDCWD, req->path.c_str(), req->open_flags | O_CLOEXEC, req->mode);
            }
            break;
        case STAGE_OPEN_DIRECT: {
            if (req->use_openat2) {
                PopulateOpenHow(&req->open_how_buf, req->open_flags, req->mode, req->resolve_flags, true);
                io_uring_prep_openat2_direct(sqe, req->dir_fd, req->path.c_str(), &req->open_how_buf, static_cast<unsigned>(req->direct_slot));
            } else {
                int open_flags = req->open_flags & ~O_CLOEXEC;
                io_uring_prep_openat_direct(sqe, AT_FDCWD, req->path.c_str(), open_flags, req->mode, static_cast<unsigned>(req->direct_slot));
            }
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
            if ((req->op == OP_STAT || req->op == OP_LSTAT) && req->fd >= 0) {
                io_uring_prep_statx(sqe, req->fd, "", AT_EMPTY_PATH, STATX_BASIC_STATS | STATX_BTIME, &req->stx);
            } else if (req->op == OP_STAT) {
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

#endif // URING_FS_INTERNAL_SQE_PREP_HPP

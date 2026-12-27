#ifndef URING_FS_INTERNAL_IO_REQUEST_BUILDER_HPP
#define URING_FS_INTERNAL_IO_REQUEST_BUILDER_HPP

#include <memory>
#include "napi_parse.hpp"
#include "ring_loop.hpp"

static inline Napi::Value EnqueueRequestOnMainRing(RingContext* ctx, IORequest* req) {
    Napi::Promise promise = req->deferred.Promise();
    ctx->active_requests++;
    ctx->stats.total_requests++;
    ctx->last_cancel_token = req->cancel_token;
    RefEventLoopIfNeeded(ctx);
    ScheduleStage(req);
    return promise;
}

static inline void TryBindOpportunisticFixedRead(RingContext* ctx, Napi::Env env, IORequest* req) {
    if (!ctx || !ctx->ring_supported || req->size == 0 ||
        req->size > ctx->fixed_buffers.fixed_read_max_bytes) {
        return;
    }
    if (ctx->fixed_buffers.mode == FixedBuffersMode::Eager && !ctx->fixed_buffers.registered) {
        ctx->fixed_buffers.EnsureRegistered(&ctx->ring, env);
    }
    if (ctx->fixed_buffers.registered &&
        ctx->fixed_buffers.Acquire(&req->fixed_slot, &req->fixed_lease_id)) {
        req->buffer = ctx->fixed_buffers.SlotPtr(req->fixed_slot);
        req->buffer_capacity = FIXED_BUFFER_SLOT_SIZE;
        req->buffer_is_external = true;
    }
}

static inline bool TryBindOpportunisticFixedWrite(
    RingContext* ctx,
    Napi::Env env,
    IORequest* req,
    const char* src_ptr,
    size_t len
) {
    if (ctx && ctx->ring_supported && len > 0 && len <= ctx->fixed_buffers.fixed_write_max_bytes) {
        if (ctx->fixed_buffers.mode == FixedBuffersMode::Eager && !ctx->fixed_buffers.registered) {
            ctx->fixed_buffers.EnsureRegistered(&ctx->ring, env);
        }
        if (ctx->fixed_buffers.registered &&
            ctx->fixed_buffers.Acquire(&req->fixed_slot, &req->fixed_lease_id)) {
            char* dst = ctx->fixed_buffers.SlotPtr(req->fixed_slot);
            std::memcpy(dst, src_ptr, len);
            req->buffer = dst;
            req->buffer_capacity = FIXED_BUFFER_SLOT_SIZE;
            req->buffer_is_external = true;
            req->owns_fixed_lease = true;
            req->write_ptr = dst;
            req->size = len;
            return true;
        }
    }
    return false;
}

static inline bool BindHandleRwBuffer(
    Napi::Env env,
    IORequest* req,
    const char* targetData,
    size_t rawOffset,
    size_t ioLen,
    bool isWrite,
    Napi::Value bufVal
) {
    if (isWrite && ioLen > 0 &&
        TryBindOpportunisticFixedWrite(req->ctx, env, req, targetData + rawOffset, ioLen)) {
        return true;
    }
    char* staged = nullptr;
    if (ioLen > 0) {
        staged = AllocStagingBuffer(ioLen, (req->open_flags & O_DIRECT) != 0);
        if (!staged) {
            Napi::Error err = Napi::Error::New(env, "Out of memory staging handle I/O buffer");
            err.Set("code", Napi::String::New(env, "ENOMEM"));
            err.Set("errno", Napi::Number::New(env, -ENOMEM));
            err.ThrowAsJavaScriptException();
            return false;
        }
        if (isWrite) {
            std::memcpy(staged, targetData + rawOffset, ioLen);
        }
    }
    req->buffer = staged;
    req->buffer_capacity = ioLen;
    req->buffer_is_external = false;
    if (isWrite) {
        req->write_ptr = (ioLen > 0) ? staged : "";
    } else {
        req->target_view_offset = rawOffset;
        req->write_buf_ref.Reset(bufVal.As<Napi::Object>(), 1);
    }
    return true;
}

class IORequestBuilder {
public:
    static IORequestBuilder ForPath(
        RingContext* ctx,
        Napi::Env env,
        OperationType op,
        RequestStage stage,
        std::string path
    ) {
        return IORequestBuilder(ctx, env, op, stage, std::move(path));
    }

    static IORequestBuilder ForBeneath(
        RingContext* ctx,
        Napi::Env env,
        OperationType op,
        int dir_fd,
        std::string dir_path,
        std::string rel_path,
        uint64_t resolve_flags
    ) {
        RequestStage init_stage = (dir_fd >= 0) ? STAGE_OPEN : STAGE_OPEN_DIRFD;
        IORequestBuilder b(ctx, env, op, init_stage, std::move(rel_path));
        b.req_->dir_fd = dir_fd;
        b.req_->dir_path = std::move(dir_path);
        b.req_->use_openat2 = true;
        b.req_->resolve_flags = EnforceResolveConfinement(resolve_flags);
        return b;
    }

    static IORequestBuilder ForHandle(
        RingContext* ctx,
        Napi::Env env,
        OperationType op,
        RequestStage stage,
        int fd,
        int direct_slot,
        int saved_errno = 0,
        const char* failed_syscall = nullptr
    ) {
        IORequestBuilder b(ctx, env, op, stage, "");
        b.req_->fd = fd;
        b.req_->direct_slot = direct_slot;
        b.req_->owns_descriptor = false;
        b.req_->saved_errno = saved_errno;
        b.req_->failed_syscall = failed_syscall;
        return b;
    }

    IORequestBuilder& WithOpen(int flags, mode_t mode = 0666, bool flush = false) {
        req_->open_flags = flags;
        req_->mode = mode;
        req_->flush_after_write = flush;
        return *this;
    }

    IORequestBuilder& WithMode(mode_t mode) {
        req_->mode = mode;
        return *this;
    }

    IORequestBuilder& WithSkipLinked(bool skip = true) {
        req_->skip_linked = skip;
        return *this;
    }

    IORequestBuilder& WithOptimisticReadSize(size_t opt_size) {
        req_->optimistic_read_size = opt_size;
        return *this;
    }

    IORequestBuilder& WithDestPath(std::string dest, int copy_flags = 0) {
        req_->dest_path = std::move(dest);
        req_->copy_flags = copy_flags;
        return *this;
    }

    IORequestBuilder& WithRange(uint64_t file_offset, size_t size) {
        req_->file_offset = file_offset;
        req_->size = size;
        req_->offset = 0;
        return *this;
    }

    IORequestBuilder& WithFsyncFlags(unsigned int flags) {
        req_->fsync_flags = flags;
        return *this;
    }

    IORequestBuilder& WithAccessMode(int mode) {
        req_->access_mode = mode;
        return *this;
    }

    IORequestBuilder& WithFallocate(int mode, uint64_t offset, size_t size) {
        req_->falloc_mode = mode;
        req_->file_offset = offset;
        req_->size = size;
        return *this;
    }

    IORequestBuilder& WithFadvise(int advice, uint64_t offset, size_t size) {
        req_->fadvise_advice = advice;
        req_->file_offset = offset;
        req_->size = size;
        return *this;
    }

    IORequestBuilder& WithFixedLease(int slot, uint32_t lease_id, char* ptr) {
        req_->fixed_slot = slot;
        req_->fixed_lease_id = lease_id;
        req_->buffer = ptr;
        req_->buffer_capacity = FIXED_BUFFER_SLOT_SIZE;
        req_->buffer_is_external = true;
        return *this;
    }

    IORequestBuilder& WithExternalBuffer(char* ptr, size_t cap, bool write_ptr_too = false) {
        req_->buffer = ptr;
        req_->buffer_capacity = cap;
        req_->buffer_is_external = true;
        if (write_ptr_too) {
            req_->write_ptr = ptr;
        }
        return *this;
    }

    IORequestBuilder& WithOpportunisticFixedRead() {
        TryBindOpportunisticFixedRead(req_->ctx, req_->env, req_.get());
        return *this;
    }

    IORequestBuilder& WithBatchSlices(std::vector<BatchSlice>&& slices) {
        req_->batch_slices = std::move(slices);
        return *this;
    }

    bool BindWritePayload(Napi::Value data_val) {
        if (data_val.IsString()) {
            req_->write_str_holder = data_val.As<Napi::String>().Utf8Value();
            req_->write_ptr = req_->write_str_holder.data();
            req_->size = req_->write_str_holder.size();
            return true;
        }
        char* view_ptr = nullptr;
        size_t view_len = 0;
        if (!ExtractArrayBufferView(data_val, &view_ptr, &view_len)) {
            ThrowDetachedViewError(req_->env);
            return false;
        }
        if (view_len > 0) {
            if (TryBindOpportunisticFixedWrite(req_->ctx, req_->env, req_.get(), view_ptr, view_len)) {
                return true;
            }
            char* staged = AllocStagingBuffer(view_len, (req_->open_flags & O_DIRECT) != 0);
            if (!staged) {
                Napi::Error err = Napi::Error::New(req_->env, "Out of memory staging write buffer");
                err.Set("code", Napi::String::New(req_->env, "ENOMEM"));
                err.Set("errno", Napi::Number::New(req_->env, -ENOMEM));
                err.ThrowAsJavaScriptException();
                return false;
            }
            std::memcpy(staged, view_ptr, view_len);
            req_->buffer = staged;
            req_->buffer_capacity = view_len;
            req_->buffer_is_external = false;
            req_->write_ptr = staged;
        } else {
            req_->write_ptr = "";
        }
        req_->size = view_len;
        return true;
    }

    bool BindIovecs(const Napi::Array& bufs_arr, bool is_write) {
        return PopulateIovecs(req_->env, bufs_arr, req_.get(), is_write);
    }

    IORequest* Get() noexcept { return req_.get(); }
    IORequest* Release() noexcept { return req_.release(); }

    Napi::Value DispatchPath() {
        Napi::Promise promise = req_->deferred.Promise();
        RingContext* ctx = req_->ctx;
        if (!ctx || !EnsureCredentialsSafe(ctx)) {
            req_->deferred.Reject(CreateErrnoError(req_->env, EPERM, "io_uring", req_->path, req_->dest_path));
            req_.reset();
            return promise;
        }
        return EnqueueRequestOnMainRing(ctx, req_.release());
    }

    Napi::Value DispatchHandle() {
        Napi::Promise promise = req_->deferred.Promise();
        RingContext* ctx = req_->ctx;
        if (!ctx || !ctx->ring_supported) {
            req_->deferred.Reject(CreateErrnoError(req_->env, EPERM, "io_uring", req_->path));
            req_.reset();
            return promise;
        }
        if (req_->saved_errno != 0) {
            req_->deferred.Reject(CreateErrnoError(
                req_->env,
                req_->saved_errno,
                req_->failed_syscall ? req_->failed_syscall : "filehandle",
                req_->path
            ));
            req_.reset();
            return promise;
        }
        return EnqueueRequestOnMainRing(ctx, req_.release());
    }

private:
    IORequestBuilder(RingContext* ctx, Napi::Env env, OperationType op, RequestStage stage, std::string path)
        : req_(std::make_unique<IORequest>(ctx, env, op, stage, std::move(path))) {}

    std::unique_ptr<IORequest> req_;
};

#endif // URING_FS_INTERNAL_IO_REQUEST_BUILDER_HPP

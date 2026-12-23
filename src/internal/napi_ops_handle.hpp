#ifndef URING_FS_INTERNAL_NAPI_OPS_HANDLE_HPP
#define URING_FS_INTERNAL_NAPI_OPS_HANDLE_HPP

#include "napi_ops_path.hpp"

struct HandleTarget {
    int fd = -1;
    int direct_slot = -1;
    int saved_errno = 0;
    const char* failed_syscall = nullptr;
};

static inline bool ParseHandleTarget(
    const Napi::CallbackInfo& info,
    int min_args,
    const char* err_msg,
    HandleTarget* out
) {
    Napi::Env env = info.Env();
    if (static_cast<int>(info.Length()) < min_args || !info[0].IsNumber() || !info[1].IsNumber()) {
        Napi::TypeError::New(env, err_msg).ThrowAsJavaScriptException();
        return false;
    }
    out->fd = info[0].As<Napi::Number>().Int32Value();
    out->direct_slot = info[1].As<Napi::Number>().Int32Value();
    RingContext* ctx = GetContext(env);
    out->saved_errno = 0;
    out->failed_syscall = nullptr;
    if (!ctx || !ctx->ring_supported) {
        out->saved_errno = EPERM;
        out->failed_syscall = "io_uring";
    } else if (out->direct_slot >= 0 && !ctx->direct_slots.IsValidHandleSlot(out->direct_slot)) {
        out->saved_errno = EBADF;
        out->failed_syscall = "filehandle";
    }
    return true;
}

static inline Napi::Value RejectHandleError(Napi::Env env, int err, const char* syscall) {
    Napi::Promise::Deferred d = Napi::Promise::Deferred::New(env);
    d.Reject(CreateErrnoError(env, err, syscall ? syscall : "filehandle", ""));
    return d.Promise();
}

static inline IORequestBuilder BuildHandle(
    RingContext* ctx,
    Napi::Env env,
    OperationType op,
    RequestStage stage,
    const HandleTarget& t
) {
    return IORequestBuilder::ForHandle(ctx, env, op, stage, t.fd, t.direct_slot, t.saved_errno, t.failed_syscall);
}

static Napi::Value OpenHandleUring(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    auto filePath = ParsePathArg(info, 0);
    if (!filePath) return env.Null();
    int openFlags = (info.Length() >= 2 && info[1].IsNumber()) ? info[1].As<Napi::Number>().Int32Value() : O_RDONLY;
    mode_t mode = (info.Length() >= 3 && info[2].IsNumber()) ? static_cast<mode_t>(info[2].As<Napi::Number>().Uint32Value()) : 0666;
    RingContext* ctx = GetContext(env);
    if (!EnsureCredentialsSafe(ctx)) {
        Napi::Promise::Deferred d = Napi::Promise::Deferred::New(env);
        d.Reject(CreateErrnoError(env, EPERM, "io_uring", *filePath));
        return d.Promise();
    }
    return IORequestBuilder::ForPath(ctx, env, OP_FH_OPEN, STAGE_OPEN, std::move(*filePath))
        .WithOpen(openFlags, mode)
        .DispatchHandle();
}

static inline Napi::Value SubmitFhRw(
    const Napi::CallbackInfo& info,
    OperationType op,
    RequestStage stage,
    const char* type_err_msg,
    const char* range_err_msg,
    int open_flags
) {
    Napi::Env env = info.Env();
    if (info.Length() < 5 || !info[0].IsNumber() || !info[1].IsNumber() ||
        !info[3].IsNumber() || !info[4].IsNumber()) {
        Napi::TypeError::New(env, type_err_msg).ThrowAsJavaScriptException();
        return env.Null();
    }
    char* targetData = nullptr;
    size_t targetBufLen = 0;
    if (!ExtractArrayBufferView(info[2], &targetData, &targetBufLen)) {
        if (info[2].IsBuffer() || info[2].IsTypedArray() || info[2].IsDataView()) {
            ThrowDetachedViewError(env);
        } else {
            Napi::TypeError::New(env, type_err_msg).ThrowAsJavaScriptException();
        }
        return env.Null();
    }
    int64_t rawOffset = 0;
    int64_t rawLen = 0;
    if (!ParseSafeInt64Arg(env, info[3], "offset", &rawOffset) ||
        !ParseSafeInt64Arg(env, info[4], "length", &rawLen)) {
        return env.Null();
    }
    if (static_cast<size_t>(rawOffset) > targetBufLen ||
        static_cast<size_t>(rawLen) > targetBufLen - static_cast<size_t>(rawOffset)) {
        Napi::RangeError::New(env, range_err_msg).ThrowAsJavaScriptException();
        return env.Null();
    }
    HandleTarget target;
    ParseHandleTarget(info, 5, "", &target);
    int64_t position = -1;
    if (info.Length() >= 6 && info[5].IsNumber()) {
        if (!ParseSafeInt64Arg(env, info[5], "position", &position, false)) {
            return env.Null();
        }
    }
    uint64_t file_off = (position >= 0) ? static_cast<uint64_t>(position) : static_cast<uint64_t>(-1);
    size_t io_len = static_cast<size_t>(rawLen);
    char* staged = nullptr;
    if (io_len > 0) {
        staged = static_cast<char*>(std::malloc(io_len));
        if (!staged) {
            Napi::Error err = Napi::Error::New(env, "Out of memory staging handle I/O buffer");
            err.Set("code", Napi::String::New(env, "ENOMEM"));
            err.Set("errno", Napi::Number::New(env, -ENOMEM));
            err.ThrowAsJavaScriptException();
            return env.Null();
        }
        if (op == OP_FH_WRITE) {
            std::memcpy(staged, targetData + static_cast<size_t>(rawOffset), io_len);
        }
    }

    auto builder = BuildHandle(GetContext(env), env, op, stage, target);
    builder.WithRange(file_off, io_len).WithOpen(open_flags, 0666);
    IORequest* req = builder.Get();
    req->buffer = staged;
    req->buffer_capacity = io_len;
    req->buffer_is_external = false;
    if (op == OP_FH_WRITE) {
        req->write_ptr = (io_len > 0) ? staged : "";
    } else {
        req->target_view_offset = static_cast<size_t>(rawOffset);
        req->write_buf_ref.Reset(info[2].As<Napi::Object>(), 1);
    }
    return builder.DispatchHandle();
}

static Napi::Value FhReadUring(const Napi::CallbackInfo& info) {
    return SubmitFhRw(
        info, OP_FH_READ, STAGE_READ,
        "Expected arguments: (fd: number, directSlot: number, buffer: Buffer | ArrayBufferView, offset: number, length: number, position?: number)",
        "offset + length is out of range for target buffer", 0
    );
}

static Napi::Value FhWriteUring(const Napi::CallbackInfo& info) {
    int openFlags = (info.Length() >= 7 && info[6].IsNumber()) ? info[6].As<Napi::Number>().Int32Value() : 0;
    return SubmitFhRw(
        info, OP_FH_WRITE, STAGE_WRITE,
        "Expected arguments: (fd: number, directSlot: number, buffer: Buffer | ArrayBufferView, offset: number, length: number, position?: number, openFlags?: number)",
        "offset + length is out of range for data buffer", openFlags
    );
}

static Napi::Value FhReadAtUring(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    const char* err_msg = "Expected arguments: (fd: number, directSlot: number, offset: number, length: number)";
    if (info.Length() < 4 || !info[2].IsNumber() || !info[3].IsNumber()) {
        Napi::TypeError::New(env, err_msg).ThrowAsJavaScriptException();
        return env.Null();
    }
    HandleTarget target;
    if (!ParseHandleTarget(info, 4, err_msg, &target)) return env.Null();
    if (target.saved_errno != 0) return RejectHandleError(env, target.saved_errno, target.failed_syscall);

    int64_t offset = info[2].As<Napi::Number>().Int64Value();
    int64_t length = info[3].As<Napi::Number>().Int64Value();
    if (length < 0) length = 0;

    RingContext* ctx = GetContext(env);
    auto builder = BuildHandle(ctx, env, OP_FH_READ_AT, STAGE_READ, target);
    builder.WithRange(offset >= 0 ? static_cast<uint64_t>(offset) : 0, static_cast<size_t>(length))
        .WithOpportunisticFixedRead();
    if (!builder.Get()->buffer && !AllocateReadBuffer(builder.Get())) {
        Napi::Error::New(env, "Failed to allocate read buffer").ThrowAsJavaScriptException();
        return env.Null();
    }
    return builder.DispatchHandle();
}

static Napi::Value FhReadViewAtUring(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    const char* err_msg = "Expected arguments: (fd: number, directSlot: number, offset: number, length: number)";
    if (info.Length() < 4 || !info[2].IsNumber() || !info[3].IsNumber()) {
        Napi::TypeError::New(env, err_msg).ThrowAsJavaScriptException();
        return env.Null();
    }
    HandleTarget target;
    if (!ParseHandleTarget(info, 4, err_msg, &target)) return env.Null();
    int64_t offset = 0;
    int64_t length = 0;
    if (!ParseSafeInt64Arg(env, info[2], "offset", &offset) ||
        !ParseSafeInt64Arg(env, info[3], "length", &length)) {
        return env.Null();
    }
    if (static_cast<uint64_t>(length) > FIXED_BUFFER_SLOT_SIZE) {
        Napi::RangeError::New(env, "offset must be >= 0 and length must be between 0 and 65536").ThrowAsJavaScriptException();
        return env.Null();
    }
    if (target.saved_errno != 0) return RejectHandleError(env, target.saved_errno, target.failed_syscall);
    if (length == 0) return ResolveEmptyViewLease(env);

    RingContext* ctx = GetContext(env);
    if (!ctx || !EnsureCredentialsSafe(ctx)) return env.Null();
    ctx->fixed_buffers.EnsureRegistered(&ctx->ring, env);
    int fixed_slot = -1;
    uint32_t lease_id = 0;
    if (!ctx->fixed_buffers.Acquire(&fixed_slot, &lease_id)) return env.Null();

    return BuildHandle(ctx, env, OP_FH_READ_VIEW_AT, STAGE_READ, target)
        .WithRange(static_cast<uint64_t>(offset), static_cast<size_t>(length))
        .WithFixedLease(fixed_slot, lease_id, ctx->fixed_buffers.SlotPtr(fixed_slot))
        .DispatchHandle();
}

static inline Napi::Value SubmitHandleVectoredOp(
    const Napi::CallbackInfo& info,
    const char* err_msg,
    OperationType op,
    RequestStage stage,
    int open_flags
) {
    Napi::Env env = info.Env();
    if (info.Length() < 3 || !info[2].IsArray()) {
        Napi::TypeError::New(env, err_msg).ThrowAsJavaScriptException();
        return env.Null();
    }
    HandleTarget target;
    if (!ParseHandleTarget(info, 3, err_msg, &target)) return env.Null();
    if (target.saved_errno != 0) return RejectHandleError(env, target.saved_errno, target.failed_syscall);

    Napi::Array bufs = info[2].As<Napi::Array>();
    if (bufs.Length() == 0) {
        Napi::Promise::Deferred def = Napi::Promise::Deferred::New(env);
        def.Resolve(Napi::Number::New(env, 0));
        return def.Promise();
    }
    int64_t position = (info.Length() >= 4 && info[3].IsNumber()) ? info[3].As<Napi::Number>().Int64Value() : -1;
    uint64_t off = (position >= 0) ? static_cast<uint64_t>(position) : static_cast<uint64_t>(-1);

    auto builder = BuildHandle(GetContext(env), env, op, stage, target);
    builder.WithOpen(open_flags, 0666).WithRange(off, 0);
    if (!builder.BindIovecs(bufs, op == OP_FH_WRITEV)) return env.Undefined();
    return builder.DispatchHandle();
}

static Napi::Value FhReadvUring(const Napi::CallbackInfo& info) {
    return SubmitHandleVectoredOp(
        info, "Expected arguments: (fd: number, directSlot: number, buffers: Buffer[], position?: number)",
        OP_FH_READV, STAGE_READV, 0
    );
}

static Napi::Value FhWritevUring(const Napi::CallbackInfo& info) {
    int openFlags = (info.Length() >= 5 && info[4].IsNumber()) ? info[4].As<Napi::Number>().Int32Value() : 0;
    return SubmitHandleVectoredOp(
        info, "Expected arguments: (fd: number, directSlot: number, buffers: Buffer[], position?: number, openFlags?: number)",
        OP_FH_WRITEV, STAGE_WRITEV, openFlags
    );
}

static Napi::Value FhSyncUring(const Napi::CallbackInfo& info) {
    HandleTarget target;
    if (!ParseHandleTarget(info, 2, "Expected arguments: (fd: number, directSlot: number, datasyncOnly?: boolean)", &target)) {
        return info.Env().Null();
    }
    bool datasyncOnly = (info.Length() >= 3 && info[2].IsBoolean() && info[2].As<Napi::Boolean>().Value());
    return BuildHandle(GetContext(info.Env()), info.Env(), OP_FH_FSYNC, STAGE_FSYNC, target)
        .WithFsyncFlags(datasyncOnly ? IORING_FSYNC_DATASYNC : 0)
        .DispatchHandle();
}

template <typename ConfigureFn>
static inline Napi::Value SubmitHandleRangeOp(
    const Napi::CallbackInfo& info,
    const char* err_msg,
    OperationType op,
    RequestStage stage,
    ConfigureFn&& configure_fn
) {
    Napi::Env env = info.Env();
    if (info.Length() < 5 || !info[2].IsNumber() || !info[3].IsNumber() || !info[4].IsNumber()) {
        Napi::TypeError::New(env, err_msg).ThrowAsJavaScriptException();
        return env.Null();
    }
    HandleTarget target;
    if (!ParseHandleTarget(info, 5, err_msg, &target)) return env.Null();
    auto builder = BuildHandle(GetContext(env), env, op, stage, target);
    configure_fn(builder);
    return builder.DispatchHandle();
}

static Napi::Value FhFallocateUring(const Napi::CallbackInfo& info) {
    return SubmitHandleRangeOp(
        info, "Expected arguments: (fd: number, directSlot: number, mode: number, offset: number, length: number)",
        OP_FH_FALLOCATE, STAGE_FALLOCATE, [&](IORequestBuilder& b) {
            int mode = info[2].As<Napi::Number>().Int32Value();
            int64_t offset = info[3].As<Napi::Number>().Int64Value();
            int64_t length = info[4].As<Napi::Number>().Int64Value();
            b.WithFallocate(mode, offset >= 0 ? static_cast<uint64_t>(offset) : 0, length >= 0 ? static_cast<size_t>(length) : 0);
        }
    );
}

static Napi::Value FhFadviseUring(const Napi::CallbackInfo& info) {
    return SubmitHandleRangeOp(
        info, "Expected arguments: (fd: number, directSlot: number, offset: number, length: number, advice: number)",
        OP_FH_FADVISE, STAGE_FADVISE, [&](IORequestBuilder& b) {
            int64_t offset = info[2].As<Napi::Number>().Int64Value();
            int64_t length = info[3].As<Napi::Number>().Int64Value();
            int advice = info[4].As<Napi::Number>().Int32Value();
            b.WithFadvise(advice, offset >= 0 ? static_cast<uint64_t>(offset) : 0, length >= 0 ? static_cast<size_t>(length) : 0);
        }
    );
}

static Napi::Value FhStatUring(const Napi::CallbackInfo& info) {
    HandleTarget target;
    if (!ParseHandleTarget(info, 2, "Expected arguments: (fd: number, directSlot: number)", &target)) {
        return info.Env().Null();
    }
    if (target.saved_errno == 0 && target.fd < 0) {
        target.saved_errno = EBADF;
        target.failed_syscall = "fstat";
    }
    return BuildHandle(GetContext(info.Env()), info.Env(), OP_FH_STAT, STAGE_STATX, target).DispatchHandle();
}

static Napi::Value FhCloseUring(const Napi::CallbackInfo& info) {
    HandleTarget target;
    if (!ParseHandleTarget(info, 2, "Expected arguments: (fd: number, directSlot: number)", &target)) {
        return info.Env().Null();
    }
    RingContext* ctx = GetContext(info.Env());
    RequestStage stage = STAGE_CLOSE;
    if (target.saved_errno == 0 && target.direct_slot >= 0) {
        if (target.fd >= 0) {
            ctx->direct_slots.UnregisterAndFree(&ctx->ring, target.direct_slot);
            target.direct_slot = -1;
        } else {
            stage = STAGE_CLOSE_DIRECT;
        }
    }
    auto builder = BuildHandle(ctx, info.Env(), OP_FH_CLOSE, stage, target);
    builder.Get()->owns_descriptor = (target.saved_errno == 0);
    return builder.DispatchHandle();
}

#endif // URING_FS_INTERNAL_NAPI_OPS_HANDLE_HPP

#ifndef URING_FS_INTERNAL_NAPI_OPS_PATH_HPP
#define URING_FS_INTERNAL_NAPI_OPS_PATH_HPP

#include <climits>
#include "io_request_builder.hpp"

#ifndef IOV_MAX
#define IOV_MAX 1024
#endif

static inline Napi::Value SubmitSinglePathOp(const Napi::CallbackInfo& info, OperationType op, RequestStage stage) {
    Napi::Env env = info.Env();
    auto filePath = ParsePathArg(info, 0);
    if (!filePath) return env.Null();
    return IORequestBuilder::ForPath(GetContext(env), env, op, stage, std::move(*filePath)).DispatchPath();
}

static inline Napi::Value SubmitDualPathOp(
    const Napi::CallbackInfo& info,
    OperationType op,
    RequestStage stage,
    const char* err_msg
) {
    Napi::Env env = info.Env();
    if (info.Length() < 2 || !info[0].IsString() || !info[1].IsString()) {
        Napi::TypeError::New(env, err_msg).ThrowAsJavaScriptException();
        return env.Null();
    }
    auto firstPath = ParsePathArg(info, 0, "src");
    if (!firstPath) return env.Null();
    auto secondPath = ParsePathArg(info, 1, "dest");
    if (!secondPath) return env.Null();
    return IORequestBuilder::ForPath(GetContext(env), env, op, stage, std::move(*firstPath))
        .WithDestPath(std::move(*secondPath))
        .DispatchPath();
}

static Napi::Value ReadFileUring(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    auto filePath = ParsePathArg(info, 0);
    if (!filePath) return env.Null();
    RingContext* ctx = GetContext(env);
    size_t optimisticSize = ctx ? ctx->default_optimistic_read_size : DEFAULT_OPTIMISTIC_READ_SIZE;
    if (info.Length() >= 2 && info[1].IsNumber()) {
        optimisticSize = ClampOptimisticSize(info[1].As<Napi::Number>().Int64Value());
    }
    return IORequestBuilder::ForPath(ctx, env, OP_READ_FILE, STAGE_OPEN, std::move(*filePath))
        .WithOpen(O_RDONLY)
        .WithOptimisticReadSize(optimisticSize)
        .DispatchPath();
}

static Napi::Value ReadAtUring(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    if (info.Length() < 3 || !info[0].IsString() || !info[1].IsNumber() || !info[2].IsNumber()) {
        Napi::TypeError::New(env, "Expected arguments: (path: string, offset: number, length: number)").ThrowAsJavaScriptException();
        return env.Null();
    }
    auto filePath = ParsePathArg(info, 0);
    if (!filePath) return env.Null();
    int64_t fileOffsetVal = 0;
    int64_t lengthVal = 0;
    if (!ParseSafeInt64Arg(env, info[1], "offset", &fileOffsetVal) ||
        !ParseSafeInt64Arg(env, info[2], "length", &lengthVal)) {
        return env.Null();
    }
    RingContext* ctx = GetContext(env);
    if (!ctx || !EnsureCredentialsSafe(ctx)) {
        Napi::Promise::Deferred d = Napi::Promise::Deferred::New(env);
        d.Reject(CreateErrnoError(env, EPERM, "io_uring", *filePath));
        return d.Promise();
    }
    return IORequestBuilder::ForPath(ctx, env, OP_READ_AT, STAGE_OPEN, std::move(*filePath))
        .WithOpen(O_RDONLY)
        .WithRange(static_cast<uint64_t>(fileOffsetVal), static_cast<size_t>(lengthVal))
        .WithOpportunisticFixedRead()
        .DispatchPath();
}

static Napi::Value ReadViewUring(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    if (info.Length() < 3 || !info[0].IsString() || !info[1].IsNumber() || !info[2].IsNumber()) {
        Napi::TypeError::New(env, "Expected arguments: (path: string, offset: number, length: number)").ThrowAsJavaScriptException();
        return env.Null();
    }
    auto filePath = ParsePathArg(info, 0);
    if (!filePath) return env.Null();
    int64_t fileOffsetVal = 0;
    if (!ParseSafeInt64Arg(env, info[1], "offset", &fileOffsetVal)) {
        return env.Null();
    }
    int64_t lengthVal = 0;
    if (!ParseSafeInt64Arg(env, info[2], "length", &lengthVal)) {
        return env.Null();
    }
    if (static_cast<uint64_t>(lengthVal) > FIXED_BUFFER_SLOT_SIZE) {
        Napi::RangeError::New(env, "The 'length' argument must be between 0 and 65536").ThrowAsJavaScriptException();
        return env.Null();
    }
    RingContext* ctx = GetContext(env);
    if (!ctx || !EnsureCredentialsSafe(ctx)) {
        return env.Null();
    }
    if (lengthVal == 0) {
        return ResolveEmptyViewLease(env);
    }
    ctx->fixed_buffers.EnsureRegistered(&ctx->ring, env);
    int fixed_slot = -1;
    uint32_t lease_id = 0;
    if (!ctx->fixed_buffers.Acquire(&fixed_slot, &lease_id)) {
        return env.Null();
    }
    return IORequestBuilder::ForPath(ctx, env, OP_READ_VIEW, STAGE_OPEN, std::move(*filePath))
        .WithOpen(O_RDONLY)
        .WithRange(static_cast<uint64_t>(fileOffsetVal), static_cast<size_t>(lengthVal))
        .WithFixedLease(fixed_slot, lease_id, ctx->fixed_buffers.SlotPtr(fixed_slot))
        .DispatchPath();
}

static Napi::Value SetOptimisticReadSize(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    if (info.Length() < 1 || !info[0].IsNumber()) {
        Napi::TypeError::New(env, "Expected a non-negative number of bytes").ThrowAsJavaScriptException();
        return env.Null();
    }
    RingContext* ctx = GetContext(env);
    size_t next_size = ClampOptimisticSize(info[0].As<Napi::Number>().Int64Value());
    if (ctx) {
        ctx->default_optimistic_read_size = next_size;
    }
    return Napi::Number::New(env, static_cast<double>(next_size));
}

static Napi::Value WriteFileUring(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    if (info.Length() < 2 || !info[0].IsString() ||
        (!info[1].IsString() && !info[1].IsBuffer() && !info[1].IsTypedArray() && !info[1].IsDataView())) {
        Napi::TypeError::New(env, "Expected arguments: (path: string, data: string | Buffer | ArrayBufferView, flags?: number, mode?: number, flush?: boolean)").ThrowAsJavaScriptException();
        return env.Null();
    }
    auto filePath = ParsePathArg(info, 0);
    if (!filePath) return env.Null();

    int openFlags = (info.Length() >= 3 && info[2].IsNumber()) ? info[2].As<Napi::Number>().Int32Value() : (O_WRONLY | O_CREAT | O_TRUNC);
    mode_t mode = (info.Length() >= 4 && info[3].IsNumber()) ? static_cast<mode_t>(info[3].As<Napi::Number>().Uint32Value()) : 0666;
    bool flushAfterWrite = (info.Length() >= 5 && info[4].IsBoolean()) && info[4].As<Napi::Boolean>().Value();

    auto builder = IORequestBuilder::ForPath(GetContext(env), env, OP_WRITE_FILE, STAGE_OPEN, std::move(*filePath));
    builder.WithOpen(openFlags, mode, flushAfterWrite);
    if (!builder.BindWritePayload(info[1])) {
        return env.Null();
    }
    return builder.DispatchPath();
}

static Napi::Value CopyFileUring(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    if (info.Length() < 2 || !info[0].IsString() || !info[1].IsString()) {
        Napi::TypeError::New(env, "Expected arguments: (src: string, dest: string, flags?: number)").ThrowAsJavaScriptException();
        return env.Null();
    }
    auto srcPath = ParsePathArg(info, 0, "src");
    if (!srcPath) return env.Null();
    auto destPath = ParsePathArg(info, 1, "dest");
    if (!destPath) return env.Null();
    int copyFlags = (info.Length() >= 3 && info[2].IsNumber()) ? info[2].As<Napi::Number>().Int32Value() : 0;

    return IORequestBuilder::ForPath(GetContext(env), env, OP_COPY_FILE, STAGE_OPEN, std::move(*srcPath))
        .WithDestPath(std::move(*destPath), copyFlags)
        .WithOpen(O_RDONLY)
        .DispatchPath();
}

static Napi::Value StatUring(const Napi::CallbackInfo& info) { return SubmitSinglePathOp(info, OP_STAT, STAGE_STATX); }
static Napi::Value LstatUring(const Napi::CallbackInfo& info) { return SubmitSinglePathOp(info, OP_LSTAT, STAGE_STATX); }
static Napi::Value UnlinkUring(const Napi::CallbackInfo& info) { return SubmitSinglePathOp(info, OP_UNLINK, STAGE_UNLINK); }
static Napi::Value RmdirUring(const Napi::CallbackInfo& info) { return SubmitSinglePathOp(info, OP_RMDIR, STAGE_RMDIR); }

static Napi::Value AccessUring(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    auto filePath = ParsePathArg(info, 0);
    if (!filePath) return env.Null();
    int mode = (info.Length() >= 2 && info[1].IsNumber()) ? info[1].As<Napi::Number>().Int32Value() : F_OK;
    if ((mode & ~(F_OK | R_OK | W_OK | X_OK)) != 0) {
        Napi::Promise::Deferred deferred = Napi::Promise::Deferred::New(env);
        deferred.Reject(CreateErrnoError(env, EINVAL, "access", *filePath));
        return deferred.Promise();
    }
    return IORequestBuilder::ForPath(GetContext(env), env, OP_ACCESS, STAGE_STATX, std::move(*filePath))
        .WithAccessMode(mode)
        .DispatchPath();
}

static Napi::Value MkdirUring(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    auto dirPath = ParsePathArg(info, 0);
    if (!dirPath) return env.Null();
    mode_t mode = (info.Length() >= 2 && info[1].IsNumber()) ? static_cast<mode_t>(info[1].As<Napi::Number>().Uint32Value()) : 0777;
    return IORequestBuilder::ForPath(GetContext(env), env, OP_MKDIR, STAGE_MKDIR, std::move(*dirPath))
        .WithMode(mode)
        .DispatchPath();
}

static Napi::Value RenameUring(const Napi::CallbackInfo& info) {
    return SubmitDualPathOp(info, OP_RENAME, STAGE_RENAME, "Expected arguments: (oldPath: string, newPath: string)");
}
static Napi::Value SymlinkUring(const Napi::CallbackInfo& info) {
    return SubmitDualPathOp(info, OP_SYMLINK, STAGE_SYMLINK, "Expected arguments: (target: string, path: string)");
}
static Napi::Value LinkUring(const Napi::CallbackInfo& info) {
    return SubmitDualPathOp(info, OP_LINK, STAGE_LINK, "Expected arguments: (existingPath: string, newPath: string)");
}

static Napi::Value FsyncUring(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    auto filePath = ParsePathArg(info, 0);
    if (!filePath) return env.Null();
    bool datasyncOnly = (info.Length() >= 2 && info[1].IsBoolean() && info[1].As<Napi::Boolean>().Value());
    return IORequestBuilder::ForPath(GetContext(env), env, OP_FSYNC, STAGE_OPEN, std::move(*filePath))
        .WithOpen(O_RDONLY)
        .WithFsyncFlags(datasyncOnly ? IORING_FSYNC_DATASYNC : 0)
        .DispatchPath();
}

static Napi::Value ReadBatchAtUring(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    if (info.Length() < 3 || !info[0].IsString() || !info[1].IsArray() || !info[2].IsArray()) {
        Napi::TypeError::New(env, "Expected arguments: (path: string, offsets: number[], lengths: number[])").ThrowAsJavaScriptException();
        return env.Null();
    }
    auto filePath = ParsePathArg(info, 0);
    if (!filePath) return env.Null();
    Napi::Array offsets = info[1].As<Napi::Array>();
    Napi::Array lengths = info[2].As<Napi::Array>();
    uint32_t count = offsets.Length();
    if (count != lengths.Length()) {
        Napi::RangeError::New(env, "The 'offsets' and 'lengths' arrays must have the same length").ThrowAsJavaScriptException();
        return env.Null();
    }
    if (count == 0) {
        Napi::Promise::Deferred def = Napi::Promise::Deferred::New(env);
        def.Resolve(Napi::Array::New(env, 0));
        return def.Promise();
    }
    std::vector<BatchSlice> slices;
    slices.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        Napi::Value offVal = offsets.Get(i);
        if (env.IsExceptionPending()) return env.Undefined();
        Napi::Value lenVal = lengths.Get(i);
        if (env.IsExceptionPending()) return env.Undefined();
        if (!offVal.IsNumber() || !lenVal.IsNumber()) {
            Napi::TypeError::New(env, "All elements of 'offsets' and 'lengths' must be numbers").ThrowAsJavaScriptException();
            return env.Null();
        }
        int64_t off = offVal.As<Napi::Number>().Int64Value();
        int64_t len = lenVal.As<Napi::Number>().Int64Value();
        if (off < 0 || len < 0) {
            Napi::RangeError::New(env, "All offsets and lengths must be non-negative").ThrowAsJavaScriptException();
            return env.Null();
        }
        slices.push_back({ static_cast<uint64_t>(off), static_cast<size_t>(len), 0, nullptr });
    }
    return IORequestBuilder::ForPath(GetContext(env), env, OP_READ_BATCH_AT, STAGE_OPEN, std::move(*filePath))
        .WithOpen(O_RDONLY)
        .WithBatchSlices(std::move(slices))
        .DispatchPath();
}

static Napi::Value ReadvUring(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    if (info.Length() < 2 || !info[0].IsString() || !info[1].IsArray()) {
        Napi::TypeError::New(env, "Expected arguments: (path: string, buffers: Buffer[], position?: number)").ThrowAsJavaScriptException();
        return env.Null();
    }
    auto filePath = ParsePathArg(info, 0);
    if (!filePath) return env.Null();
    Napi::Array bufs = info[1].As<Napi::Array>();
    if (bufs.Length() == 0) {
        Napi::Promise::Deferred def = Napi::Promise::Deferred::New(env);
        def.Resolve(Napi::Number::New(env, 0));
        return def.Promise();
    }
    int64_t position = (info.Length() >= 3 && info[2].IsNumber()) ? info[2].As<Napi::Number>().Int64Value() : -1;
    auto builder = IORequestBuilder::ForPath(GetContext(env), env, OP_READV, STAGE_OPEN, std::move(*filePath));
    builder.WithOpen(O_RDONLY).WithRange(position >= 0 ? static_cast<uint64_t>(position) : 0, 0);
    if (!builder.BindIovecs(bufs, false)) return env.Undefined();
    return builder.DispatchPath();
}

static Napi::Value WritevUring(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    if (info.Length() < 2 || !info[0].IsString() || !info[1].IsArray()) {
        Napi::TypeError::New(env, "Expected arguments: (path: string, buffers: Buffer[], position?: number, openFlags?: number, mode?: number, flush?: boolean)").ThrowAsJavaScriptException();
        return env.Null();
    }
    auto filePath = ParsePathArg(info, 0);
    if (!filePath) return env.Null();
    Napi::Array bufs = info[1].As<Napi::Array>();
    if (bufs.Length() == 0) {
        Napi::Promise::Deferred def = Napi::Promise::Deferred::New(env);
        def.Resolve(Napi::Number::New(env, 0));
        return def.Promise();
    }
    int64_t position = (info.Length() >= 3 && info[2].IsNumber()) ? info[2].As<Napi::Number>().Int64Value() : -1;
    int openFlags = (info.Length() >= 4 && info[3].IsNumber()) ? info[3].As<Napi::Number>().Int32Value() : (O_WRONLY | O_CREAT | O_TRUNC);
    mode_t mode = (info.Length() >= 5 && info[4].IsNumber()) ? static_cast<mode_t>(info[4].As<Napi::Number>().Uint32Value()) : 0666;
    bool flush = (info.Length() >= 6 && info[5].IsBoolean()) && info[5].As<Napi::Boolean>().Value();
    uint64_t off = (openFlags & O_APPEND) ? static_cast<uint64_t>(-1) : (position >= 0 ? static_cast<uint64_t>(position) : 0);

    auto builder = IORequestBuilder::ForPath(GetContext(env), env, OP_WRITEV, STAGE_OPEN, std::move(*filePath));
    builder.WithOpen(openFlags, mode, flush).WithRange(off, 0);
    if (!builder.BindIovecs(bufs, true)) return env.Undefined();
    return builder.DispatchPath();
}

static Napi::Value FallocateUring(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    if (info.Length() < 3 || !info[0].IsString() || !info[1].IsNumber() || !info[2].IsNumber()) {
        Napi::TypeError::New(env, "Expected arguments: (path: string, offset: number, length: number, mode?: number)").ThrowAsJavaScriptException();
        return env.Null();
    }
    auto filePath = ParsePathArg(info, 0);
    if (!filePath) return env.Null();
    int64_t offset = info[1].As<Napi::Number>().Int64Value();
    int64_t length = info[2].As<Napi::Number>().Int64Value();
    int mode = (info.Length() >= 4 && info[3].IsNumber()) ? info[3].As<Napi::Number>().Int32Value() : 0;

    return IORequestBuilder::ForPath(GetContext(env), env, OP_FALLOCATE, STAGE_OPEN, std::move(*filePath))
        .WithOpen(O_RDWR | O_CREAT, 0666)
        .WithFallocate(mode, offset >= 0 ? static_cast<uint64_t>(offset) : 0, length >= 0 ? static_cast<size_t>(length) : 0)
        .DispatchPath();
}

static Napi::Value FadviseUring(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    if (info.Length() < 4 || !info[0].IsString() || !info[1].IsNumber() || !info[2].IsNumber() || !info[3].IsNumber()) {
        Napi::TypeError::New(env, "Expected arguments: (path: string, offset: number, length: number, advice: number)").ThrowAsJavaScriptException();
        return env.Null();
    }
    auto filePath = ParsePathArg(info, 0);
    if (!filePath) return env.Null();
    int64_t offset = info[1].As<Napi::Number>().Int64Value();
    int64_t length = info[2].As<Napi::Number>().Int64Value();
    int advice = info[3].As<Napi::Number>().Int32Value();

    return IORequestBuilder::ForPath(GetContext(env), env, OP_FADVISE, STAGE_OPEN, std::move(*filePath))
        .WithOpen(O_RDONLY, 0666)
        .WithFadvise(advice, offset >= 0 ? static_cast<uint64_t>(offset) : 0, length >= 0 ? static_cast<size_t>(length) : 0)
        .DispatchPath();
}

#endif // URING_FS_INTERNAL_NAPI_OPS_PATH_HPP

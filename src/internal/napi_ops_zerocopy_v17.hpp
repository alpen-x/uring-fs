#ifndef URING_FS_INTERNAL_NAPI_OPS_ZEROCOPY_V17_HPP
#define URING_FS_INTERNAL_NAPI_OPS_ZEROCOPY_V17_HPP

#include <cstdlib>
#include "napi_ops_handle.hpp"

static Napi::Value AcquireFixedBufferSlot(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    RingContext* ctx = GetContext(env);
    if (!ctx || !EnsureCredentialsSafe(ctx)) {
        return env.Null();
    }
    ctx->fixed_buffers.EnsureRegistered(&ctx->ring, env);
    int slot = -1;
    uint32_t lease_id = 0;
    if (!ctx->fixed_buffers.Acquire(&slot, &lease_id)) {
        return env.Null();
    }
    Napi::Object out = Napi::Object::New(env);
    out.Set("slot", Napi::Number::New(env, slot));
    out.Set("leaseId", Napi::Number::New(env, static_cast<double>(lease_id)));
    return out;
}

static Napi::Value WriteViewUring(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    if (info.Length() < 4 || !info[0].IsString() || !info[1].IsNumber() ||
        !info[2].IsNumber() || !info[3].IsNumber()) {
        Napi::TypeError::New(
            env,
            "Expected arguments: (path: string, slot: number, leaseId: number, length: number, openFlags?: number, mode?: number, flush?: boolean)"
        ).ThrowAsJavaScriptException();
        return env.Null();
    }
    auto filePath = ParsePathArg(info, 0);
    if (!filePath) return env.Null();

    int slot = info[1].As<Napi::Number>().Int32Value();
    uint32_t lease_id = info[2].As<Napi::Number>().Uint32Value();
    int64_t lengthVal = 0;
    if (!ParseSafeInt64Arg(env, info[3], "length", &lengthVal)) {
        return env.Null();
    }
    if (static_cast<uint64_t>(lengthVal) > FIXED_BUFFER_SLOT_SIZE) {
        Napi::RangeError::New(env, "The 'length' argument must be between 0 and 65536").ThrowAsJavaScriptException();
        return env.Null();
    }
    int openFlags = (info.Length() >= 5 && info[4].IsNumber())
        ? info[4].As<Napi::Number>().Int32Value()
        : (O_WRONLY | O_CREAT | O_TRUNC);
    mode_t mode = (info.Length() >= 6 && info[5].IsNumber())
        ? static_cast<mode_t>(info[5].As<Napi::Number>().Uint32Value())
        : 0666;
    bool flushAfterWrite = (info.Length() >= 7 && info[6].IsBoolean()) && info[6].As<Napi::Boolean>().Value();

    RingContext* ctx = GetContext(env);
    if (!ctx || !EnsureCredentialsSafe(ctx)) {
        Napi::Promise::Deferred d = Napi::Promise::Deferred::New(env);
        d.Reject(CreateErrnoError(env, EPERM, "io_uring", *filePath));
        return d.Promise();
    }
    if (!ctx->fixed_buffers.ValidateLease(slot, lease_id)) {
        Napi::Promise::Deferred d = Napi::Promise::Deferred::New(env);
        d.Reject(CreateErrnoError(env, EINVAL, "write", *filePath));
        return d.Promise();
    }

    char* ptr = ctx->fixed_buffers.SlotPtr(slot);
    auto builder = IORequestBuilder::ForPath(ctx, env, OP_WRITE_FILE, STAGE_OPEN, std::move(*filePath));
    builder.WithOpen(openFlags, mode, flushAfterWrite);
    IORequest* req = builder.Get();
    req->fixed_slot = slot;
    req->fixed_lease_id = lease_id;
    req->owns_fixed_lease = false;
    req->buffer = ptr;
    req->write_ptr = (lengthVal > 0) ? ptr : "";
    req->buffer_capacity = FIXED_BUFFER_SLOT_SIZE;
    req->buffer_is_external = true;
    req->size = static_cast<size_t>(lengthVal);
    return builder.DispatchPath();
}

static Napi::Value FhWriteViewAtUring(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    const char* err_msg = "Expected arguments: (fd: number, directSlot: number, slot: number, leaseId: number, length: number, position?: number, openFlags?: number)";
    if (info.Length() < 5 || !info[0].IsNumber() || !info[1].IsNumber() ||
        !info[2].IsNumber() || !info[3].IsNumber() || !info[4].IsNumber()) {
        Napi::TypeError::New(env, err_msg).ThrowAsJavaScriptException();
        return env.Null();
    }
    HandleTarget target;
    if (!ParseHandleTarget(info, 5, err_msg, &target)) return env.Null();

    int slot = info[2].As<Napi::Number>().Int32Value();
    uint32_t lease_id = info[3].As<Napi::Number>().Uint32Value();
    int64_t lengthVal = 0;
    if (!ParseSafeInt64Arg(env, info[4], "length", &lengthVal)) {
        return env.Null();
    }
    if (static_cast<uint64_t>(lengthVal) > FIXED_BUFFER_SLOT_SIZE) {
        Napi::RangeError::New(env, "The 'length' argument must be between 0 and 65536").ThrowAsJavaScriptException();
        return env.Null();
    }
    int64_t position = -1;
    if (info.Length() >= 6 && info[5].IsNumber()) {
        if (!ParseSafeInt64Arg(env, info[5], "position", &position, false)) {
            return env.Null();
        }
    }
    uint64_t file_off = (position >= 0) ? static_cast<uint64_t>(position) : static_cast<uint64_t>(-1);
    int openFlags = (info.Length() >= 7 && info[6].IsNumber()) ? info[6].As<Napi::Number>().Int32Value() : 0;

    if (target.saved_errno != 0) {
        return RejectHandleError(env, target.saved_errno, target.failed_syscall);
    }
    RingContext* ctx = GetContext(env);
    if (!ctx || !ctx->fixed_buffers.ValidateLease(slot, lease_id)) {
        return RejectHandleError(env, EINVAL, "write");
    }

    char* ptr = ctx->fixed_buffers.SlotPtr(slot);
    auto builder = BuildHandle(ctx, env, OP_FH_WRITE, STAGE_WRITE, target);
    builder.WithRange(file_off, static_cast<size_t>(lengthVal)).WithOpen(openFlags, 0666);
    IORequest* req = builder.Get();
    req->fixed_slot = slot;
    req->fixed_lease_id = lease_id;
    req->owns_fixed_lease = false;
    req->buffer = ptr;
    req->write_ptr = (lengthVal > 0) ? ptr : "";
    req->buffer_capacity = FIXED_BUFFER_SLOT_SIZE;
    req->buffer_is_external = true;
    req->size = static_cast<size_t>(lengthVal);
    return builder.DispatchHandle();
}

static Napi::Value AllocAlignedBufferUring(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    if (info.Length() < 2 || !info[0].IsNumber() || !info[1].IsNumber()) {
        Napi::TypeError::New(env, "Expected arguments: (size: number, alignment: number)").ThrowAsJavaScriptException();
        return env.Null();
    }
    int64_t sz_val = 0;
    int64_t align_val = 0;
    if (!ParseSafeInt64Arg(env, info[0], "size", &sz_val) ||
        !ParseSafeInt64Arg(env, info[1], "alignment", &align_val)) {
        return env.Null();
    }
    if (align_val < 512 || align_val > 65536 || (align_val & (align_val - 1)) != 0) {
        Napi::RangeError::New(env, "The 'alignment' argument must be a power of 2 between 512 and 65536").ThrowAsJavaScriptException();
        return env.Null();
    }
    if (sz_val == 0) {
        return Napi::Buffer<char>::New(env, 0);
    }
    void* ptr = nullptr;
    int rc = posix_memalign(&ptr, static_cast<size_t>(align_val), static_cast<size_t>(sz_val));
    if (rc != 0 || !ptr) {
        Napi::Error err = Napi::Error::New(env, "Out of memory allocating aligned buffer");
        err.Set("code", Napi::String::New(env, "ENOMEM"));
        err.Set("errno", Napi::Number::New(env, -ENOMEM));
        err.ThrowAsJavaScriptException();
        return env.Null();
    }
    return Napi::Buffer<char>::New(env, static_cast<char*>(ptr), static_cast<size_t>(sz_val), [](Napi::Env, char* p) {
        std::free(p);
    });
}

static Napi::Value IsBufferAlignedUring(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    if (info.Length() < 2 || !info[1].IsNumber()) {
        return Napi::Boolean::New(env, false);
    }
    char* ptr = nullptr;
    size_t len = 0;
    if (!ExtractArrayBufferView(info[0], &ptr, &len)) {
        return Napi::Boolean::New(env, false);
    }
    int64_t align_val = info[1].As<Napi::Number>().Int64Value();
    if (align_val <= 0) {
        return Napi::Boolean::New(env, false);
    }
    return Napi::Boolean::New(env, (reinterpret_cast<uintptr_t>(ptr) % static_cast<uintptr_t>(align_val)) == 0);
}

#endif // URING_FS_INTERNAL_NAPI_OPS_ZEROCOPY_V17_HPP

#ifndef URING_FS_INTERNAL_OPENAT2_OPS_HPP
#define URING_FS_INTERNAL_OPENAT2_OPS_HPP

#include <cmath>
#include <limits>
#include "napi_ops_path.hpp"

static inline bool ParseDirRootArg(
    Napi::Env env,
    Napi::Value rootVal,
    int* out_dir_fd,
    std::string* out_dir_path
) {
    if (rootVal.IsNumber()) {
        double d = rootVal.As<Napi::Number>().DoubleValue();
        if (!std::isfinite(d) || std::trunc(d) != d || d < 0.0 ||
            d > static_cast<double>(std::numeric_limits<int32_t>::max())) {
            Napi::RangeError::New(env, "The 'rootDirFd' argument must be a non-negative 32-bit integer").ThrowAsJavaScriptException();
            return false;
        }
        *out_dir_fd = static_cast<int>(d);
        out_dir_path->clear();
        return true;
    }
    if (rootVal.IsString()) {
        std::string dp = rootVal.As<Napi::String>().Utf8Value();
        if (dp.find('\0') != std::string::npos) {
            Napi::TypeError::New(env, "The 'rootDir' argument must not contain null bytes").ThrowAsJavaScriptException();
            return false;
        }
        *out_dir_fd = AT_FDCWD;
        *out_dir_path = std::move(dp);
        return true;
    }
    Napi::TypeError::New(env, "The 'rootDir' argument must be a string path or numeric fd").ThrowAsJavaScriptException();
    return false;
}

static inline bool ParseRelPathArg(Napi::Env env, Napi::Value val, std::string* out) {
    if (!val.IsString()) {
        Napi::TypeError::New(env, "The 'relPath' argument must be a string").ThrowAsJavaScriptException();
        return false;
    }
    std::string p = val.As<Napi::String>().Utf8Value();
    if (p.find('\0') != std::string::npos) {
        Napi::TypeError::New(env, "The 'relPath' argument must not contain null bytes").ThrowAsJavaScriptException();
        return false;
    }
    *out = std::move(p);
    return true;
}

static inline bool ParseResolveFlagsArg(Napi::Env env, Napi::Value val, uint64_t* out) {
    if (val.IsUndefined() || val.IsNull()) {
        *out = static_cast<uint64_t>(RESOLVE_BENEATH | RESOLVE_NO_MAGICLINKS);
        return true;
    }
    if (!val.IsNumber()) {
        Napi::TypeError::New(env, "The 'resolveFlags' argument must be a number").ThrowAsJavaScriptException();
        return false;
    }
    double d = val.As<Napi::Number>().DoubleValue();
    if (!std::isfinite(d) || std::trunc(d) != d || d < 0.0 || d > 9007199254740991.0) {
        Napi::RangeError::New(env, "The 'resolveFlags' argument must be a non-negative safe integer").ThrowAsJavaScriptException();
        return false;
    }
    *out = EnforceResolveConfinement(static_cast<uint64_t>(d));
    return true;
}

Napi::Value OpenHandleBeneathUring(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    if (info.Length() < 2 || !info[1].IsString()) {
        Napi::TypeError::New(env, "Expected arguments: (rootFdOrPath, relPath: string, flags?: number, mode?: number, resolveFlags?: number)").ThrowAsJavaScriptException();
        return env.Null();
    }
    int dir_fd = AT_FDCWD;
    std::string dir_path;
    if (!ParseDirRootArg(env, info[0], &dir_fd, &dir_path)) {
        return env.Null();
    }
    std::string relPath;
    if (!ParseRelPathArg(env, info[1], &relPath)) {
        return env.Null();
    }
    int openFlags = (info.Length() >= 3 && info[2].IsNumber()) ? info[2].As<Napi::Number>().Int32Value() : O_RDONLY;
    mode_t mode = (info.Length() >= 4 && info[3].IsNumber()) ? static_cast<mode_t>(info[3].As<Napi::Number>().Uint32Value()) : 0666;
    uint64_t resolveFlags = static_cast<uint64_t>(RESOLVE_BENEATH | RESOLVE_NO_MAGICLINKS);
    if (info.Length() >= 5 && !ParseResolveFlagsArg(env, info[4], &resolveFlags)) {
        return env.Null();
    }

    RingContext* ctx = GetContext(env);
    if (!EnsureCredentialsSafe(ctx)) {
        Napi::Promise::Deferred deferred = Napi::Promise::Deferred::New(env);
        deferred.Reject(CreateErrnoError(env, EPERM, "io_uring", relPath));
        return deferred.Promise();
    }

    RequestStage initStage = (dir_fd >= 0) ? STAGE_OPEN : STAGE_OPEN_DIRFD;
    IORequest* req = new IORequest(ctx, env, OP_FH_OPEN, initStage, std::move(relPath));
    req->dir_fd = dir_fd;
    req->dir_path = std::move(dir_path);
    req->open_flags = openFlags;
    req->mode = mode;
    req->use_openat2 = true;
    req->resolve_flags = resolveFlags;
    req->skip_linked = true;
    return DispatchPathRequest(req);
}

Napi::Value ReadFileBeneathUring(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    if (info.Length() < 2 || !info[1].IsString()) {
        Napi::TypeError::New(env, "Expected arguments: (rootFdOrPath, relPath: string, resolveFlags?: number, optimisticSize?: number)").ThrowAsJavaScriptException();
        return env.Null();
    }
    int dir_fd = AT_FDCWD;
    std::string dir_path;
    if (!ParseDirRootArg(env, info[0], &dir_fd, &dir_path)) {
        return env.Null();
    }
    std::string relPath;
    if (!ParseRelPathArg(env, info[1], &relPath)) {
        return env.Null();
    }
    uint64_t resolveFlags = static_cast<uint64_t>(RESOLVE_BENEATH | RESOLVE_NO_MAGICLINKS);
    if (info.Length() >= 3 && !ParseResolveFlagsArg(env, info[2], &resolveFlags)) {
        return env.Null();
    }

    RingContext* ctx = GetContext(env);
    size_t optimisticSize = ctx ? ctx->default_optimistic_read_size : DEFAULT_OPTIMISTIC_READ_SIZE;
    if (info.Length() >= 4 && info[3].IsNumber()) {
        int64_t val = info[3].As<Napi::Number>().Int64Value();
        if (val <= 0) optimisticSize = 0;
        else if (static_cast<uint64_t>(val) > MAX_IO_CHUNK) optimisticSize = static_cast<size_t>(MAX_IO_CHUNK);
        else optimisticSize = static_cast<size_t>(val);
    }

    RequestStage initStage = (dir_fd >= 0) ? STAGE_OPEN : STAGE_OPEN_DIRFD;
    IORequest* req = new IORequest(ctx, env, OP_READ_FILE, initStage, std::move(relPath));
    req->dir_fd = dir_fd;
    req->dir_path = std::move(dir_path);
    req->open_flags = O_RDONLY;
    req->optimistic_read_size = optimisticSize;
    req->use_openat2 = true;
    req->resolve_flags = resolveFlags;
    return DispatchPathRequest(req);
}

Napi::Value WriteFileBeneathUring(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    if (info.Length() < 3 || !info[1].IsString() ||
        (!info[2].IsString() && !info[2].IsBuffer() && !info[2].IsTypedArray() && !info[2].IsDataView())) {
        Napi::TypeError::New(env, "Expected arguments: (rootFdOrPath, relPath: string, data, flags?: number, mode?: number, flush?: boolean, resolveFlags?: number)").ThrowAsJavaScriptException();
        return env.Null();
    }
    int dir_fd = AT_FDCWD;
    std::string dir_path;
    if (!ParseDirRootArg(env, info[0], &dir_fd, &dir_path)) {
        return env.Null();
    }

    char* view_ptr = nullptr;
    size_t view_len = 0;
    bool is_view = !info[2].IsString();
    if (is_view && !ExtractArrayBufferView(info[2], &view_ptr, &view_len)) {
        ThrowDetachedViewError(env);
        return env.Null();
    }

    std::string relPath;
    if (!ParseRelPathArg(env, info[1], &relPath)) {
        return env.Null();
    }
    int openFlags = (info.Length() >= 4 && info[3].IsNumber()) ? info[3].As<Napi::Number>().Int32Value() : (O_WRONLY | O_CREAT | O_TRUNC);
    mode_t mode = (info.Length() >= 5 && info[4].IsNumber()) ? static_cast<mode_t>(info[4].As<Napi::Number>().Uint32Value()) : 0666;
    bool flushAfterWrite = (info.Length() >= 6 && info[5].IsBoolean()) && info[5].As<Napi::Boolean>().Value();
    uint64_t resolveFlags = static_cast<uint64_t>(RESOLVE_BENEATH | RESOLVE_NO_MAGICLINKS);
    if (info.Length() >= 7 && !ParseResolveFlagsArg(env, info[6], &resolveFlags)) {
        return env.Null();
    }

    RequestStage initStage = (dir_fd >= 0) ? STAGE_OPEN : STAGE_OPEN_DIRFD;
    IORequest* req = new IORequest(GetContext(env), env, OP_WRITE_FILE, initStage, std::move(relPath));
    req->dir_fd = dir_fd;
    req->dir_path = std::move(dir_path);
    req->open_flags = openFlags;
    req->mode = mode;
    req->flush_after_write = flushAfterWrite;
    req->use_openat2 = true;
    req->resolve_flags = resolveFlags;

    if (is_view) {
        req->write_ptr = view_ptr;
        req->size = view_len;
        req->write_buf_ref = Napi::Persistent(info[2].As<Napi::Object>());
    } else {
        req->write_str_holder = info[2].As<Napi::String>().Utf8Value();
        req->write_ptr = req->write_str_holder.data();
        req->size = req->write_str_holder.size();
    }
    return DispatchPathRequest(req);
}

Napi::Value StatBeneathUring(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    if (info.Length() < 2 || !info[1].IsString()) {
        Napi::TypeError::New(env, "Expected arguments: (rootFdOrPath, relPath: string, isLstat?: boolean, resolveFlags?: number)").ThrowAsJavaScriptException();
        return env.Null();
    }
    int dir_fd = AT_FDCWD;
    std::string dir_path;
    if (!ParseDirRootArg(env, info[0], &dir_fd, &dir_path)) {
        return env.Null();
    }
    std::string relPath;
    if (!ParseRelPathArg(env, info[1], &relPath)) {
        return env.Null();
    }
    bool isLstat = (info.Length() >= 3 && info[2].IsBoolean()) && info[2].As<Napi::Boolean>().Value();
    uint64_t resolveFlags = static_cast<uint64_t>(RESOLVE_BENEATH | RESOLVE_NO_MAGICLINKS);
    if (info.Length() >= 4 && !ParseResolveFlagsArg(env, info[3], &resolveFlags)) {
        return env.Null();
    }

    RequestStage initStage = (dir_fd >= 0) ? STAGE_OPEN : STAGE_OPEN_DIRFD;
    IORequest* req = new IORequest(GetContext(env), env, isLstat ? OP_LSTAT : OP_STAT, initStage, std::move(relPath));
    req->dir_fd = dir_fd;
    req->dir_path = std::move(dir_path);
    req->open_flags = O_PATH | (isLstat ? O_NOFOLLOW : 0);
    req->mode = 0;
    req->use_openat2 = true;
    req->resolve_flags = resolveFlags;
    req->skip_linked = true;
    return DispatchPathRequest(req);
}

#endif // URING_FS_INTERNAL_OPENAT2_OPS_HPP

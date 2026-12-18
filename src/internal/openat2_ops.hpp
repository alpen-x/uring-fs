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
        auto dp = ParsePathValue(env, rootVal, "rootDir");
        if (!dp) return false;
        *out_dir_fd = AT_FDCWD;
        *out_dir_path = std::move(*dp);
        return true;
    }
    Napi::TypeError::New(env, "The 'rootDir' argument must be a string path or numeric fd").ThrowAsJavaScriptException();
    return false;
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

struct BeneathTarget {
    int dir_fd = AT_FDCWD;
    std::string dir_path;
    std::string rel_path;
    uint64_t resolve_flags = static_cast<uint64_t>(RESOLVE_BENEATH | RESOLVE_NO_MAGICLINKS);
};

static inline bool ParseBeneathTarget(const Napi::CallbackInfo& info, size_t resolve_idx, BeneathTarget* out) {
    Napi::Env env = info.Env();
    if (!ParseDirRootArg(env, info[0], &out->dir_fd, &out->dir_path)) return false;
    auto rel = ParsePathArg(info, 1, "relPath");
    if (!rel) return false;
    out->rel_path = std::move(*rel);
    if (info.Length() > resolve_idx && !ParseResolveFlagsArg(env, info[resolve_idx], &out->resolve_flags)) {
        return false;
    }
    return true;
}

static inline IORequestBuilder BuildBeneath(RingContext* ctx, Napi::Env env, OperationType op, BeneathTarget&& t) {
    return IORequestBuilder::ForBeneath(ctx, env, op, t.dir_fd, std::move(t.dir_path), std::move(t.rel_path), t.resolve_flags);
}

static Napi::Value OpenHandleBeneathUring(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    if (info.Length() < 2 || !info[1].IsString()) {
        Napi::TypeError::New(env, "Expected arguments: (rootFdOrPath, relPath: string, flags?: number, mode?: number, resolveFlags?: number)").ThrowAsJavaScriptException();
        return env.Null();
    }
    BeneathTarget target;
    if (!ParseBeneathTarget(info, 4, &target)) return env.Null();
    int openFlags = (info.Length() >= 3 && info[2].IsNumber()) ? info[2].As<Napi::Number>().Int32Value() : O_RDONLY;
    mode_t mode = (info.Length() >= 4 && info[3].IsNumber()) ? static_cast<mode_t>(info[3].As<Napi::Number>().Uint32Value()) : 0666;
    return BuildBeneath(GetContext(env), env, OP_FH_OPEN, std::move(target))
        .WithOpen(openFlags, mode)
        .WithSkipLinked()
        .DispatchPath();
}

static Napi::Value ReadFileBeneathUring(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    if (info.Length() < 2 || !info[1].IsString()) {
        Napi::TypeError::New(env, "Expected arguments: (rootFdOrPath, relPath: string, resolveFlags?: number, optimisticSize?: number)").ThrowAsJavaScriptException();
        return env.Null();
    }
    BeneathTarget target;
    if (!ParseBeneathTarget(info, 2, &target)) return env.Null();
    RingContext* ctx = GetContext(env);
    size_t optimisticSize = ctx ? ctx->default_optimistic_read_size : DEFAULT_OPTIMISTIC_READ_SIZE;
    if (info.Length() >= 4 && info[3].IsNumber()) {
        optimisticSize = ClampOptimisticSize(info[3].As<Napi::Number>().Int64Value());
    }
    return BuildBeneath(ctx, env, OP_READ_FILE, std::move(target))
        .WithOpen(O_RDONLY)
        .WithOptimisticReadSize(optimisticSize)
        .DispatchPath();
}

static Napi::Value WriteFileBeneathUring(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    if (info.Length() < 3 || !info[1].IsString() ||
        (!info[2].IsString() && !info[2].IsBuffer() && !info[2].IsTypedArray() && !info[2].IsDataView())) {
        Napi::TypeError::New(env, "Expected arguments: (rootFdOrPath, relPath: string, data, flags?: number, mode?: number, flush?: boolean, resolveFlags?: number)").ThrowAsJavaScriptException();
        return env.Null();
    }
    BeneathTarget target;
    if (!ParseBeneathTarget(info, 6, &target)) return env.Null();
    int openFlags = (info.Length() >= 4 && info[3].IsNumber()) ? info[3].As<Napi::Number>().Int32Value() : (O_WRONLY | O_CREAT | O_TRUNC);
    mode_t mode = (info.Length() >= 5 && info[4].IsNumber()) ? static_cast<mode_t>(info[4].As<Napi::Number>().Uint32Value()) : 0666;
    bool flushAfterWrite = (info.Length() >= 6 && info[5].IsBoolean()) && info[5].As<Napi::Boolean>().Value();

    auto builder = BuildBeneath(GetContext(env), env, OP_WRITE_FILE, std::move(target));
    builder.WithOpen(openFlags, mode, flushAfterWrite);
    if (!builder.BindWritePayload(info[2])) return env.Null();
    return builder.DispatchPath();
}

static Napi::Value StatBeneathUring(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    if (info.Length() < 2 || !info[1].IsString()) {
        Napi::TypeError::New(env, "Expected arguments: (rootFdOrPath, relPath: string, isLstat?: boolean, resolveFlags?: number)").ThrowAsJavaScriptException();
        return env.Null();
    }
    BeneathTarget target;
    if (!ParseBeneathTarget(info, 3, &target)) return env.Null();
    bool isLstat = (info.Length() >= 3 && info[2].IsBoolean()) && info[2].As<Napi::Boolean>().Value();
    return BuildBeneath(GetContext(env), env, isLstat ? OP_LSTAT : OP_STAT, std::move(target))
        .WithOpen(O_PATH | (isLstat ? O_NOFOLLOW : 0), 0)
        .WithSkipLinked()
        .DispatchPath();
}

#endif // URING_FS_INTERNAL_OPENAT2_OPS_HPP

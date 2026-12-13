#ifndef URING_FS_INTERNAL_NAPI_OPS_POSIX_HPP
#define URING_FS_INTERNAL_NAPI_OPS_POSIX_HPP

#include "napi_ops_batch.hpp"

[[nodiscard]] static inline bool ParseNonNullPathArg(Napi::Env env, Napi::Value val, const char* name, std::string* out) {
    if (!val.IsString()) {
        Napi::TypeError::New(env, std::string("The '") + name + "' argument must be a string").ThrowAsJavaScriptException();
        return false;
    }
    std::string p = val.As<Napi::String>().Utf8Value();
    if (p.find('\0') != std::string::npos) {
        Napi::TypeError::New(env, std::string("The '") + name + "' argument must not contain null bytes").ThrowAsJavaScriptException();
        return false;
    }
    *out = std::move(p);
    return true;
}

[[nodiscard]] static inline std::unique_ptr<ShardedBatchJob> CreatePosixJob(
    Napi::Env env,
    PosixOffloadOp op,
    const char* syscall_name
) {
    RingContext* ctx = GetContext(env);
    if (!EnsureCredentialsSafe(ctx) || !ctx->shard_pool || !ctx->shard_pool->IsReady()) {
        return nullptr;
    }
    auto job = std::make_unique<ShardedBatchJob>(env);
    job->kind = BATCH_JOB_POSIX;
    job->posix_op = op;
    job->posix_syscall_name = syscall_name;
    job->active_req_weight = 1;
    return job;
}

static inline Napi::Value RejectPosixUnavailable(Napi::Env env, const char* syscall_name, const std::string& path = "") {
    Napi::Promise::Deferred deferred = Napi::Promise::Deferred::New(env);
    deferred.Reject(CreateErrnoError(env, EPERM, syscall_name, path));
    return deferred.Promise();
}

static inline Napi::Value DispatchPosixJob(Napi::Env env, std::unique_ptr<ShardedBatchJob> job, uint32_t shard_id) {
    RingContext* ctx = GetContext(env);
    ctx->active_requests += 1;
    ctx->stats.total_requests += 1;
    if (ctx->active_requests > ctx->stats.peak_in_flight) {
        ctx->stats.peak_in_flight = ctx->active_requests;
    }
    Napi::Promise promise = job->deferred.Promise();
    ctx->shard_pool->SubmitSingleShard(job.release(), shard_id);
    return promise;
}

Napi::Value TruncateUring(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    std::string p;
    if (info.Length() < 1 || !ParseNonNullPathArg(env, info[0], "path", &p)) return env.Null();
    int64_t len = (info.Length() >= 2 && info[1].IsNumber()) ? info[1].As<Napi::Number>().Int64Value() : 0;
    auto job = CreatePosixJob(env, POSIX_OP_TRUNCATE, "truncate");
    if (!job) return RejectPosixUnavailable(env, "truncate", p);
    job->dir_path = std::move(p);
    job->posix_len = len > 0 ? len : 0;
    uint32_t shard = Fnv1aShard(job->dir_path);
    return DispatchPosixJob(env, std::move(job), shard);
}

Napi::Value FhTruncateUring(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    if (info.Length() < 1 || !info[0].IsNumber()) {
        Napi::TypeError::New(env, "Expected (fd: number, len?: number)").ThrowAsJavaScriptException();
        return env.Null();
    }
    int32_t fd = info[0].As<Napi::Number>().Int32Value();
    int64_t len = (info.Length() >= 2 && info[1].IsNumber()) ? info[1].As<Napi::Number>().Int64Value() : 0;
    auto job = CreatePosixJob(env, POSIX_OP_FTRUNCATE, "ftruncate");
    if (!job) return RejectPosixUnavailable(env, "ftruncate");
    job->posix_fd = fd;
    job->posix_len = len > 0 ? len : 0;
    return DispatchPosixJob(env, std::move(job), static_cast<uint32_t>(fd >= 0 ? fd : 0) % SHARD_COUNT);
}

Napi::Value ReadlinkUring(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    std::string p;
    if (info.Length() < 1 || !ParseNonNullPathArg(env, info[0], "path", &p)) return env.Null();
    auto job = CreatePosixJob(env, POSIX_OP_READLINK, "readlink");
    if (!job) return RejectPosixUnavailable(env, "readlink", p);
    job->dir_path = std::move(p);
    job->posix_return_buffer = (info.Length() >= 2 && info[1].IsBoolean()) && info[1].As<Napi::Boolean>().Value();
    uint32_t shard = Fnv1aShard(job->dir_path);
    return DispatchPosixJob(env, std::move(job), shard);
}

Napi::Value RealpathUring(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    std::string p;
    if (info.Length() < 1 || !ParseNonNullPathArg(env, info[0], "path", &p)) return env.Null();
    auto job = CreatePosixJob(env, POSIX_OP_REALPATH, "realpath");
    if (!job) return RejectPosixUnavailable(env, "realpath", p);
    job->dir_path = std::move(p);
    job->posix_return_buffer = (info.Length() >= 2 && info[1].IsBoolean()) && info[1].As<Napi::Boolean>().Value();
    uint32_t shard = Fnv1aShard(job->dir_path);
    return DispatchPosixJob(env, std::move(job), shard);
}

Napi::Value ChmodUring(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    std::string p;
    if (info.Length() < 2 || !ParseNonNullPathArg(env, info[0], "path", &p) || !info[1].IsNumber()) {
        if (!env.IsExceptionPending()) {
            Napi::TypeError::New(env, "Expected (path: string, mode: number)").ThrowAsJavaScriptException();
        }
        return env.Null();
    }
    auto job = CreatePosixJob(env, POSIX_OP_CHMOD, "chmod");
    if (!job) return RejectPosixUnavailable(env, "chmod", p);
    job->dir_path = std::move(p);
    job->mode = static_cast<mode_t>(info[1].As<Napi::Number>().Uint32Value());
    uint32_t shard = Fnv1aShard(job->dir_path);
    return DispatchPosixJob(env, std::move(job), shard);
}

Napi::Value FhChmodUring(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    if (info.Length() < 2 || !info[0].IsNumber() || !info[1].IsNumber()) {
        Napi::TypeError::New(env, "Expected (fd: number, mode: number)").ThrowAsJavaScriptException();
        return env.Null();
    }
    int32_t fd = info[0].As<Napi::Number>().Int32Value();
    auto job = CreatePosixJob(env, POSIX_OP_FCHMOD, "fchmod");
    if (!job) return RejectPosixUnavailable(env, "fchmod");
    job->posix_fd = fd;
    job->mode = static_cast<mode_t>(info[1].As<Napi::Number>().Uint32Value());
    return DispatchPosixJob(env, std::move(job), static_cast<uint32_t>(fd >= 0 ? fd : 0) % SHARD_COUNT);
}

static inline Napi::Value ChownPathCommon(const Napi::CallbackInfo& info, PosixOffloadOp op, const char* sys) {
    Napi::Env env = info.Env();
    std::string p;
    if (info.Length() < 3 || !ParseNonNullPathArg(env, info[0], "path", &p) || !info[1].IsNumber() || !info[2].IsNumber()) {
        if (!env.IsExceptionPending()) {
            Napi::TypeError::New(env, "Expected (path: string, uid: number, gid: number)").ThrowAsJavaScriptException();
        }
        return env.Null();
    }
    auto job = CreatePosixJob(env, op, sys);
    if (!job) return RejectPosixUnavailable(env, sys, p);
    job->dir_path = std::move(p);
    job->posix_uid = static_cast<uid_t>(info[1].As<Napi::Number>().Uint32Value());
    job->posix_gid = static_cast<gid_t>(info[2].As<Napi::Number>().Uint32Value());
    uint32_t shard = Fnv1aShard(job->dir_path);
    return DispatchPosixJob(env, std::move(job), shard);
}

Napi::Value ChownUring(const Napi::CallbackInfo& info) {
    return ChownPathCommon(info, POSIX_OP_CHOWN, "chown");
}

Napi::Value LchownUring(const Napi::CallbackInfo& info) {
    return ChownPathCommon(info, POSIX_OP_LCHOWN, "lchown");
}

Napi::Value FhChownUring(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    if (info.Length() < 3 || !info[0].IsNumber() || !info[1].IsNumber() || !info[2].IsNumber()) {
        Napi::TypeError::New(env, "Expected (fd: number, uid: number, gid: number)").ThrowAsJavaScriptException();
        return env.Null();
    }
    int32_t fd = info[0].As<Napi::Number>().Int32Value();
    auto job = CreatePosixJob(env, POSIX_OP_FCHOWN, "fchown");
    if (!job) return RejectPosixUnavailable(env, "fchown");
    job->posix_fd = fd;
    job->posix_uid = static_cast<uid_t>(info[1].As<Napi::Number>().Uint32Value());
    job->posix_gid = static_cast<gid_t>(info[2].As<Napi::Number>().Uint32Value());
    return DispatchPosixJob(env, std::move(job), static_cast<uint32_t>(fd >= 0 ? fd : 0) % SHARD_COUNT);
}

static inline Napi::Value UtimesPathCommon(const Napi::CallbackInfo& info, PosixOffloadOp op, const char* sys) {
    Napi::Env env = info.Env();
    std::string p;
    if (info.Length() < 3 || !ParseNonNullPathArg(env, info[0], "path", &p) || !info[1].IsNumber() || !info[2].IsNumber()) {
        if (!env.IsExceptionPending()) {
            Napi::TypeError::New(env, "Expected (path: string, atimeSec: number, mtimeSec: number)").ThrowAsJavaScriptException();
        }
        return env.Null();
    }
    auto job = CreatePosixJob(env, op, sys);
    if (!job) return RejectPosixUnavailable(env, sys, p);
    job->dir_path = std::move(p);
    job->posix_atime_sec = info[1].As<Napi::Number>().DoubleValue();
    job->posix_mtime_sec = info[2].As<Napi::Number>().DoubleValue();
    uint32_t shard = Fnv1aShard(job->dir_path);
    return DispatchPosixJob(env, std::move(job), shard);
}

Napi::Value UtimesUring(const Napi::CallbackInfo& info) {
    return UtimesPathCommon(info, POSIX_OP_UTIMES, "utime");
}

Napi::Value LutimesUring(const Napi::CallbackInfo& info) {
    return UtimesPathCommon(info, POSIX_OP_LUTIMES, "lutime");
}

Napi::Value FhUtimesUring(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    if (info.Length() < 3 || !info[0].IsNumber() || !info[1].IsNumber() || !info[2].IsNumber()) {
        Napi::TypeError::New(env, "Expected (fd: number, atimeSec: number, mtimeSec: number)").ThrowAsJavaScriptException();
        return env.Null();
    }
    int32_t fd = info[0].As<Napi::Number>().Int32Value();
    auto job = CreatePosixJob(env, POSIX_OP_FUTIMES, "futime");
    if (!job) return RejectPosixUnavailable(env, "futime");
    job->posix_fd = fd;
    job->posix_atime_sec = info[1].As<Napi::Number>().DoubleValue();
    job->posix_mtime_sec = info[2].As<Napi::Number>().DoubleValue();
    return DispatchPosixJob(env, std::move(job), static_cast<uint32_t>(fd >= 0 ? fd : 0) % SHARD_COUNT);
}

Napi::Value MkdtempUring(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    std::string p;
    if (info.Length() < 1 || !ParseNonNullPathArg(env, info[0], "prefix", &p)) return env.Null();
    auto job = CreatePosixJob(env, POSIX_OP_MKDTEMP, "mkdtemp");
    if (!job) return RejectPosixUnavailable(env, "mkdtemp", p);
    job->dir_path = std::move(p);
    job->posix_return_buffer = (info.Length() >= 2 && info[1].IsBoolean()) && info[1].As<Napi::Boolean>().Value();
    uint32_t shard = Fnv1aShard(job->dir_path);
    return DispatchPosixJob(env, std::move(job), shard);
}

Napi::Value RmUring(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    std::string p;
    if (info.Length() < 1 || !ParseNonNullPathArg(env, info[0], "path", &p)) return env.Null();
    auto job = CreatePosixJob(env, POSIX_OP_RM, "rm");
    if (!job) return RejectPosixUnavailable(env, "rm", p);
    job->dir_path = std::move(p);
    job->posix_recursive = (info.Length() >= 2 && info[1].IsBoolean()) && info[1].As<Napi::Boolean>().Value();
    job->posix_force = (info.Length() >= 3 && info[2].IsBoolean()) && info[2].As<Napi::Boolean>().Value();
    if (job->posix_recursive) {
        RingContext* ctx = GetContext(env);
        ctx->active_requests += 1;
        ctx->stats.total_requests += 1;
        if (ctx->active_requests > ctx->stats.peak_in_flight) {
            ctx->stats.peak_in_flight = ctx->active_requests;
        }
        job->walk = std::make_unique<ParallelWalkState>();
        Napi::Promise promise = job->deferred.Promise();
        ctx->shard_pool->Submit(job.release());
        return promise;
    }
    uint32_t shard = Fnv1aShard(job->dir_path);
    return DispatchPosixJob(env, std::move(job), shard);
}

Napi::Value MkdirRecursiveUring(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    std::string p;
    if (info.Length() < 1 || !ParseNonNullPathArg(env, info[0], "path", &p)) return env.Null();
    mode_t mode = (info.Length() >= 2 && info[1].IsNumber())
        ? static_cast<mode_t>(info[1].As<Napi::Number>().Uint32Value())
        : 0777;
    auto job = CreatePosixJob(env, POSIX_OP_MKDIR_RECURSIVE, "mkdir");
    if (!job) return RejectPosixUnavailable(env, "mkdir", p);
    job->dir_path = std::move(p);
    job->mode = mode;
    uint32_t shard = Fnv1aShard(job->dir_path);
    return DispatchPosixJob(env, std::move(job), shard);
}

static inline Napi::Value PosixPathBatchCommon(
    const Napi::CallbackInfo& info,
    PosixOffloadOp op,
    const char* sys
) {
    Napi::Env env = info.Env();
    if (info.Length() < 1 || !info[0].IsArray()) {
        Napi::TypeError::New(env, "Expected arguments: (paths: string[])").ThrowAsJavaScriptException();
        return env.Null();
    }
    Napi::Array pathsArr = info[0].As<Napi::Array>();
    uint32_t n = pathsArr.Length();
    if (n > MAX_BATCH_ITEMS) {
        Napi::RangeError::New(env, "Batch size exceeds MAX_BATCH_ITEMS (65536)").ThrowAsJavaScriptException();
        return env.Null();
    }
    if (n == 0) {
        Napi::Promise::Deferred deferred = Napi::Promise::Deferred::New(env);
        Napi::Object emptyOut = Napi::Object::New(env);
        emptyOut.Set("packed", Napi::String::New(env, ""));
        emptyOut.Set("errs", env.Null());
        deferred.Resolve(emptyOut);
        return deferred.Promise();
    }
    RingContext* ctx = GetContext(env);
    if (!EnsureCredentialsSafe(ctx) || !ctx->shard_pool || !ctx->shard_pool->IsReady()) {
        return RejectPosixUnavailable(env, sys);
    }

    auto job = std::make_unique<ShardedBatchJob>(env);
    job->kind = BATCH_JOB_POSIX;
    job->posix_op = op;
    job->posix_syscall_name = sys;
    job->active_req_weight = n;
    job->items.resize(n);

    for (uint32_t i = 0; i < n; ++i) {
        Napi::Value v = pathsArr.Get(i);
        if (env.IsExceptionPending()) {
            return env.Undefined();
        }
        if (!v.IsString()) {
            Napi::TypeError::New(env, "All paths in batch must be strings").ThrowAsJavaScriptException();
            return env.Null();
        }
        std::string p = v.As<Napi::String>().Utf8Value();
        if (p.find('\0') != std::string::npos) {
            Napi::TypeError::New(env, "Path must be a string without null bytes").ThrowAsJavaScriptException();
            return env.Null();
        }
        job->items[i].path = std::move(p);
        job->items[i].target_shard = static_cast<uint32_t>((static_cast<uint64_t>(i) * SHARD_COUNT) / n);
    }

    ctx->active_requests += n;
    ctx->stats.total_requests += n;
    if (ctx->active_requests > ctx->stats.peak_in_flight) {
        ctx->stats.peak_in_flight = ctx->active_requests;
    }

    Napi::Promise promise = job->deferred.Promise();
    ctx->shard_pool->Submit(job.release());
    return promise;
}

Napi::Value ReadlinkBatchUring(const Napi::CallbackInfo& info) {
    return PosixPathBatchCommon(info, POSIX_OP_READLINK_BATCH, "readlink");
}

Napi::Value RealpathBatchUring(const Napi::CallbackInfo& info) {
    return PosixPathBatchCommon(info, POSIX_OP_REALPATH_BATCH, "realpath");
}

#endif // URING_FS_INTERNAL_NAPI_OPS_POSIX_HPP

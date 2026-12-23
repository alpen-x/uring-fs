#ifndef URING_FS_INTERNAL_NAPI_OPS_POSIX_HPP
#define URING_FS_INTERNAL_NAPI_OPS_POSIX_HPP

#include "io_request_builder.hpp"
#include "napi_ops_batch.hpp"

[[nodiscard]] static inline std::unique_ptr<ShardedBatchJob> CreatePosixJob(
    Napi::Env env,
    PosixOffloadOp op,
    const char* syscall_name
) {
    RingContext* ctx = GetContext(env);
    if (!EnsureCredentialsSafe(ctx) || !ctx->shard_pool || !ctx->shard_pool->IsReady()) {
        return nullptr;
    }
    auto job = std::make_unique<ShardedBatchJob>(env, BatchPosixPayload{});
    auto& pp = job->posix_payload();
    pp.op = op;
    pp.syscall_name = syscall_name;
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
    ctx->RecordBatchSubmission(1);
    Napi::Promise promise = job->deferred.Promise();
    ctx->shard_pool->SubmitSingleShard(job.release(), shard_id);
    return promise;
}

template <typename ValidateFn, typename FillFn>
static inline Napi::Value SubmitPosixPathOp(
    const Napi::CallbackInfo& info,
    PosixOffloadOp op,
    const char* syscall_name,
    const char* path_arg_name,
    ValidateFn&& validate_fn,
    FillFn&& fill_fn
) {
    Napi::Env env = info.Env();
    auto parsedPath = ParsePathArg(info, 0, path_arg_name);
    if (!parsedPath) return env.Null();
    if (!validate_fn(env)) return env.Null();
    std::string p = std::move(*parsedPath);
    auto job = CreatePosixJob(env, op, syscall_name);
    if (!job) return RejectPosixUnavailable(env, syscall_name, p);
    auto& pp = job->posix_payload();
    pp.path = std::move(p);
    fill_fn(pp);
    uint32_t shard = Fnv1aShard(pp.path);
    return DispatchPosixJob(env, std::move(job), shard);
}

template <typename FillFn>
static inline Napi::Value SubmitPosixFdOp(
    const Napi::CallbackInfo& info,
    size_t min_args,
    const char* err_msg,
    PosixOffloadOp op,
    const char* syscall_name,
    FillFn&& fill_fn
) {
    Napi::Env env = info.Env();
    if (info.Length() < min_args) {
        Napi::TypeError::New(env, err_msg).ThrowAsJavaScriptException();
        return env.Null();
    }
    for (size_t i = 0; i < min_args; ++i) {
        if (!info[i].IsNumber()) {
            Napi::TypeError::New(env, err_msg).ThrowAsJavaScriptException();
            return env.Null();
        }
    }
    int32_t fd = info[0].As<Napi::Number>().Int32Value();
    auto job = CreatePosixJob(env, op, syscall_name);
    if (!job) return RejectPosixUnavailable(env, syscall_name);
    auto& pp = job->posix_payload();
    pp.fd = fd;
    fill_fn(pp);
    return DispatchPosixJob(env, std::move(job), static_cast<uint32_t>(fd >= 0 ? fd : 0) % SHARD_COUNT);
}

static Napi::Value TruncateUring(const Napi::CallbackInfo& info) {
    int64_t len = (info.Length() >= 2 && info[1].IsNumber()) ? info[1].As<Napi::Number>().Int64Value() : 0;
    return SubmitPosixPathOp(
        info, PosixOffloadOp::Truncate, "truncate", "path",
        [](Napi::Env) { return true; },
        [len](BatchPosixPayload& pp) { pp.len = len > 0 ? len : 0; }
    );
}

static Napi::Value FhTruncateUring(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    if (info.Length() < 1 || !info[0].IsNumber()) {
        Napi::TypeError::New(env, "Expected (fd: number, len?: number) or (fd: number, slot: number, len?: number)").ThrowAsJavaScriptException();
        return env.Null();
    }
    int32_t fd = info[0].As<Napi::Number>().Int32Value();
    int32_t slot = -1;
    int64_t len = 0;
    if (info.Length() >= 3) {
        slot = info[1].IsNumber() ? info[1].As<Napi::Number>().Int32Value() : -1;
        len = info[2].IsNumber() ? info[2].As<Napi::Number>().Int64Value() : 0;
    } else if (info.Length() >= 2 && info[1].IsNumber()) {
        len = info[1].As<Napi::Number>().Int64Value();
    }
    int64_t valid_len = len > 0 ? len : 0;

    RingContext* ctx = GetContext(env);
    bool use_ring_ftruncate = ctx && ctx->ring_supported && (
        ctx->ftruncate_supported
#ifdef URING_FS_ENABLE_FAULT_INJECTION
        || ctx->fault_injection.force_ftruncate_opcode
#endif
    );
    if (use_ring_ftruncate && EnsureCredentialsSafe(ctx)) {
        if (slot >= 0 && !ctx->direct_slots.IsValidHandleSlot(slot)) {
            Napi::Promise::Deferred d = Napi::Promise::Deferred::New(env);
            d.Reject(CreateErrnoError(env, EBADF, "ftruncate", ""));
            return d.Promise();
        }
        return IORequestBuilder::ForHandle(ctx, env, OP_FH_FTRUNCATE, STAGE_FTRUNCATE, fd, slot)
            .WithRange(static_cast<uint64_t>(valid_len), 0)
            .DispatchHandle();
    }

    auto job = CreatePosixJob(env, PosixOffloadOp::Ftruncate, "ftruncate");
    if (!job) return RejectPosixUnavailable(env, "ftruncate");
    auto& pp = job->posix_payload();
    pp.fd = fd;
    pp.len = valid_len;
    return DispatchPosixJob(env, std::move(job), static_cast<uint32_t>(fd >= 0 ? fd : 0) % SHARD_COUNT);
}

static Napi::Value ReadlinkUring(const Napi::CallbackInfo& info) {
    bool ret_buf = (info.Length() >= 2 && info[1].IsBoolean()) && info[1].As<Napi::Boolean>().Value();
    return SubmitPosixPathOp(
        info, PosixOffloadOp::Readlink, "readlink", "path",
        [](Napi::Env) { return true; },
        [ret_buf](BatchPosixPayload& pp) { pp.return_buffer = ret_buf; }
    );
}

static Napi::Value RealpathUring(const Napi::CallbackInfo& info) {
    bool ret_buf = (info.Length() >= 2 && info[1].IsBoolean()) && info[1].As<Napi::Boolean>().Value();
    return SubmitPosixPathOp(
        info, PosixOffloadOp::Realpath, "realpath", "path",
        [](Napi::Env) { return true; },
        [ret_buf](BatchPosixPayload& pp) { pp.return_buffer = ret_buf; }
    );
}

static Napi::Value ChmodUring(const Napi::CallbackInfo& info) {
    return SubmitPosixPathOp(
        info, PosixOffloadOp::Chmod, "chmod", "path",
        [&](Napi::Env env) {
            if (info.Length() < 2 || !info[1].IsNumber()) {
                Napi::TypeError::New(env, "Expected (path: string, mode: number)").ThrowAsJavaScriptException();
                return false;
            }
            return true;
        },
        [&](BatchPosixPayload& pp) { pp.mode = static_cast<mode_t>(info[1].As<Napi::Number>().Uint32Value()); }
    );
}

static Napi::Value FhChmodUring(const Napi::CallbackInfo& info) {
    return SubmitPosixFdOp(info, 2, "Expected (fd: number, mode: number)", PosixOffloadOp::Fchmod, "fchmod",
        [&](BatchPosixPayload& pp) { pp.mode = static_cast<mode_t>(info[1].As<Napi::Number>().Uint32Value()); });
}

static inline Napi::Value ChownPathCommon(const Napi::CallbackInfo& info, PosixOffloadOp op, const char* sys) {
    return SubmitPosixPathOp(
        info, op, sys, "path",
        [&](Napi::Env env) {
            if (info.Length() < 3 || !info[1].IsNumber() || !info[2].IsNumber()) {
                Napi::TypeError::New(env, "Expected (path: string, uid: number, gid: number)").ThrowAsJavaScriptException();
                return false;
            }
            return true;
        },
        [&](BatchPosixPayload& pp) {
            pp.uid = static_cast<uid_t>(info[1].As<Napi::Number>().Uint32Value());
            pp.gid = static_cast<gid_t>(info[2].As<Napi::Number>().Uint32Value());
        }
    );
}

static Napi::Value ChownUring(const Napi::CallbackInfo& info) { return ChownPathCommon(info, PosixOffloadOp::Chown, "chown"); }
static Napi::Value LchownUring(const Napi::CallbackInfo& info) { return ChownPathCommon(info, PosixOffloadOp::Lchown, "lchown"); }

static Napi::Value FhChownUring(const Napi::CallbackInfo& info) {
    return SubmitPosixFdOp(info, 3, "Expected (fd: number, uid: number, gid: number)", PosixOffloadOp::Fchown, "fchown",
        [&](BatchPosixPayload& pp) {
            pp.uid = static_cast<uid_t>(info[1].As<Napi::Number>().Uint32Value());
            pp.gid = static_cast<gid_t>(info[2].As<Napi::Number>().Uint32Value());
        });
}

static inline Napi::Value UtimesPathCommon(const Napi::CallbackInfo& info, PosixOffloadOp op, const char* sys) {
    return SubmitPosixPathOp(
        info, op, sys, "path",
        [&](Napi::Env env) {
            if (info.Length() < 3 || !info[1].IsNumber() || !info[2].IsNumber()) {
                Napi::TypeError::New(env, "Expected (path: string, atimeSec: number, mtimeSec: number)").ThrowAsJavaScriptException();
                return false;
            }
            return true;
        },
        [&](BatchPosixPayload& pp) {
            pp.atime_sec = info[1].As<Napi::Number>().DoubleValue();
            pp.mtime_sec = info[2].As<Napi::Number>().DoubleValue();
        }
    );
}

static Napi::Value UtimesUring(const Napi::CallbackInfo& info) { return UtimesPathCommon(info, PosixOffloadOp::Utimes, "utime"); }
static Napi::Value LutimesUring(const Napi::CallbackInfo& info) { return UtimesPathCommon(info, PosixOffloadOp::Lutimes, "lutime"); }

static Napi::Value FhUtimesUring(const Napi::CallbackInfo& info) {
    return SubmitPosixFdOp(info, 3, "Expected (fd: number, atimeSec: number, mtimeSec: number)", PosixOffloadOp::Futimes, "futime",
        [&](BatchPosixPayload& pp) {
            pp.atime_sec = info[1].As<Napi::Number>().DoubleValue();
            pp.mtime_sec = info[2].As<Napi::Number>().DoubleValue();
        });
}

static Napi::Value MkdtempUring(const Napi::CallbackInfo& info) {
    bool ret_buf = (info.Length() >= 2 && info[1].IsBoolean()) && info[1].As<Napi::Boolean>().Value();
    return SubmitPosixPathOp(
        info, PosixOffloadOp::Mkdtemp, "mkdtemp", "prefix",
        [](Napi::Env) { return true; },
        [ret_buf](BatchPosixPayload& pp) { pp.return_buffer = ret_buf; }
    );
}

static Napi::Value RmUring(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    auto parsedPath = ParsePathArg(info, 0, "path");
    if (!parsedPath) return env.Null();
    std::string p = std::move(*parsedPath);
    auto job = CreatePosixJob(env, PosixOffloadOp::Rm, "rm");
    if (!job) return RejectPosixUnavailable(env, "rm", p);
    auto& pp = job->posix_payload();
    pp.path = std::move(p);
    pp.recursive = (info.Length() >= 2 && info[1].IsBoolean()) && info[1].As<Napi::Boolean>().Value();
    pp.force = (info.Length() >= 3 && info[2].IsBoolean()) && info[2].As<Napi::Boolean>().Value();
    if (pp.recursive) {
        RingContext* ctx = GetContext(env);
        job->walk = std::make_unique<ParallelWalkState>();
        return SubmitAllShardsJob(ctx, std::move(job));
    }
    uint32_t shard = Fnv1aShard(pp.path);
    return DispatchPosixJob(env, std::move(job), shard);
}

static Napi::Value MkdirRecursiveUring(const Napi::CallbackInfo& info) {
    mode_t mode = (info.Length() >= 2 && info[1].IsNumber())
        ? static_cast<mode_t>(info[1].As<Napi::Number>().Uint32Value())
        : 0777;
    return SubmitPosixPathOp(
        info, PosixOffloadOp::MkdirRecursive, "mkdir", "path",
        [](Napi::Env) { return true; },
        [mode](BatchPosixPayload& pp) { pp.mode = mode; }
    );
}

static inline Napi::Value PosixPathBatchCommon(const Napi::CallbackInfo& info, PosixOffloadOp op, const char* sys) {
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
    auto job = std::make_unique<ShardedBatchJob>(env, BatchPosixPayload{});
    auto& pp = job->posix_payload();
    pp.op = op;
    pp.syscall_name = sys;
    job->active_req_weight = n;
    if (!ParseBatchPathsArray(env, pathsArr, n, job.get(), "All paths in batch must be strings")) {
        return env.IsExceptionPending() ? env.Undefined() : env.Null();
    }
    return SubmitAllShardsJob(ctx, std::move(job));
}

static Napi::Value ReadlinkBatchUring(const Napi::CallbackInfo& info) { return PosixPathBatchCommon(info, PosixOffloadOp::ReadlinkBatch, "readlink"); }
static Napi::Value RealpathBatchUring(const Napi::CallbackInfo& info) { return PosixPathBatchCommon(info, PosixOffloadOp::RealpathBatch, "realpath"); }

#endif // URING_FS_INTERNAL_NAPI_OPS_POSIX_HPP

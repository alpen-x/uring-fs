#ifndef URING_FS_INTERNAL_NAPI_OPS_BATCH_HPP
#define URING_FS_INTERNAL_NAPI_OPS_BATCH_HPP

#include "napi_ops_path.hpp"
#include <cmath>
#include <limits>

static inline Napi::Value SubmitAllShardsJob(RingContext* ctx, std::unique_ptr<ShardedBatchJob> job) {
    ctx->RecordBatchSubmission(job->active_req_weight);
    Napi::Promise promise = job->deferred.Promise();
    ctx->shard_pool->Submit(job.release());
    return promise;
}

static Napi::Value IsShardPoolAvailable(const Napi::CallbackInfo& info) {
    RingContext* ctx = GetContext(info.Env());
    bool avail = ctx && ctx->ring_supported && ctx->shard_pool && ctx->shard_pool->IsReady();
#ifdef URING_FS_ENABLE_FAULT_INJECTION
    if (ctx && ctx->fault_injection.active) {
        avail = false;
    }
#endif
    return Napi::Boolean::New(info.Env(), avail);
}

[[nodiscard]] static inline bool ParseBatchBeneathArgs(
    Napi::Env env,
    const Napi::CallbackInfo& info,
    size_t fd_idx,
    size_t flags_idx,
    ShardedBatchJob* job,
    bool allow_minus1_sentinel
) {
    if (info.Length() <= fd_idx || info[fd_idx].IsUndefined() || info[fd_idx].IsNull()) {
        return true;
    }
    if (!info[fd_idx].IsNumber()) {
        Napi::TypeError::New(env, "Batch beneath dirFd must be a number").ThrowAsJavaScriptException();
        return false;
    }
    double raw_fd = info[fd_idx].As<Napi::Number>().DoubleValue();
    if (!std::isfinite(raw_fd) || std::trunc(raw_fd) != raw_fd ||
        raw_fd < -1.0 || raw_fd > static_cast<double>(std::numeric_limits<int32_t>::max())) {
        Napi::RangeError::New(env, "Batch beneath dirFd must be an integer >= -1").ThrowAsJavaScriptException();
        return false;
    }
    int32_t dirFd = static_cast<int32_t>(raw_fd);
    int64_t rFlags = 0;
    if (info.Length() > flags_idx && !info[flags_idx].IsUndefined() && !info[flags_idx].IsNull()) {
        if (!info[flags_idx].IsNumber()) {
            Napi::TypeError::New(env, "Batch resolveFlags must be a number").ThrowAsJavaScriptException();
            return false;
        }
        double raw_flags = info[flags_idx].As<Napi::Number>().DoubleValue();
        if (!std::isfinite(raw_flags) || std::trunc(raw_flags) != raw_flags ||
            raw_flags < 0.0 || raw_flags > 9007199254740991.0) {
            Napi::RangeError::New(env, "Batch resolveFlags must be a non-negative safe integer").ThrowAsJavaScriptException();
            return false;
        }
        rFlags = static_cast<int64_t>(raw_flags);
    }
    if (allow_minus1_sentinel && dirFd == -1 && rFlags == 0) {
        return true;
    }
    if (dirFd < 0 || rFlags < 0) {
        Napi::RangeError::New(env, "Batch beneath dirFd and resolveFlags must be >= 0").ThrowAsJavaScriptException();
        return false;
    }
    job->dir_fd = dirFd;
    job->use_openat2 = true;
    job->resolve_flags = EnforceResolveConfinement(static_cast<uint64_t>(rFlags));
    return true;
}

static Napi::Value ReadFilesBatchUring(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    if (info.Length() < 1 || !info[0].IsArray()) {
        Napi::TypeError::New(env, "Expected arguments: (paths: string[], optimisticReadSize?: number)").ThrowAsJavaScriptException();
        return env.Null();
    }
    Napi::Array pathsArr = info[0].As<Napi::Array>();
    uint32_t n = pathsArr.Length();
    if (n > MAX_BATCH_ITEMS) {
        Napi::RangeError::New(env, "readFilesBatch exceeds maximum batch size of 65536 items").ThrowAsJavaScriptException();
        return env.Null();
    }

    RingContext* ctx = GetContext(env);
    if (!EnsureCredentialsSafe(ctx) || !ctx->shard_pool || !ctx->shard_pool->IsReady()) {
        Napi::Promise::Deferred deferred = Napi::Promise::Deferred::New(env);
        deferred.Reject(CreateErrnoError(env, EPERM, "io_uring", ""));
        return deferred.Promise();
    }

    size_t opt_size = ctx->default_optimistic_read_size;
    if (info.Length() >= 2 && info[1].IsNumber()) {
        opt_size = ClampOptimisticSize(info[1].As<Napi::Number>().Int64Value());
    }

    auto job = std::make_unique<ShardedBatchJob>(env, BatchReadPayload{});
    job->active_req_weight = n;
    job->read_payload().optimistic_read_size = opt_size;
    if (!ParseBatchBeneathArgs(env, info, 2, 3, job.get(), false)) {
        return env.Null();
    }
    if (n == 0) {
        Napi::Array slabs = Napi::Array::New(env, SHARD_COUNT);
        if (env.IsExceptionPending()) return env.Undefined();
        for (uint32_t s = 0; s < SHARD_COUNT; ++s) slabs.Set(s, env.Null());
        Napi::Object out = Napi::Object::New(env);
        if (env.IsExceptionPending()) return env.Undefined();
        Napi::Float64Array meta = Napi::Float64Array::New(env, 0);
        if (env.IsExceptionPending()) return env.Undefined();
        out.Set("slabs", slabs);
        out.Set("meta", meta);
        job->deferred.Resolve(out);
        return job->deferred.Promise();
    }
    if (!ParseBatchPathsArray(env, pathsArr, n, job.get(), "All paths in readFilesBatch must be strings")) {
        return env.IsExceptionPending() ? env.Undefined() : env.Null();
    }

    return SubmitAllShardsJob(ctx, std::move(job));
}

static Napi::Value WriteFilesBatchUring(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    if (info.Length() < 2 || !info[0].IsArray() || !info[1].IsArray()) {
        Napi::TypeError::New(env, "Expected arguments: (paths: string[], payloads: (string|ArrayBufferView)[], flags?, mode?, flush?)").ThrowAsJavaScriptException();
        return env.Null();
    }
    Napi::Array pathsArr = info[0].As<Napi::Array>();
    Napi::Array payloadsArr = info[1].As<Napi::Array>();
    uint32_t n = pathsArr.Length();
    if (payloadsArr.Length() != n) {
        Napi::TypeError::New(env, "paths and payloads arrays must have equal length").ThrowAsJavaScriptException();
        return env.Null();
    }
    if (n > MAX_BATCH_ITEMS) {
        Napi::RangeError::New(env, "writeFilesBatch exceeds maximum batch size of 65536 items").ThrowAsJavaScriptException();
        return env.Null();
    }

    int openFlags = (info.Length() >= 3 && info[2].IsNumber())
        ? info[2].As<Napi::Number>().Int32Value()
        : (O_WRONLY | O_CREAT | O_TRUNC);
    mode_t mode = (info.Length() >= 4 && info[3].IsNumber())
        ? static_cast<mode_t>(info[3].As<Napi::Number>().Uint32Value())
        : 0666;
    bool flushAfterWrite = (info.Length() >= 5 && info[4].IsBoolean())
        ? info[4].As<Napi::Boolean>().Value()
        : false;
    bool atomicWrite = (info.Length() >= 8 && info[7].IsBoolean())
        ? info[7].As<Napi::Boolean>().Value()
        : false;

    RingContext* ctx = GetContext(env);
    if (!EnsureCredentialsSafe(ctx) || !ctx->shard_pool || !ctx->shard_pool->IsReady()) {
        Napi::Promise::Deferred deferred = Napi::Promise::Deferred::New(env);
        deferred.Reject(CreateErrnoError(env, EPERM, "io_uring", ""));
        return deferred.Promise();
    }

    auto job = std::make_unique<ShardedBatchJob>(env, BatchWritePayload{});
    auto& wp = job->write_payload();
    job->active_req_weight = n;
    wp.open_flags = openFlags;
    wp.mode = mode;
    wp.flush_after_write = flushAfterWrite;
    wp.atomic_write = atomicWrite;
    if (!ParseBatchBeneathArgs(env, info, 5, 6, job.get(), true)) {
        return env.Null();
    }
    if (n == 0) {
        job->deferred.Resolve(env.Null());
        return job->deferred.Promise();
    }
    job->items.resize(n);

    size_t total_write_bytes = 0;
    for (uint32_t i = 0; i < n; ++i) {
        Napi::Value pv = pathsArr.Get(i);
        if (env.IsExceptionPending()) {
            return env.Undefined();
        }
        Napi::Value dv = payloadsArr.Get(i);
        if (env.IsExceptionPending()) {
            return env.Undefined();
        }
        if (!pv.IsString()) {
            Napi::TypeError::New(env, "All paths in writeFilesBatch must be strings").ThrowAsJavaScriptException();
            return env.Null();
        }
        auto parsedPath = ParsePathValue(env, pv, "path");
        if (!parsedPath) {
            return env.Null();
        }
        BatchFileItem& item = job->items[i];
        item.path = std::move(*parsedPath);
        item.target_shard = Fnv1aShard(item.path);

        if (dv.IsString()) {
            item.owned_utf8 = dv.As<Napi::String>().Utf8Value();
            if (item.owned_utf8.size() > MAX_BATCH_WRITE_BYTES - total_write_bytes) {
                Napi::RangeError::New(env, "writeFilesBatch total payload exceeds maximum 256 MiB limit").ThrowAsJavaScriptException();
                return env.Null();
            }
            total_write_bytes += item.owned_utf8.size();
            item.write_ptr = item.owned_utf8.data();
            item.write_len = item.owned_utf8.size();
        } else {
            char* ptr = nullptr;
            size_t len = 0;
            if (!ExtractArrayBufferView(dv, &ptr, &len)) {
                if (dv.IsTypedArray() || dv.IsDataView()) {
                    ThrowDetachedViewError(env);
                } else {
                    Napi::TypeError::New(env, "Payload must be a string or ArrayBufferView").ThrowAsJavaScriptException();
                }
                return env.Null();
            }
            if (len > MAX_BATCH_WRITE_BYTES - total_write_bytes) {
                Napi::RangeError::New(env, "writeFilesBatch total payload exceeds maximum 256 MiB limit").ThrowAsJavaScriptException();
                return env.Null();
            }
            total_write_bytes += len;
            item.write_len = len;
            if (!wp.write_staging.Append(ptr, len, &item.slab_offset)) {
                Napi::RangeError::New(env, "writeFilesBatch failed to stage payload bytes").ThrowAsJavaScriptException();
                return env.Null();
            }
        }
    }

    for (uint32_t i = 0; i < n; ++i) {
        BatchFileItem& item = job->items[i];
        if (item.owned_utf8.empty()) {
            item.write_ptr = (wp.write_staging.len > 0 && item.write_len > 0)
                ? (wp.write_staging.data + item.slab_offset)
                : "";
        }
    }

    return SubmitAllShardsJob(ctx, std::move(job));
}

static Napi::Value StatFilesBatchUring(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    if (info.Length() < 1 || !info[0].IsArray()) {
        Napi::TypeError::New(env, "Expected arguments: (paths: string[], isLstat?: boolean, dirFd?: number, resolveFlags?: number)").ThrowAsJavaScriptException();
        return env.Null();
    }
    Napi::Array pathsArr = info[0].As<Napi::Array>();
    uint32_t n = pathsArr.Length();
    if (n > MAX_BATCH_ITEMS) {
        Napi::RangeError::New(env, "statFilesBatch exceeds maximum batch size of 65536 items").ThrowAsJavaScriptException();
        return env.Null();
    }

    RingContext* ctx = GetContext(env);
    if (!EnsureCredentialsSafe(ctx) || !ctx->shard_pool || !ctx->shard_pool->IsReady()) {
        Napi::Promise::Deferred deferred = Napi::Promise::Deferred::New(env);
        deferred.Reject(CreateErrnoError(env, EPERM, "io_uring", ""));
        return deferred.Promise();
    }

    bool isLstat = (info.Length() >= 2 && info[1].IsBoolean()) && info[1].As<Napi::Boolean>().Value();
    auto job = std::make_unique<ShardedBatchJob>(env, BatchStatxPayload{});
    auto& sp = job->statx_payload();
    sp.is_lstat = isLstat;
    job->active_req_weight = n;
    if (!ParseBatchBeneathArgs(env, info, 2, 3, job.get(), false)) {
        return env.Null();
    }
    if (n == 0) {
        Napi::Float64Array empty = Napi::Float64Array::New(env, 0);
        if (env.IsExceptionPending()) return env.Undefined();
        job->deferred.Resolve(empty);
        return job->deferred.Promise();
    }
    sp.stat_packed.assign(static_cast<size_t>(n) * STAT_PACKED_STRIDE, 0.0);
    if (!ParseBatchPathsArray(env, pathsArr, n, job.get(), "All paths in statFilesBatch must be strings")) {
        return env.IsExceptionPending() ? env.Undefined() : env.Null();
    }

    return SubmitAllShardsJob(ctx, std::move(job));
}

static Napi::Value ReaddirBatchUring(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    auto dirPath = ParsePathArg(info, 0, "dirPath");
    if (!dirPath) {
        return env.Null();
    }

    RingContext* ctx = GetContext(env);
    if (!EnsureCredentialsSafe(ctx) || !ctx->shard_pool || !ctx->shard_pool->IsReady()) {
        Napi::Promise::Deferred deferred = Napi::Promise::Deferred::New(env);
        deferred.Reject(CreateErrnoError(env, EPERM, "io_uring", *dirPath));
        return deferred.Promise();
    }

    auto job = std::make_unique<ShardedBatchJob>(env, BatchReaddirPayload{});
    auto& rp = job->readdir_payload();
    rp.dir_path = std::move(*dirPath);
    rp.with_types = (info.Length() >= 2 && info[1].IsBoolean()) && info[1].As<Napi::Boolean>().Value();
    rp.with_stat = (info.Length() >= 3 && info[2].IsBoolean()) && info[2].As<Napi::Boolean>().Value();
    rp.recursive = (info.Length() >= 4 && info[3].IsBoolean()) && info[3].As<Napi::Boolean>().Value();
    rp.buffer_names = (info.Length() >= 5 && info[4].IsBoolean()) && info[4].As<Napi::Boolean>().Value();
    job->active_req_weight = 1;

    if (rp.recursive) {
        job->walk = std::make_unique<ParallelWalkState>();
        return SubmitAllShardsJob(ctx, std::move(job));
    }
    ctx->RecordBatchSubmission(1);
    Napi::Promise promise = job->deferred.Promise();
    uint32_t targetShard = Fnv1aShard(rp.dir_path);
    ctx->shard_pool->SubmitSingleShard(job.release(), targetShard);
    return promise;
}

#endif // URING_FS_INTERNAL_NAPI_OPS_BATCH_HPP

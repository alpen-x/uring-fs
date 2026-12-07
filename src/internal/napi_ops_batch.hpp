#ifndef URING_FS_INTERNAL_NAPI_OPS_BATCH_HPP
#define URING_FS_INTERNAL_NAPI_OPS_BATCH_HPP

#include "napi_ops_path.hpp"

Napi::Value IsShardPoolAvailable(const Napi::CallbackInfo& info) {
    RingContext* ctx = GetContext(info.Env());
    bool avail = ctx && ctx->ring_supported && ctx->shard_pool && ctx->shard_pool->IsReady();
#ifdef URING_FS_ENABLE_FAULT_INJECTION
    if (ctx && ctx->fault_injection.active) {
        avail = false;
    }
#endif
    return Napi::Boolean::New(info.Env(), avail);
}

Napi::Value ReadFilesBatchUring(const Napi::CallbackInfo& info) {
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
        int64_t raw_opt = info[1].As<Napi::Number>().Int64Value();
        opt_size = raw_opt > 0 ? static_cast<size_t>(raw_opt) : 0;
        if (opt_size > MAX_IO_CHUNK) opt_size = MAX_IO_CHUNK;
    }

    ShardedBatchJob* job = new ShardedBatchJob(env);
    job->is_write = false;
    job->optimistic_read_size = opt_size;
    job->items.resize(n);

    for (uint32_t i = 0; i < n; ++i) {
        Napi::Value v = pathsArr.Get(i);
        if (env.IsExceptionPending()) {
            delete job;
            return env.Undefined();
        }
        if (!v.IsString()) {
            delete job;
            Napi::TypeError::New(env, "All paths in readFilesBatch must be strings").ThrowAsJavaScriptException();
            return env.Null();
        }
        std::string p = v.As<Napi::String>().Utf8Value();
        if (p.find('\0') != std::string::npos) {
            delete job;
            Napi::TypeError::New(env, "Path must be a string without null bytes").ThrowAsJavaScriptException();
            return env.Null();
        }
        job->items[i].path = std::move(p);
        job->items[i].target_shard = (n > 0)
            ? static_cast<uint32_t>((static_cast<uint64_t>(i) * SHARD_COUNT) / n)
            : 0U;
    }

    ctx->active_requests += n;
    ctx->stats.total_requests += n;
    if (ctx->active_requests > ctx->stats.peak_in_flight) {
        ctx->stats.peak_in_flight = ctx->active_requests;
    }

    Napi::Promise promise = job->deferred.Promise();
    ctx->shard_pool->Submit(job);
    return promise;
}

Napi::Value WriteFilesBatchUring(const Napi::CallbackInfo& info) {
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

    RingContext* ctx = GetContext(env);
    if (!EnsureCredentialsSafe(ctx) || !ctx->shard_pool || !ctx->shard_pool->IsReady()) {
        Napi::Promise::Deferred deferred = Napi::Promise::Deferred::New(env);
        deferred.Reject(CreateErrnoError(env, EPERM, "io_uring", ""));
        return deferred.Promise();
    }

    ShardedBatchJob* job = new ShardedBatchJob(env);
    job->is_write = true;
    job->open_flags = openFlags;
    job->mode = mode;
    job->flush_after_write = flushAfterWrite;
    job->items.resize(n);

    size_t total_write_bytes = 0;
    for (uint32_t i = 0; i < n; ++i) {
        Napi::Value pv = pathsArr.Get(i);
        if (env.IsExceptionPending()) {
            delete job;
            return env.Undefined();
        }
        Napi::Value dv = payloadsArr.Get(i);
        if (env.IsExceptionPending()) {
            delete job;
            return env.Undefined();
        }
        if (!pv.IsString()) {
            delete job;
            Napi::TypeError::New(env, "All paths in writeFilesBatch must be strings").ThrowAsJavaScriptException();
            return env.Null();
        }
        std::string p = pv.As<Napi::String>().Utf8Value();
        if (p.find('\0') != std::string::npos) {
            delete job;
            Napi::TypeError::New(env, "Path must be a string without null bytes").ThrowAsJavaScriptException();
            return env.Null();
        }
        BatchFileItem& item = job->items[i];
        item.path = std::move(p);
        item.target_shard = Fnv1aShard(item.path);

        if (dv.IsString()) {
            item.owned_utf8 = dv.As<Napi::String>().Utf8Value();
            if (item.owned_utf8.size() > MAX_BATCH_WRITE_BYTES - total_write_bytes) {
                delete job;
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
                delete job;
                if (dv.IsTypedArray() || dv.IsDataView()) {
                    ThrowDetachedViewError(env);
                } else {
                    Napi::TypeError::New(env, "Payload must be a string or ArrayBufferView").ThrowAsJavaScriptException();
                }
                return env.Null();
            }
            if (len > MAX_BATCH_WRITE_BYTES - total_write_bytes) {
                delete job;
                Napi::RangeError::New(env, "writeFilesBatch total payload exceeds maximum 256 MiB limit").ThrowAsJavaScriptException();
                return env.Null();
            }
            total_write_bytes += len;
            item.owned_utf8.assign(ptr, len);
            item.write_ptr = item.owned_utf8.data();
            item.write_len = len;
        }
    }

    ctx->active_requests += n;
    ctx->stats.total_requests += n;
    if (ctx->active_requests > ctx->stats.peak_in_flight) {
        ctx->stats.peak_in_flight = ctx->active_requests;
    }

    Napi::Promise promise = job->deferred.Promise();
    ctx->shard_pool->Submit(job);
    return promise;
}

#endif // URING_FS_INTERNAL_NAPI_OPS_BATCH_HPP

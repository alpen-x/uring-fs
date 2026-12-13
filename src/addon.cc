#include "internal/uring_compat.hpp"
#include "internal/ring_types.hpp"
#include "internal/ring_state.hpp"
#include "internal/scheduler.hpp"
#include "internal/completions_linked.hpp"
#include "internal/completions_stages.hpp"
#include "internal/ring_loop.hpp"
#include "internal/cancel_ops.hpp"
#include "internal/napi_ops_path.hpp"
#include "internal/openat2_ops.hpp"
#include "internal/napi_ops_batch.hpp"
#include "internal/napi_ops_posix.hpp"
#include "internal/napi_ops_handle.hpp"

Napi::Value IsSupported(const Napi::CallbackInfo& info) {
    RingContext* ctx = GetContext(info.Env());
    return Napi::Boolean::New(info.Env(), ctx && ctx->ring_supported);
}

Napi::Value GetUnsupportedReason(const Napi::CallbackInfo& info) {
    RingContext* ctx = GetContext(info.Env());
    return Napi::String::New(info.Env(), ctx ? ctx->unsupported_reason : std::string("Context uninitialized"));
}

#ifdef URING_FS_ENABLE_FAULT_INJECTION
Napi::Value SetFaultInjection(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    RingContext* ctx = GetContext(env);
    if (!ctx) return env.Null();

    FaultInjectionConfig next;
    if (info.Length() >= 1 && !info[0].IsNull() && !info[0].IsUndefined()) {
        if (!info[0].IsObject()) {
            Napi::TypeError::New(env, "Expected an options object for setFaultInjection").ThrowAsJavaScriptException();
            return env.Null();
        }
        Napi::Object opts = info[0].As<Napi::Object>();
        auto get_int = [&](const char* key, int& out_val) -> bool {
            if (!opts.Has(key)) return !env.IsExceptionPending();
            if (env.IsExceptionPending()) return false;
            Napi::Value v = opts.Get(key);
            if (env.IsExceptionPending()) return false;
            if (v.IsNumber()) {
                int32_t val = v.As<Napi::Number>().Int32Value();
                out_val = val > 0 ? val : 0;
            }
            return !env.IsExceptionPending();
        };
        if (!get_int("nextCqe1Errno", next.next_cqe1_errno) ||
            !get_int("nextWriteShortBytes", next.next_write_short_bytes) ||
            !get_int("nextPair2ShortBytes", next.next_pair2_short_bytes) ||
            !get_int("nextReadAtShortBytes", next.next_read_at_short_bytes)) {
            return env.Undefined();
        }
        if (opts.Has("nextWriteZero")) {
            if (env.IsExceptionPending()) return env.Undefined();
            Napi::Value v = opts.Get("nextWriteZero");
            if (env.IsExceptionPending()) return env.Undefined();
            if (v.IsBoolean()) {
                next.next_write_zero = v.As<Napi::Boolean>().Value();
            }
        }
    }
    next.UpdateActive();
    ctx->fault_injection = next;

    Napi::Object out = Napi::Object::New(env);
    out.Set("active", Napi::Boolean::New(env, ctx->fault_injection.active));
    out.Set("nextCqe1Errno", Napi::Number::New(env, ctx->fault_injection.next_cqe1_errno));
    out.Set("nextWriteShortBytes", Napi::Number::New(env, ctx->fault_injection.next_write_short_bytes));
    out.Set("nextWriteZero", Napi::Boolean::New(env, ctx->fault_injection.next_write_zero));
    out.Set("nextPair2ShortBytes", Napi::Number::New(env, ctx->fault_injection.next_pair2_short_bytes));
    out.Set("nextReadAtShortBytes", Napi::Number::New(env, ctx->fault_injection.next_read_at_short_bytes));
    return out;
}
#endif

Napi::Value SetRestrictionsConfig(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    if (info.Length() < 1 || !info[0].IsBoolean()) {
        Napi::TypeError::New(env, "Expected a boolean for setRestrictionsConfig").ThrowAsJavaScriptException();
        return env.Null();
    }
    RingContext* ctx = GetContext(env);
    if (!ctx) return Napi::Boolean::New(env, false);

    bool next_val = info[0].As<Napi::Boolean>().Value();
    if (ctx->restrictions_enabled_config != next_val || (ctx->ring_supported && ctx->ring_restrictions_supported != next_val)) {
        ctx->restrictions_enabled_config = next_val;
        if (ctx->ring_supported) {
            if (!ReinitIdleRing(ctx, false)) {
                ctx->restrictions_enabled_config = ctx->ring_restrictions_supported;
            }
        }
    }
    return Napi::Boolean::New(env, ctx->ring_restrictions_supported);
}

Napi::Value ProbeDisallowedOpcode(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    RingContext* ctx = GetContext(env);
    Napi::Object out = Napi::Object::New(env);
    if (!ctx || !ctx->ring_supported) {
        out.Set("restricted", Napi::Boolean::New(env, false));
        out.Set("blockedSocketErrno", Napi::Number::New(env, -ENOSYS));
        return out;
    }
    out.Set("restricted", Napi::Boolean::New(env, ctx->cached_probe_restricted));
    out.Set("blockedSocketErrno", Napi::Number::New(env, ctx->cached_probe_errno));
    return out;
}

Napi::Value GetRingStats(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    RingContext* ctx = GetContext(env);
    Napi::Object obj = Napi::Object::New(env);
    if (!ctx) return obj;

    obj.Set("supported", Napi::Boolean::New(env, ctx->ring_supported));
    obj.Set("queueDepth", Napi::Number::New(env, ctx->stats.queue_depth));
    obj.Set("activeRequests", Napi::Number::New(env, static_cast<double>(ctx->active_requests)));
    obj.Set("inFlightSqes", Napi::Number::New(env, ctx->in_flight_sqes));
    obj.Set("pendingOverflowQueue", Napi::Number::New(env, static_cast<double>(ctx->pending_queue.size() + ctx->pending_pair2_queue.size())));
    obj.Set("totalRequests", Napi::Number::New(env, static_cast<double>(ctx->stats.total_requests)));
    obj.Set("totalSqesPrepared", Napi::Number::New(env, static_cast<double>(ctx->stats.total_sqes_prepared)));
    obj.Set("totalSubmitSyscalls", Napi::Number::New(env, static_cast<double>(ctx->stats.total_submit_syscalls)));
    obj.Set("totalCqesReaped", Napi::Number::New(env, static_cast<double>(ctx->stats.total_cqes_reaped)));
    obj.Set("peakInFlight", Napi::Number::New(env, static_cast<double>(ctx->stats.peak_in_flight)));
    obj.Set("overflowQueued", Napi::Number::New(env, static_cast<double>(ctx->stats.overflow_queued)));
    obj.Set("credentialResets", Napi::Number::New(env, static_cast<double>(ctx->stats.credential_resets)));
    obj.Set("optimisticReadSize", Napi::Number::New(env, static_cast<double>(ctx->default_optimistic_read_size)));
    obj.Set("directFdsSupported", Napi::Boolean::New(env, ctx->direct_slots.supported));
    obj.Set("directFdTableSize", Napi::Number::New(env, DIRECT_FD_TABLE_SIZE));
    obj.Set("directFdsInUse", Napi::Number::New(env, static_cast<double>(ctx->direct_slots.InUse())));
    obj.Set("restrictionsSupported", Napi::Boolean::New(env, ctx->ring_restrictions_supported));
    obj.Set("allowedOpcodesCount", Napi::Number::New(env, ctx->restricted_opcodes_count));
    obj.Set("cqSize", Napi::Number::New(env, (ctx->ring_supported && ctx->ring.cq.kring_entries) ? static_cast<double>(*ctx->ring.cq.kring_entries) : 0.0));
    obj.Set("cqOverflows", Napi::Number::New(env, static_cast<double>(ctx->stats.cq_overflows)));
    obj.Set("cancelRequests", Napi::Number::New(env, static_cast<double>(ctx->stats.cancel_requests)));
    return obj;
}

static void AsyncCleanupModule(napi_async_cleanup_hook_handle handle, void* arg) {
    RingContext* ctx = static_cast<RingContext*>(arg);
    if (ctx) {
        ctx->Shutdown(ctx->napi_env_raw, handle);
    } else {
        napi_remove_async_cleanup_hook(handle);
    }
}

Napi::Object Init(Napi::Env env, Napi::Object exports) {
    RingContext* ctx = new RingContext();
    ctx->napi_env_raw = env;
    env.SetInstanceData<RingContext>(ctx);

    const char* env_restr = std::getenv("URING_FS_RESTRICTIONS");
    if (env_restr != nullptr && std::strcmp(env_restr, "0") == 0) {
        ctx->restrictions_enabled_config = false;
    }

    const uint32_t depth_attempts[] = { DEFAULT_QUEUE_DEPTH, MID_QUEUE_DEPTH, FALLBACK_QUEUE_DEPTH };
    uint32_t depth = DEFAULT_QUEUE_DEPTH;
    int ret = -EINVAL;
    for (uint32_t candidate : depth_attempts) {
        depth = candidate;
        ret = InitRingWithRestrictionsAndBestFlags(ctx, depth);
        if (ret == 0) {
            break;
        }
    }

    if (ret < 0) {
        ctx->ring_supported = false;
        ctx->unsupported_reason = std::string(uv_strerror(ret)) + " (errno " + std::to_string(-ret) + ")";
    } else {
        uv_loop_t* uv_loop = nullptr;
        if (napi_get_uv_event_loop(env, &uv_loop) != napi_ok || uv_loop == nullptr) {
            io_uring_queue_exit(&ctx->ring);
            ctx->direct_slots.Reset();
            ctx->ring_supported = false;
            ctx->unsupported_reason = "Failed to acquire libuv event loop";
        } else {
            ctx->ring_supported = true;
            ctx->stats.queue_depth = depth;
            ctx->ring_euid = geteuid();
            ctx->ring_egid = getegid();
            ctx->loop = uv_loop;

            ctx->poll_refd = false;
            InitPollHandle(ctx);

            ctx->prepare_handle = new uv_prepare_t();
            ctx->prepare_handle->data = ctx;
            uv_prepare_init(uv_loop, ctx->prepare_handle);
            uv_unref(reinterpret_cast<uv_handle_t*>(ctx->prepare_handle));

            ctx->check_handle = new uv_check_t();
            ctx->check_handle->data = ctx;
            uv_check_init(uv_loop, ctx->check_handle);
            uv_unref(reinterpret_cast<uv_handle_t*>(ctx->check_handle));
            ctx->flush_hooks_active = false;

            if (napi_async_init(env, exports, Napi::String::New(env, "uring-fs"), &ctx->async_context) != napi_ok) {
                ctx->async_context = nullptr;
            }

            ctx->handles_initialized = true;
            if (uv_loop == uv_default_loop()) {
                ctx->shard_pool = std::make_unique<ShardedRingPool>();
                if (!ctx->shard_pool->Init(
                    uv_loop,
                    ctx,
                    OnShardPoolComplete,
                    ctx->restrictions_enabled_config,
                    ctx->ring_restrictions_supported
                )) {
                    uv_async_t* ah = ctx->shard_pool->TakeAsyncHandle();
                    if (ah != nullptr) {
                        ah->data = ctx;
                        ctx->pending_uv_closes++;
                        uv_close(reinterpret_cast<uv_handle_t*>(ah), RingContext::OnUvHandleClosed);
                    }
                    ctx->shard_pool.reset();
                }
            }
            napi_add_async_cleanup_hook(env, AsyncCleanupModule, ctx, nullptr);
        }
    }

    exports.Set("readFile", Napi::Function::New(env, ReadFileUring));
    exports.Set("readAt", Napi::Function::New(env, ReadAtUring));
    exports.Set("setOptimisticReadSize", Napi::Function::New(env, SetOptimisticReadSize));
    exports.Set("writeFile", Napi::Function::New(env, WriteFileUring));
    exports.Set("copyFile", Napi::Function::New(env, CopyFileUring));
    exports.Set("stat", Napi::Function::New(env, StatUring));
    exports.Set("lstat", Napi::Function::New(env, LstatUring));
    exports.Set("access", Napi::Function::New(env, AccessUring));
    exports.Set("unlink", Napi::Function::New(env, UnlinkUring));
    exports.Set("rmdir", Napi::Function::New(env, RmdirUring));
    exports.Set("mkdir", Napi::Function::New(env, MkdirUring));
    exports.Set("rename", Napi::Function::New(env, RenameUring));
    exports.Set("symlink", Napi::Function::New(env, SymlinkUring));
    exports.Set("link", Napi::Function::New(env, LinkUring));
    exports.Set("fsync", Napi::Function::New(env, FsyncUring));
    exports.Set("readBatchAt", Napi::Function::New(env, ReadBatchAtUring));
    exports.Set("readv", Napi::Function::New(env, ReadvUring));
    exports.Set("writev", Napi::Function::New(env, WritevUring));
    exports.Set("fallocate", Napi::Function::New(env, FallocateUring));
    exports.Set("fadvise", Napi::Function::New(env, FadviseUring));
    exports.Set("openHandle", Napi::Function::New(env, OpenHandleUring));
    exports.Set("fhRead", Napi::Function::New(env, FhReadUring));
    exports.Set("fhReadAt", Napi::Function::New(env, FhReadAtUring));
    exports.Set("fhWrite", Napi::Function::New(env, FhWriteUring));
    exports.Set("fhReadv", Napi::Function::New(env, FhReadvUring));
    exports.Set("fhWritev", Napi::Function::New(env, FhWritevUring));
    exports.Set("fhSync", Napi::Function::New(env, FhSyncUring));
    exports.Set("fhFallocate", Napi::Function::New(env, FhFallocateUring));
    exports.Set("fhFadvise", Napi::Function::New(env, FhFadviseUring));
    exports.Set("fhStat", Napi::Function::New(env, FhStatUring));
    exports.Set("fhClose", Napi::Function::New(env, FhCloseUring));
    exports.Set("POSIX_FADV_NORMAL", Napi::Number::New(env, POSIX_FADV_NORMAL));
    exports.Set("POSIX_FADV_RANDOM", Napi::Number::New(env, POSIX_FADV_RANDOM));
    exports.Set("POSIX_FADV_SEQUENTIAL", Napi::Number::New(env, POSIX_FADV_SEQUENTIAL));
    exports.Set("POSIX_FADV_WILLNEED", Napi::Number::New(env, POSIX_FADV_WILLNEED));
    exports.Set("POSIX_FADV_DONTNEED", Napi::Number::New(env, POSIX_FADV_DONTNEED));
    exports.Set("POSIX_FADV_NOREUSE", Napi::Number::New(env, POSIX_FADV_NOREUSE));
    exports.Set("isSupported", Napi::Function::New(env, IsSupported));
    exports.Set("getUnsupportedReason", Napi::Function::New(env, GetUnsupportedReason));
    exports.Set("getRingStats", Napi::Function::New(env, GetRingStats));
    exports.Set("getLastCancelToken", Napi::Function::New(env, GetLastCancelToken));
    exports.Set("cancelRequest", Napi::Function::New(env, CancelRequestUring));
#ifdef URING_FS_ENABLE_FAULT_INJECTION
    exports.Set("setFaultInjection", Napi::Function::New(env, SetFaultInjection));
#endif
    exports.Set("probeDisallowedOpcode", Napi::Function::New(env, ProbeDisallowedOpcode));
    exports.Set("setRestrictionsConfig", Napi::Function::New(env, SetRestrictionsConfig));
    exports.Set("isShardPoolAvailable", Napi::Function::New(env, IsShardPoolAvailable));
    exports.Set("readFilesBatch", Napi::Function::New(env, ReadFilesBatchUring));
    exports.Set("writeFilesBatch", Napi::Function::New(env, WriteFilesBatchUring));
    exports.Set("statFilesBatch", Napi::Function::New(env, StatFilesBatchUring));
    exports.Set("readdirBatch", Napi::Function::New(env, ReaddirBatchUring));
    exports.Set("openHandleBeneath", Napi::Function::New(env, OpenHandleBeneathUring));
    exports.Set("readFileBeneath", Napi::Function::New(env, ReadFileBeneathUring));
    exports.Set("writeFileBeneath", Napi::Function::New(env, WriteFileBeneathUring));
    exports.Set("statBeneath", Napi::Function::New(env, StatBeneathUring));
    exports.Set("truncate", Napi::Function::New(env, TruncateUring));
    exports.Set("fhTruncate", Napi::Function::New(env, FhTruncateUring));
    exports.Set("readlink", Napi::Function::New(env, ReadlinkUring));
    exports.Set("realpath", Napi::Function::New(env, RealpathUring));
    exports.Set("readlinkBatch", Napi::Function::New(env, ReadlinkBatchUring));
    exports.Set("realpathBatch", Napi::Function::New(env, RealpathBatchUring));
    exports.Set("chmod", Napi::Function::New(env, ChmodUring));
    exports.Set("fhChmod", Napi::Function::New(env, FhChmodUring));
    exports.Set("chown", Napi::Function::New(env, ChownUring));
    exports.Set("fhChown", Napi::Function::New(env, FhChownUring));
    exports.Set("lchown", Napi::Function::New(env, LchownUring));
    exports.Set("utimes", Napi::Function::New(env, UtimesUring));
    exports.Set("fhUtimes", Napi::Function::New(env, FhUtimesUring));
    exports.Set("lutimes", Napi::Function::New(env, LutimesUring));
    exports.Set("mkdtemp", Napi::Function::New(env, MkdtempUring));
    exports.Set("rm", Napi::Function::New(env, RmUring));
    exports.Set("mkdirRecursive", Napi::Function::New(env, MkdirRecursiveUring));

    return exports;
}

NODE_API_MODULE(uring_fs, Init)

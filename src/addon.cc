#include "internal/uring_compat.hpp"
#include "internal/ring_types.hpp"
#include "internal/ring_state.hpp"
#include "internal/scheduler.hpp"
#include "internal/completions_linked_read.hpp"
#include "internal/completions_stages.hpp"
#include "internal/ring_loop.hpp"
#include "internal/cancel_ops.hpp"
#include "internal/napi_ops_path.hpp"
#include "internal/openat2_ops.hpp"
#include "internal/napi_ops_batch.hpp"
#include "internal/napi_ops_posix.hpp"
#include "internal/napi_ops_handle.hpp"
#include "internal/napi_ops_zerocopy_v17.hpp"
#include "internal/napi_ops_control.hpp"

static void AsyncCleanupModule(napi_async_cleanup_hook_handle handle, void* arg) {
    RingContext* ctx = static_cast<RingContext*>(arg);
    if (ctx) {
        ctx->Shutdown(ctx->napi_env_raw, handle);
    } else {
        napi_remove_async_cleanup_hook(handle);
    }
}

static inline void InitRingRuntime(Napi::Env env, Napi::Object exports, RingContext* ctx) {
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
        ctx->unsupported_reason = FormatUvErrorMessage(ret) + " (errno " + std::to_string(-ret) + ")";
        return;
    }

    uv_loop_t* uv_loop = nullptr;
    if (napi_get_uv_event_loop(env, &uv_loop) != napi_ok || uv_loop == nullptr) {
        io_uring_queue_exit(&ctx->ring);
        ctx->direct_slots.Reset();
        ctx->ring_supported = false;
        ctx->unsupported_reason = "Failed to acquire libuv event loop";
        return;
    }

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
            ctx->ring_restrictions_supported,
            ctx->ring_supported ? ctx->ring.ring_fd : -1
        )) {
            ctx->TeardownShardPool();
        }
    }
    napi_add_async_cleanup_hook(env, AsyncCleanupModule, ctx, nullptr);
}

static Napi::Object Init(Napi::Env env, Napi::Object exports) {
    RingContext* ctx = new RingContext();
    ctx->napi_env_raw = env;
    env.SetInstanceData<RingContext>(ctx);

    const char* env_restr = std::getenv("URING_FS_RESTRICTIONS");
    if (env_restr != nullptr && std::strcmp(env_restr, "0") == 0) {
        ctx->restrictions_enabled_config = false;
    }
    const char* env_fixed_max = std::getenv("URING_FS_FIXED_READ_MAX_BYTES");
    if (env_fixed_max != nullptr) {
        char* endp = nullptr;
        long val = std::strtol(env_fixed_max, &endp, 10);
        if (endp != env_fixed_max) {
            if (val < 0) val = 0;
            if (val > static_cast<long>(FIXED_BUFFER_SLOT_SIZE)) val = static_cast<long>(FIXED_BUFFER_SLOT_SIZE);
            ctx->fixed_buffers.fixed_read_max_bytes = static_cast<size_t>(val);
        }
    }
    const char* env_fixed_write_max = std::getenv("URING_FS_FIXED_WRITE_MAX_BYTES");
    if (env_fixed_write_max != nullptr) {
        char* endp = nullptr;
        long val = std::strtol(env_fixed_write_max, &endp, 10);
        if (endp != env_fixed_write_max) {
            if (val < 0) val = 0;
            if (val > static_cast<long>(FIXED_BUFFER_SLOT_SIZE)) val = static_cast<long>(FIXED_BUFFER_SLOT_SIZE);
            ctx->fixed_buffers.fixed_write_max_bytes = static_cast<size_t>(val);
        }
    }

    InitRingRuntime(env, exports, ctx);

    using CallbackFn = Napi::Value (*)(const Napi::CallbackInfo&);
    struct MethodExport {
        const char* name;
        CallbackFn fn;
    };
    static constexpr MethodExport kMethodExports[] = {
        { "readFile", ReadFileUring },
        { "readAt", ReadAtUring },
        { "readView", ReadViewUring },
        { "fhReadViewAt", FhReadViewAtUring },
        { "acquireFixedBufferSlot", AcquireFixedBufferSlot },
        { "writeView", WriteViewUring },
        { "fhWriteViewAt", FhWriteViewAtUring },
        { "allocAlignedBuffer", AllocAlignedBufferUring },
        { "isBufferAligned", IsBufferAlignedUring },
        { "releaseFixedBufferSlot", ReleaseFixedBufferSlot },
        { "configureFixedBuffers", ConfigureFixedBuffers },
        { "getFixedBufferBackingBuffer", GetFixedBufferBackingBuffer },
        { "setOptimisticReadSize", SetOptimisticReadSize },
        { "writeFile", WriteFileUring },
        { "copyFile", CopyFileUring },
        { "stat", StatUring },
        { "lstat", LstatUring },
        { "access", AccessUring },
        { "unlink", UnlinkUring },
        { "rmdir", RmdirUring },
        { "mkdir", MkdirUring },
        { "rename", RenameUring },
        { "symlink", SymlinkUring },
        { "link", LinkUring },
        { "fsync", FsyncUring },
        { "readBatchAt", ReadBatchAtUring },
        { "readv", ReadvUring },
        { "writev", WritevUring },
        { "fallocate", FallocateUring },
        { "fadvise", FadviseUring },
        { "openHandle", OpenHandleUring },
        { "fhRead", FhReadUring },
        { "fhReadAt", FhReadAtUring },
        { "fhWrite", FhWriteUring },
        { "fhReadv", FhReadvUring },
        { "fhWritev", FhWritevUring },
        { "fhSync", FhSyncUring },
        { "fhFallocate", FhFallocateUring },
        { "fhFadvise", FhFadviseUring },
        { "fhStat", FhStatUring },
        { "fhClose", FhCloseUring },
        { "isSupported", IsSupported },
        { "getUnsupportedReason", GetUnsupportedReason },
        { "getRingStats", GetRingStats },
        { "getLastCancelToken", GetLastCancelToken },
        { "cancelRequest", CancelRequestUring },
#ifdef URING_FS_ENABLE_FAULT_INJECTION
        { "setFaultInjection", SetFaultInjection },
#endif
        { "probeDisallowedOpcode", ProbeDisallowedOpcode },
        { "setRestrictionsConfig", SetRestrictionsConfig },
        { "isShardPoolAvailable", IsShardPoolAvailable },
        { "readFilesBatch", ReadFilesBatchUring },
        { "writeFilesBatch", WriteFilesBatchUring },
        { "statFilesBatch", StatFilesBatchUring },
        { "readdirBatch", ReaddirBatchUring },
        { "openHandleBeneath", OpenHandleBeneathUring },
        { "readFileBeneath", ReadFileBeneathUring },
        { "writeFileBeneath", WriteFileBeneathUring },
        { "statBeneath", StatBeneathUring },
        { "truncate", TruncateUring },
        { "fhTruncate", FhTruncateUring },
        { "readlink", ReadlinkUring },
        { "realpath", RealpathUring },
        { "readlinkBatch", ReadlinkBatchUring },
        { "realpathBatch", RealpathBatchUring },
        { "chmod", ChmodUring },
        { "fhChmod", FhChmodUring },
        { "chown", ChownUring },
        { "fhChown", FhChownUring },
        { "lchown", LchownUring },
        { "utimes", UtimesUring },
        { "fhUtimes", FhUtimesUring },
        { "lutimes", LutimesUring },
        { "mkdtemp", MkdtempUring },
        { "rm", RmUring },
        { "mkdirRecursive", MkdirRecursiveUring },
    };
    for (const auto& entry : kMethodExports) {
        exports.Set(entry.name, Napi::Function::New(env, entry.fn));
    }

    struct ConstantExport {
        const char* name;
        int value;
    };
    static constexpr ConstantExport kConstantExports[] = {
        { "POSIX_FADV_NORMAL", POSIX_FADV_NORMAL },
        { "POSIX_FADV_RANDOM", POSIX_FADV_RANDOM },
        { "POSIX_FADV_SEQUENTIAL", POSIX_FADV_SEQUENTIAL },
        { "POSIX_FADV_WILLNEED", POSIX_FADV_WILLNEED },
        { "POSIX_FADV_DONTNEED", POSIX_FADV_DONTNEED },
        { "POSIX_FADV_NOREUSE", POSIX_FADV_NOREUSE },
    };
    for (const auto& constant : kConstantExports) {
        exports.Set(constant.name, Napi::Number::New(env, constant.value));
    }

    return exports;
}

NODE_API_MODULE(uring_fs, Init)

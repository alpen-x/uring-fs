#ifndef URING_FS_INTERNAL_NAPI_OPS_CONTROL_HPP
#define URING_FS_INTERNAL_NAPI_OPS_CONTROL_HPP

#include "ring_loop.hpp"

static Napi::Value IsSupported(const Napi::CallbackInfo& info) {
    RingContext* ctx = GetContext(info.Env());
    return Napi::Boolean::New(info.Env(), ctx && ctx->ring_supported);
}

static Napi::Value GetUnsupportedReason(const Napi::CallbackInfo& info) {
    RingContext* ctx = GetContext(info.Env());
    return Napi::String::New(info.Env(), ctx ? ctx->unsupported_reason : std::string("Context uninitialized"));
}

#ifdef URING_FS_ENABLE_FAULT_INJECTION
static Napi::Value SetFaultInjection(const Napi::CallbackInfo& info) {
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
        auto get_bool = [&](const char* key, bool& out_val) -> bool {
            if (!opts.Has(key)) return !env.IsExceptionPending();
            if (env.IsExceptionPending()) return false;
            Napi::Value v = opts.Get(key);
            if (env.IsExceptionPending()) return false;
            if (v.IsBoolean()) {
                out_val = v.As<Napi::Boolean>().Value();
            }
            return !env.IsExceptionPending();
        };
        if (!get_bool("nextWriteZero", next.next_write_zero) ||
            !get_bool("forceFtruncateOpcode", next.force_ftruncate_opcode)) {
            return env.Undefined();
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
    out.Set("forceFtruncateOpcode", Napi::Boolean::New(env, ctx->fault_injection.force_ftruncate_opcode));
    return out;
}
#endif

static Napi::Value SetRestrictionsConfig(const Napi::CallbackInfo& info) {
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

static Napi::Value ProbeDisallowedOpcode(const Napi::CallbackInfo& info) {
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

static Napi::Value GetRingStats(const Napi::CallbackInfo& info) {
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
    obj.Set("shardPoolAttachedWq", Napi::Boolean::New(env, ctx->shard_pool && ctx->shard_pool->IsWqAttached()));
    obj.Set("ftruncateSupported", Napi::Boolean::New(env, ctx->ftruncate_supported));
    obj.Set("fixedBuffersMode", Napi::String::New(env, ctx->fixed_buffers.ModeString()));
    obj.Set("fixedBuffersRegistered", Napi::Boolean::New(env, ctx->fixed_buffers.registered));
    obj.Set("fixedBufferSlots", Napi::Number::New(env, static_cast<double>(ctx->fixed_buffers.slot_count)));
    obj.Set("fixedBuffersInUse", Napi::Number::New(env, static_cast<double>(ctx->fixed_buffers.in_use)));
    obj.Set("fixedReadMaxBytes", Napi::Number::New(env, static_cast<double>(ctx->fixed_buffers.fixed_read_max_bytes)));
    obj.Set("fixedWriteMaxBytes", Napi::Number::New(env, static_cast<double>(ctx->fixed_buffers.fixed_write_max_bytes)));
    return obj;
}

static Napi::Value ReleaseFixedBufferSlot(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    RingContext* ctx = GetContext(env);
    if (!ctx || info.Length() < 1 || !info[0].IsNumber()) {
        return Napi::Boolean::New(env, false);
    }
    uint32_t lease_id = info[0].As<Napi::Number>().Uint32Value();
    bool released = ctx->fixed_buffers.ReleaseAndDrainIdle(
        lease_id, &ctx->ring, ctx->ring_supported, env
    );
    return Napi::Boolean::New(env, released);
}

static Napi::Value ConfigureFixedBuffers(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    RingContext* ctx = GetContext(env);
    if (!ctx) return env.Null();

    const size_t prev_requested = ctx->fixed_buffers.requested_slots;

    if (info.Length() >= 1 && !info[0].IsUndefined() && !info[0].IsNull()) {
        if (info[0].IsString()) {
            std::string m = info[0].As<Napi::String>().Utf8Value();
            if (m == "disabled") ctx->fixed_buffers.mode = FixedBuffersMode::Disabled;
            else if (m == "eager") ctx->fixed_buffers.mode = FixedBuffersMode::Eager;
            else ctx->fixed_buffers.mode = FixedBuffersMode::Lazy;
        } else if (info[0].IsBoolean()) {
            ctx->fixed_buffers.mode = info[0].As<Napi::Boolean>().Value() ? FixedBuffersMode::Lazy : FixedBuffersMode::Disabled;
        } else if (info[0].IsNumber()) {
            int32_t v = info[0].As<Napi::Number>().Int32Value();
            ctx->fixed_buffers.mode = (v == 0) ? FixedBuffersMode::Disabled : (v == 2 ? FixedBuffersMode::Eager : FixedBuffersMode::Lazy);
        }
    }
    if (info.Length() >= 2 && info[1].IsNumber()) {
        int64_t sc = 0;
        if (!ParseSafeInt64Arg(env, info[1], "fixedBufferSlots", &sc)) return env.Null();
        if (sc < 4) sc = 4;
        if (sc > static_cast<int64_t>(MAX_FIXED_BUFFER_SLOTS)) sc = static_cast<int64_t>(MAX_FIXED_BUFFER_SLOTS);
        ctx->fixed_buffers.requested_slots = static_cast<size_t>(sc);
    }
    if (info.Length() >= 3 && info[2].IsNumber()) {
        int64_t mb = 0;
        if (!ParseSafeInt64Arg(env, info[2], "fixedReadMaxBytes", &mb)) return env.Null();
        if (mb > static_cast<int64_t>(FIXED_BUFFER_SLOT_SIZE)) mb = static_cast<int64_t>(FIXED_BUFFER_SLOT_SIZE);
        ctx->fixed_buffers.fixed_read_max_bytes = static_cast<size_t>(mb);
    }
    if (info.Length() >= 4 && info[3].IsNumber()) {
        int64_t wmb = 0;
        if (!ParseSafeInt64Arg(env, info[3], "fixedWriteMaxBytes", &wmb)) return env.Null();
        if (wmb > static_cast<int64_t>(FIXED_BUFFER_SLOT_SIZE)) wmb = static_cast<int64_t>(FIXED_BUFFER_SLOT_SIZE);
        ctx->fixed_buffers.fixed_write_max_bytes = static_cast<size_t>(wmb);
    }

    if (ctx->ring_supported) {
        if (ctx->fixed_buffers.mode == FixedBuffersMode::Disabled) {
            ctx->fixed_buffers.UnregisterIdle(&ctx->ring, env);
        } else {
            ctx->fixed_buffers.pending_unregister = false;
            if (ctx->fixed_buffers.registered && prev_requested != ctx->fixed_buffers.requested_slots && !ctx->fixed_buffers.AnyInUse()) {
                ctx->fixed_buffers.UnregisterIdle(&ctx->ring, env);
            }
            if (ctx->fixed_buffers.mode == FixedBuffersMode::Eager && !ctx->fixed_buffers.registered) {
                ctx->fixed_buffers.EnsureRegistered(&ctx->ring, env);
            }
        }
    }

    Napi::Object out = Napi::Object::New(env);
    out.Set("mode", Napi::String::New(env, ctx->fixed_buffers.ModeString()));
    out.Set("registered", Napi::Boolean::New(env, ctx->fixed_buffers.registered));
    out.Set("slots", Napi::Number::New(env, static_cast<double>(ctx->fixed_buffers.slot_count)));
    out.Set("fixedReadMaxBytes", Napi::Number::New(env, static_cast<double>(ctx->fixed_buffers.fixed_read_max_bytes)));
    out.Set("fixedWriteMaxBytes", Napi::Number::New(env, static_cast<double>(ctx->fixed_buffers.fixed_write_max_bytes)));
    return out;
}

static Napi::Value GetFixedBufferBackingBuffer(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    RingContext* ctx = GetContext(env);
    if (!ctx || !ctx->fixed_buffers.registered || ctx->fixed_buffers.ab_ref.IsEmpty()) {
        return env.Null();
    }
    return ctx->fixed_buffers.ab_ref.Value();
}

#endif // URING_FS_INTERNAL_NAPI_OPS_CONTROL_HPP

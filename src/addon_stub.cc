#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wconversion"
#pragma GCC diagnostic ignored "-Wsign-conversion"
#pragma GCC diagnostic ignored "-Wshadow"
#endif
#include <napi.h>
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#ifdef _WIN32
#include <malloc.h>
#endif

Napi::Value IsSupported(const Napi::CallbackInfo& info) {
    return Napi::Boolean::New(info.Env(), false);
}

Napi::Value GetUnsupportedReason(const Napi::CallbackInfo& info) {
#ifdef __linux__
    return Napi::String::New(
        info.Env(),
        "Compiled without liburing headers (install liburing-dev and run 'npm rebuild uring-fs' to enable native io_uring)"
    );
#else
    return Napi::String::New(
        info.Env(),
        "io_uring is a Linux-specific kernel interface (using configured fallback backend)"
    );
#endif
}

Napi::Value SetOptimisticReadSize(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    if (info.Length() < 1 || !info[0].IsNumber()) {
        Napi::TypeError::New(env, "Expected a non-negative number of bytes").ThrowAsJavaScriptException();
        return env.Null();
    }
    int64_t val = info[0].As<Napi::Number>().Int64Value();
    size_t clamped = 0;
    if (val > 0) {
        clamped = static_cast<uint64_t>(val) > 0x7ffff000ULL ? static_cast<size_t>(0x7ffff000ULL) : static_cast<size_t>(val);
    }
    return Napi::Number::New(env, static_cast<double>(clamped));
}

#ifdef URING_FS_ENABLE_FAULT_INJECTION
Napi::Value SetFaultInjection(const Napi::CallbackInfo& info) {
    return info.Env().Undefined();
}
#endif

Napi::Value ProbeDisallowedOpcode(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    Napi::Object out = Napi::Object::New(env);
    out.Set("restricted", Napi::Boolean::New(env, false));
    out.Set("blockedSocketErrno", Napi::Number::New(env, -ENOSYS));
    return out;
}

Napi::Value SetRestrictionsConfig(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    if (info.Length() < 1 || !info[0].IsBoolean()) {
        Napi::TypeError::New(env, "Expected a boolean for setRestrictionsConfig").ThrowAsJavaScriptException();
        return env.Null();
    }
    return Napi::Boolean::New(env, false);
}

Napi::Value IsShardPoolAvailable(const Napi::CallbackInfo& info) {
    return Napi::Boolean::New(info.Env(), false);
}

Napi::Value ReleaseFixedBufferSlot(const Napi::CallbackInfo& info) {
    return Napi::Boolean::New(info.Env(), false);
}

Napi::Value ConfigureFixedBuffers(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    Napi::Object out = Napi::Object::New(env);
    out.Set("mode", Napi::String::New(env, "disabled"));
    out.Set("registered", Napi::Boolean::New(env, false));
    out.Set("slots", Napi::Number::New(env, 0));
    out.Set("fixedReadMaxBytes", Napi::Number::New(env, 0));
    out.Set("fixedWriteMaxBytes", Napi::Number::New(env, 0));
    return out;
}

Napi::Value GetFixedBufferBackingBuffer(const Napi::CallbackInfo& info) {
    return info.Env().Null();
}

Napi::Value AcquireFixedBufferSlot(const Napi::CallbackInfo& info) {
    return info.Env().Null();
}

Napi::Value AllocAlignedBuffer(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    if (info.Length() < 2 || !info[0].IsNumber() || !info[1].IsNumber()) {
        Napi::TypeError::New(env, "Expected arguments: (size: number, alignment: number)").ThrowAsJavaScriptException();
        return env.Null();
    }
    int64_t sz_val = info[0].As<Napi::Number>().Int64Value();
    int64_t align_val = info[1].As<Napi::Number>().Int64Value();
    if (sz_val < 0) {
        Napi::RangeError::New(env, "The 'size' argument must be a non-negative safe integer").ThrowAsJavaScriptException();
        return env.Null();
    }
    if (align_val < 512 || align_val > 65536 || (align_val & (align_val - 1)) != 0) {
        Napi::RangeError::New(env, "The 'alignment' argument must be a power of 2 between 512 and 65536").ThrowAsJavaScriptException();
        return env.Null();
    }
    if (sz_val == 0) {
        return Napi::Buffer<char>::New(env, 0);
    }
    size_t sz = static_cast<size_t>(sz_val);
    size_t align = static_cast<size_t>(align_val);
    void* ptr = nullptr;
#ifdef _WIN32
    ptr = _aligned_malloc(sz, align);
    if (!ptr) {
        Napi::Error err = Napi::Error::New(env, "Out of memory allocating aligned buffer");
        err.Set("code", Napi::String::New(env, "ENOMEM"));
        err.Set("errno", Napi::Number::New(env, -ENOMEM));
        err.ThrowAsJavaScriptException();
        return env.Null();
    }
    return Napi::Buffer<char>::New(env, static_cast<char*>(ptr), sz, [](Napi::Env, char* p) {
        _aligned_free(p);
    });
#else
    if (posix_memalign(&ptr, align, sz) != 0 || !ptr) {
        Napi::Error err = Napi::Error::New(env, "Out of memory allocating aligned buffer");
        err.Set("code", Napi::String::New(env, "ENOMEM"));
        err.Set("errno", Napi::Number::New(env, -ENOMEM));
        err.ThrowAsJavaScriptException();
        return env.Null();
    }
    return Napi::Buffer<char>::New(env, static_cast<char*>(ptr), sz, [](Napi::Env, char* p) {
        std::free(p);
    });
#endif
}

Napi::Value IsBufferAligned(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    if (info.Length() < 2 || !info[1].IsNumber()) {
        return Napi::Boolean::New(env, false);
    }
    int64_t align_val = info[1].As<Napi::Number>().Int64Value();
    if (align_val <= 0) {
        return Napi::Boolean::New(env, false);
    }
    const void* ptr = nullptr;
    if (info[0].IsBuffer()) {
        ptr = info[0].As<Napi::Buffer<char>>().Data();
    } else if (info[0].IsTypedArray()) {
        Napi::TypedArray ta = info[0].As<Napi::TypedArray>();
        ptr = static_cast<const char*>(ta.ArrayBuffer().Data()) + ta.ByteOffset();
    } else if (info[0].IsDataView()) {
        Napi::DataView dv = info[0].As<Napi::DataView>();
        ptr = static_cast<const char*>(dv.ArrayBuffer().Data()) + dv.ByteOffset();
    } else {
        return Napi::Boolean::New(env, false);
    }
    return Napi::Boolean::New(env, (reinterpret_cast<uintptr_t>(ptr) % static_cast<uintptr_t>(align_val)) == 0);
}

Napi::Object Init(Napi::Env env, Napi::Object exports) {
    exports.Set("isSupported", Napi::Function::New(env, IsSupported));
    exports.Set("getUnsupportedReason", Napi::Function::New(env, GetUnsupportedReason));
    exports.Set("setOptimisticReadSize", Napi::Function::New(env, SetOptimisticReadSize));
#ifdef URING_FS_ENABLE_FAULT_INJECTION
    exports.Set("setFaultInjection", Napi::Function::New(env, SetFaultInjection));
#endif
    exports.Set("probeDisallowedOpcode", Napi::Function::New(env, ProbeDisallowedOpcode));
    exports.Set("setRestrictionsConfig", Napi::Function::New(env, SetRestrictionsConfig));
    exports.Set("isShardPoolAvailable", Napi::Function::New(env, IsShardPoolAvailable));
    exports.Set("releaseFixedBufferSlot", Napi::Function::New(env, ReleaseFixedBufferSlot));
    exports.Set("configureFixedBuffers", Napi::Function::New(env, ConfigureFixedBuffers));
    exports.Set("getFixedBufferBackingBuffer", Napi::Function::New(env, GetFixedBufferBackingBuffer));
    exports.Set("acquireFixedBufferSlot", Napi::Function::New(env, AcquireFixedBufferSlot));
    exports.Set("allocAlignedBuffer", Napi::Function::New(env, AllocAlignedBuffer));
    exports.Set("isBufferAligned", Napi::Function::New(env, IsBufferAligned));
    return exports;
}

NODE_API_MODULE(uring_fs, Init)

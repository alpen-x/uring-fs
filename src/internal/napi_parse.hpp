#ifndef URING_FS_INTERNAL_NAPI_PARSE_HPP
#define URING_FS_INTERNAL_NAPI_PARSE_HPP

#include <cmath>
#include "ring_state.hpp"

[[nodiscard]] static inline Expected<std::string, bool> ParsePathValue(
    Napi::Env env,
    Napi::Value val,
    const char* arg_name = "path"
) {
    if (!val.IsString()) {
        Napi::TypeError::New(
            env,
            std::string("The '") + arg_name + "' argument must be a string"
        ).ThrowAsJavaScriptException();
        return MakeUnexpected(false);
    }
    std::string p = val.As<Napi::String>().Utf8Value();
    if (p.find('\0') != std::string::npos) {
        Napi::TypeError::New(
            env,
            std::string("The '") + arg_name + "' argument must not contain null bytes"
        ).ThrowAsJavaScriptException();
        return MakeUnexpected(false);
    }
    return p;
}

[[nodiscard]] static inline Expected<std::string, bool> ParsePathArg(
    const Napi::CallbackInfo& info,
    size_t idx,
    const char* arg_name = "path"
) {
    Napi::Env env = info.Env();
    if (info.Length() <= idx) {
        Napi::TypeError::New(
            env,
            std::string("The '") + arg_name + "' argument must be a string"
        ).ThrowAsJavaScriptException();
        return MakeUnexpected(false);
    }
    return ParsePathValue(env, info[idx], arg_name);
}

[[nodiscard]] static inline bool ParseSafeInt64Arg(
    Napi::Env env,
    Napi::Value val,
    const char* name,
    int64_t* out,
    bool require_non_neg = true
) {
    if (!val.IsNumber()) {
        Napi::TypeError::New(env, std::string("The '") + name + "' argument must be a number").ThrowAsJavaScriptException();
        return false;
    }
    double d = val.As<Napi::Number>().DoubleValue();
    if (!std::isfinite(d) || std::trunc(d) != d || (require_non_neg && d < 0.0) || (!require_non_neg && d < -9007199254740991.0) || d > 9007199254740991.0) {
        Napi::RangeError::New(
            env,
            std::string("The '") + name + (require_non_neg ? "' argument must be a non-negative safe integer" : "' argument must be a safe integer")
        ).ThrowAsJavaScriptException();
        return false;
    }
    *out = static_cast<int64_t>(d);
    return true;
}

[[nodiscard]] static inline size_t ClampOptimisticSize(int64_t val) noexcept {
    if (val <= 0) {
        return 0;
    }
    if (static_cast<uint64_t>(val) > MAX_IO_CHUNK) {
        return static_cast<size_t>(MAX_IO_CHUNK);
    }
    return static_cast<size_t>(val);
}

[[nodiscard]] static inline Napi::Value ResolveEmptyViewLease(Napi::Env env) {
    Napi::Promise::Deferred d = Napi::Promise::Deferred::New(env);
    Napi::Object obj = Napi::Object::New(env);
    obj.Set("slot", Napi::Number::New(env, -1));
    obj.Set("leaseId", Napi::Number::New(env, 0));
    obj.Set("bytesRead", Napi::Number::New(env, 0));
    d.Resolve(obj);
    return d.Promise();
}

static inline bool ExtractArrayBufferView(Napi::Value item, char** out_ptr, size_t* out_len) {
    if (item.IsDataView()) {
        Napi::DataView dv = item.As<Napi::DataView>();
        char* ptr = static_cast<char*>(dv.Data());
        size_t len = dv.ByteLength();
        if (len > 0 && ptr == nullptr) return false;
#if NAPI_VERSION >= 7
        if (len == 0 && dv.ArrayBuffer().IsDetached()) return false;
#endif
        *out_ptr = ptr;
        *out_len = len;
        return true;
    }
    if (item.IsBuffer()) {
        Napi::Buffer<char> b = item.As<Napi::Buffer<char>>();
        char* ptr = b.Data();
        size_t len = b.Length();
        if (len > 0 && ptr == nullptr) return false;
#if NAPI_VERSION >= 7
        if (len == 0 && b.ArrayBuffer().IsDetached()) return false;
#endif
        *out_ptr = ptr;
        *out_len = len;
        return true;
    }
    if (item.IsTypedArray()) {
        Napi::TypedArray ta = item.As<Napi::TypedArray>();
        Napi::ArrayBuffer ab = ta.ArrayBuffer();
        void* base = ab.Data();
        size_t len = ta.ByteLength();
        if (len > 0 && base == nullptr) return false;
#if NAPI_VERSION >= 7
        if (len == 0 && ab.IsDetached()) return false;
#endif
        *out_ptr = (base != nullptr) ? (static_cast<char*>(base) + ta.ByteOffset()) : nullptr;
        *out_len = len;
        return true;
    }
    return false;
}

static inline void ThrowDetachedViewError(Napi::Env env) {
    Napi::Error err = Napi::Error::New(env, "Cannot perform I/O on a detached ArrayBufferView");
    err.Set("code", Napi::String::New(env, "EINVAL"));
    err.Set("errno", Napi::Number::New(env, -EINVAL));
    err.ThrowAsJavaScriptException();
}

static inline bool PopulateIovecs(Napi::Env env, const Napi::Array& bufs, IORequest* req, bool is_write) {
    uint32_t count = bufs.Length();
    if (count > IOV_MAX) {
        Napi::RangeError err = Napi::RangeError::New(env, "The number of buffers exceeds IOV_MAX (1024)");
        err.Set("code", Napi::String::New(env, "ERR_OUT_OF_RANGE"));
        err.Set("errno", Napi::Number::New(env, -EINVAL));
        err.ThrowAsJavaScriptException();
        return false;
    }
    struct ExtractedView {
        char* ptr;
        size_t len;
    };
    std::vector<ExtractedView> views;
    views.reserve(count);
    if (!is_write) req->iovec_refs.reserve(count);
    size_t total_len = 0;
    for (uint32_t i = 0; i < count; ++i) {
        Napi::Value item = bufs.Get(i);
        if (env.IsExceptionPending()) {
            return false;
        }
        char* buf_ptr = nullptr;
        size_t buf_len = 0;
        if (!ExtractArrayBufferView(item, &buf_ptr, &buf_len)) {
            if (item.IsBuffer() || item.IsTypedArray() || item.IsDataView()) {
                ThrowDetachedViewError(env);
            } else {
                Napi::TypeError::New(env, "All elements of buffers array must be Buffers, TypedArrays, or DataViews").ThrowAsJavaScriptException();
            }
            return false;
        }
        if (buf_len > SIZE_MAX - total_len) {
            Napi::RangeError::New(env, "Total vectored I/O length overflows size_t").ThrowAsJavaScriptException();
            return false;
        }
        total_len += buf_len;
        views.push_back({ buf_ptr, buf_len });
        if (!is_write) {
            req->iovec_refs.push_back(Napi::Reference<Napi::Object>::New(item.As<Napi::Object>(), 1));
        }
    }
    char* staging = nullptr;
    if (total_len > 0) {
        staging = AllocStagingBuffer(total_len, (req->open_flags & O_DIRECT) != 0);
        if (!staging) {
            Napi::Error err = Napi::Error::New(env, "Out of memory staging vectored I/O buffer");
            err.Set("code", Napi::String::New(env, "ENOMEM"));
            err.Set("errno", Napi::Number::New(env, -ENOMEM));
            err.ThrowAsJavaScriptException();
            return false;
        }
        req->buffer = staging;
        req->buffer_capacity = total_len;
        req->buffer_is_external = false;
    }
    req->iovecs.reserve(count);
    size_t cursor = 0;
    for (const auto& v : views) {
        char* slice_ptr = (v.len > 0) ? (staging + cursor) : nullptr;
        if (is_write && v.len > 0) {
            std::memcpy(slice_ptr, v.ptr, v.len);
        }
        struct iovec iov;
        iov.iov_base = slice_ptr;
        iov.iov_len = v.len;
        req->iovecs.push_back(iov);
        cursor += v.len;
    }
    return true;
}

[[nodiscard]] static inline bool ParseBatchPathsArray(
    Napi::Env env,
    const Napi::Array& paths_arr,
    uint32_t n,
    ShardedBatchJob* job,
    const char* non_string_msg = "All paths in batch must be strings"
) {
    job->items.resize(n);
    for (uint32_t i = 0; i < n; ++i) {
        Napi::Value v = paths_arr.Get(i);
        if (env.IsExceptionPending()) {
            return false;
        }
        if (!v.IsString()) {
            Napi::TypeError::New(env, non_string_msg).ThrowAsJavaScriptException();
            return false;
        }
        auto parsed = ParsePathValue(env, v, "path");
        if (!parsed) {
            return false;
        }
        job->items[i].path = std::move(*parsed);
        job->items[i].target_shard = (n > 0)
            ? static_cast<uint32_t>((static_cast<uint64_t>(i) * SHARD_COUNT) / n)
            : 0U;
    }
    return true;
}

static inline bool CopyStagedReadToView(IORequest* req) {
    char* dst_ptr = nullptr;
    size_t dst_len = 0;
    if (!ExtractArrayBufferView(req->write_buf_ref.Value(), &dst_ptr, &dst_len) ||
        req->target_view_offset > dst_len ||
        req->size > dst_len - req->target_view_offset) {
        return false;
    }
    if (req->size > 0 && req->buffer != nullptr) {
        std::memcpy(dst_ptr + req->target_view_offset, req->buffer, req->size);
    }
    return true;
}

static inline bool CopyStagedReadvToViews(IORequest* req) {
    for (size_t i = 0; i < req->iovec_refs.size(); ++i) {
        char* dst_ptr = nullptr;
        size_t dst_len = 0;
        if (!ExtractArrayBufferView(req->iovec_refs[i].Value(), &dst_ptr, &dst_len) ||
            dst_len < req->iovecs[i].iov_len) {
            return false;
        }
    }
    size_t remaining = req->size;
    size_t cursor = 0;
    for (size_t i = 0; i < req->iovec_refs.size() && remaining > 0; ++i) {
        size_t to_copy = std::min(remaining, req->iovecs[i].iov_len);
        if (to_copy > 0 && req->buffer != nullptr) {
            char* dst_ptr = nullptr;
            size_t dst_len = 0;
            (void)ExtractArrayBufferView(req->iovec_refs[i].Value(), &dst_ptr, &dst_len);
            std::memcpy(dst_ptr, req->buffer + cursor, to_copy);
            cursor += to_copy;
            remaining -= to_copy;
        }
    }
    return true;
}

#endif // URING_FS_INTERNAL_NAPI_PARSE_HPP

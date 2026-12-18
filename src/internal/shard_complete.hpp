#ifndef URING_FS_INTERNAL_SHARD_COMPLETE_HPP
#define URING_FS_INTERNAL_SHARD_COMPLETE_HPP

#include "ring_state.hpp"

static inline void RejectShardJobPending(ShardedBatchJob* job) {
    if (job->env.IsExceptionPending()) {
        Napi::Error err = job->env.GetAndClearPendingException();
        job->deferred.Reject(err.Value());
    } else {
        job->deferred.Reject(Napi::Error::New(job->env, "Failed to allocate batch completion result").Value());
    }
}

[[nodiscard]] static inline bool CheckPendingReject(ShardedBatchJob* job, bool extra_fail = false) {
    if (!job->env.IsExceptionPending() && !extra_fail) return false;
    RejectShardJobPending(job);
    return true;
}

static inline void ResolveShardWriteJob(ShardedBatchJob* job) {
    size_t n = job->items.size();
    bool any_err = false;
    for (const auto& it : job->items) {
        if (it.saved_errno != 0) {
            any_err = true;
            break;
        }
    }
    if (!any_err) {
        job->deferred.Resolve(job->env.Null());
        return;
    }
    Napi::Int32Array errs = Napi::Int32Array::New(job->env, n * 2);
    if (CheckPendingReject(job, n > 0 && errs.Data() == nullptr)) return;
    int32_t* ep = errs.Data();
    for (size_t i = 0; i < n; ++i) {
        ep[i * 2] = -job->items[i].saved_errno;
        ep[i * 2 + 1] = ToUnderlying(job->items[i].syscall_id);
    }
    job->deferred.Resolve(errs);
}

static inline void ResolveShardReadJob(ShardedBatchJob* job) {
    size_t n = job->items.size();
    Napi::Array slabs_arr = Napi::Array::New(job->env, SHARD_COUNT);
    if (CheckPendingReject(job)) return;
    for (uint32_t s = 0; s < SHARD_COUNT; ++s) {
        if (job->slabs[s].data != nullptr && job->slabs[s].len > 0) {
            char* raw = job->slabs[s].data;
            size_t len = job->slabs[s].len;
            if (len < job->slabs[s].cap) {
                char* shrunk = static_cast<char*>(std::realloc(raw, len));
                if (shrunk != nullptr) {
                    raw = shrunk;
                    job->slabs[s].data = shrunk;
                    job->slabs[s].cap = len;
                }
            }
            Napi::Buffer<char> buf = Napi::Buffer<char>::New(
                job->env, raw, len, [](Napi::Env, char* p) { std::free(p); }
            );
            if (CheckPendingReject(job)) return;
            job->slabs[s].data = nullptr;
            job->slabs[s].len = 0;
            job->slabs[s].cap = 0;
            slabs_arr.Set(s, buf);
        } else {
            slabs_arr.Set(s, job->env.Null());
        }
    }

    Napi::Float64Array meta = Napi::Float64Array::New(job->env, n * 3);
    if (CheckPendingReject(job, n > 0 && meta.Data() == nullptr)) return;
    double* mp = meta.Data();
    for (size_t i = 0; i < n; ++i) {
        const auto& it = job->items[i];
        if (it.saved_errno != 0) {
            mp[i * 3] = -static_cast<double>(it.saved_errno);
            mp[i * 3 + 1] = static_cast<double>(ToUnderlying(it.syscall_id));
            mp[i * 3 + 2] = 0.0;
        } else {
            mp[i * 3] = static_cast<double>(it.shard_idx);
            mp[i * 3 + 1] = static_cast<double>(it.slab_offset);
            mp[i * 3 + 2] = static_cast<double>(it.bytes_read);
        }
    }
    Napi::Object out = Napi::Object::New(job->env);
    if (CheckPendingReject(job)) return;
    out.Set("slabs", slabs_arr);
    out.Set("meta", meta);
    job->deferred.Resolve(out);
}

static inline void ResolveShardStatxJob(ShardedBatchJob* job) {
    const auto& sp = job->statx_payload();
    Napi::Float64Array out = Napi::Float64Array::New(job->env, sp.stat_packed.size());
    if (CheckPendingReject(job, sp.stat_packed.size() > 0 && out.Data() == nullptr)) return;
    if (!sp.stat_packed.empty()) {
        std::memcpy(out.Data(), sp.stat_packed.data(), sp.stat_packed.size() * sizeof(double));
    }
    job->deferred.Resolve(out);
}

static inline std::string FormatReaddirEntryPath(
    const ReaddirRawEntry& ent,
    bool include_parent
) {
    if (include_parent && !ent.parent_rel.empty()) {
        std::string full;
        full.reserve(ent.parent_rel.size() + 1 + ent.name.size());
        full.append(ent.parent_rel);
        full.push_back('/');
        full.append(ent.name);
        return full;
    }
    return ent.name;
}

template <typename GetSvFn>
static inline std::string PackNulSeparatedStrings(size_t count, GetSvFn&& get_sv) {
    if (count == 0) return {};
    size_t total_bytes = count - 1;
    for (size_t i = 0; i < count; ++i) {
        total_bytes += get_sv(i).size();
    }
    std::string packed;
    packed.reserve(total_bytes);
    for (size_t i = 0; i < count; ++i) {
        auto sv = get_sv(i);
        packed.append(sv.data(), sv.size());
        if (i + 1 < count) packed.push_back('\0');
    }
    return packed;
}

static inline void ResolveShardReaddirJob(ShardedBatchJob* job) {
    const auto& rp = job->readdir_payload();
    if (job->job_errno != 0) {
        job->deferred.Reject(CreateErrnoError(job->env, job->job_errno, "scandir", rp.dir_path));
        return;
    }

    size_t m = rp.entries.size();
    bool want_dirents = rp.with_types || rp.with_stat;

    Napi::Value dtypes_val = job->env.Null();
    Napi::Uint8Array dtypes;
    if (want_dirents) {
        dtypes = Napi::Uint8Array::New(job->env, m);
        if (CheckPendingReject(job, m > 0 && dtypes.Data() == nullptr)) return;
        dtypes_val = dtypes;
    }

    Napi::Value names_val = job->env.Null();
    Napi::Value names_packed_val = job->env.Null();
    Napi::Value parent_rels_packed_val = job->env.Null();

    const bool include_parent = !want_dirents && rp.recursive;
    const bool pack_parents = want_dirents && rp.recursive;
    if (m == 0) {
        names_val = Napi::Array::New(job->env, 0);
        if (CheckPendingReject(job)) return;
    } else if (rp.buffer_names) {
        Napi::Array names = Napi::Array::New(job->env, m);
        if (CheckPendingReject(job)) return;
        uint8_t* dp = want_dirents ? dtypes.Data() : nullptr;
        for (size_t i = 0; i < m; ++i) {
            const auto& ent = rp.entries[i];
            std::string formatted = FormatReaddirEntryPath(ent, include_parent);
            Napi::Buffer<char> buf = Napi::Buffer<char>::Copy(job->env, formatted.data(), formatted.size());
            if (CheckPendingReject(job)) return;
            names.Set(static_cast<uint32_t>(i), buf);
            if (CheckPendingReject(job)) return;
            if (want_dirents) {
                dp[i] = ent.d_type;
            }
        }
        names_val = names;
    } else {
        std::string packed_names = PackNulSeparatedStrings(m, [&](size_t i) {
            return FormatReaddirEntryPath(rp.entries[i], include_parent);
        });
        if (want_dirents) {
            uint8_t* dp = dtypes.Data();
            for (size_t i = 0; i < m; ++i) {
                dp[i] = rp.entries[i].d_type;
            }
        }
        names_packed_val = Napi::String::New(job->env, packed_names);
        if (CheckPendingReject(job)) return;
    }
    if (m > 0 && pack_parents) {
        std::string packed_parents = PackNulSeparatedStrings(m, [&](size_t i) -> std::string_view {
            return rp.entries[i].parent_rel;
        });
        parent_rels_packed_val = Napi::String::New(job->env, packed_parents);
        if (CheckPendingReject(job)) return;
    }

    Napi::Value stats_val = job->env.Null();
    if (rp.with_stat) {
        Napi::Float64Array stats = Napi::Float64Array::New(job->env, rp.stat_packed.size());
        if (CheckPendingReject(job, rp.stat_packed.size() > 0 && stats.Data() == nullptr)) return;
        if (!rp.stat_packed.empty()) {
            std::memcpy(stats.Data(), rp.stat_packed.data(), rp.stat_packed.size() * sizeof(double));
        }
        stats_val = stats;
    }

    Napi::Object out = Napi::Object::New(job->env);
    if (CheckPendingReject(job)) return;
    out.Set("names", names_val);
    out.Set("namesPacked", names_packed_val);
    if (want_dirents && rp.recursive) {
        out.Set("parentRelsPacked", parent_rels_packed_val);
    }
    out.Set("dtypes", dtypes_val);
    out.Set("stats", stats_val);
    job->deferred.Resolve(out);
}

static inline void ResolveShardPosixJob(ShardedBatchJob* job) {
    const auto& pp = job->posix_payload();
    if (job->job_errno != 0) {
        const char* sys = pp.syscall_name ? pp.syscall_name : "posix";
        job->deferred.Reject(CreateErrnoError(job->env, job->job_errno, sys, pp.path));
        return;
    }
    if (pp.op == PosixOffloadOp::ReadlinkBatch || pp.op == PosixOffloadOp::RealpathBatch) {
        size_t n = job->items.size();
        bool any_err = false;
        for (const auto& it : job->items) {
            if (it.saved_errno != 0) {
                any_err = true;
                break;
            }
        }
        std::string packed = PackNulSeparatedStrings(n, [&](size_t i) -> std::string_view {
            return (job->items[i].saved_errno == 0) ? std::string_view(job->items[i].owned_utf8) : std::string_view{};
        });
        Napi::String packed_str = Napi::String::New(job->env, packed);
        if (CheckPendingReject(job)) return;
        Napi::Value errs_val = job->env.Null();
        if (any_err) {
            Napi::Int32Array errs = Napi::Int32Array::New(job->env, n);
            if (CheckPendingReject(job, n > 0 && errs.Data() == nullptr)) return;
            int32_t* ep = errs.Data();
            for (size_t i = 0; i < n; ++i) {
                ep[i] = -job->items[i].saved_errno;
            }
            errs_val = errs;
        }
        Napi::Object out = Napi::Object::New(job->env);
        if (CheckPendingReject(job)) return;
        out.Set("packed", packed_str);
        out.Set("errs", errs_val);
        job->deferred.Resolve(out);
        return;
    }
    if (pp.op == PosixOffloadOp::MkdirRecursive) {
        if (!pp.has_result) {
            job->deferred.Resolve(job->env.Undefined());
            return;
        }
        Napi::String res_str = Napi::String::New(job->env, pp.result_str);
        if (CheckPendingReject(job)) return;
        job->deferred.Resolve(res_str);
        return;
    }
    bool returns_str_or_buf =
        pp.op == PosixOffloadOp::Readlink ||
        pp.op == PosixOffloadOp::Realpath ||
        pp.op == PosixOffloadOp::Mkdtemp;
    if (returns_str_or_buf) {
        if (pp.return_buffer) {
            Napi::Buffer<char> buf = Napi::Buffer<char>::Copy(
                job->env, pp.result_str.data(), pp.result_str.size()
            );
            if (CheckPendingReject(job)) return;
            job->deferred.Resolve(buf);
        } else {
            Napi::String res_str = Napi::String::New(job->env, pp.result_str);
            if (CheckPendingReject(job)) return;
            job->deferred.Resolve(res_str);
        }
        return;
    }
    job->deferred.Resolve(job->env.Undefined());
}

static inline void ResolveShardBatchJob(RingContext* ctx, ShardedBatchJob* job) {
    ctx->stats.total_sqes_prepared += job->total_sqes.load(std::memory_order_relaxed);
    ctx->stats.total_submit_syscalls += job->total_submits.load(std::memory_order_relaxed);
    ctx->stats.total_cqes_reaped += job->total_cqes.load(std::memory_order_relaxed);

    size_t weight = job->active_req_weight > 0 ? job->active_req_weight : job->items.size();
    if (ctx->active_requests >= weight) {
        ctx->active_requests -= weight;
    } else {
        ctx->active_requests = 0;
    }

    Napi::HandleScope scope(job->env);
    Napi::CallbackScope cb_scope(job->env, ctx->async_context);

    std::visit(Overloaded{
        [job](BatchWritePayload&)   { ResolveShardWriteJob(job); },
        [job](BatchStatxPayload&)   { ResolveShardStatxJob(job); },
        [job](BatchReaddirPayload&) { ResolveShardReaddirJob(job); },
        [job](BatchPosixPayload&)   { ResolveShardPosixJob(job); },
        [job](BatchReadPayload&)    { ResolveShardReadJob(job); },
    }, job->payload);
}

#endif // URING_FS_INTERNAL_SHARD_COMPLETE_HPP

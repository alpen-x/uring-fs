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
    if (job->env.IsExceptionPending() || errs.Data() == nullptr) {
        RejectShardJobPending(job);
        return;
    }
    int32_t* ep = errs.Data();
    for (size_t i = 0; i < n; ++i) {
        ep[i * 2] = -job->items[i].saved_errno;
        ep[i * 2 + 1] = static_cast<int32_t>(job->items[i].syscall_id);
    }
    job->deferred.Resolve(errs);
}

static inline void ResolveShardReadJob(ShardedBatchJob* job) {
    size_t n = job->items.size();
    Napi::Array slabs_arr = Napi::Array::New(job->env, SHARD_COUNT);
    if (job->env.IsExceptionPending()) {
        RejectShardJobPending(job);
        return;
    }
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
                job->env,
                raw,
                len,
                [](Napi::Env, char* p) { std::free(p); }
            );
            if (job->env.IsExceptionPending()) {
                RejectShardJobPending(job);
                return;
            }
            job->slabs[s].data = nullptr;
            job->slabs[s].len = 0;
            job->slabs[s].cap = 0;
            slabs_arr.Set(s, buf);
        } else {
            slabs_arr.Set(s, job->env.Null());
        }
    }

    Napi::Float64Array meta = Napi::Float64Array::New(job->env, n * 3);
    if (job->env.IsExceptionPending() || meta.Data() == nullptr) {
        RejectShardJobPending(job);
        return;
    }
    double* mp = meta.Data();
    for (size_t i = 0; i < n; ++i) {
        const auto& it = job->items[i];
        if (it.saved_errno != 0) {
            mp[i * 3] = -static_cast<double>(it.saved_errno);
            mp[i * 3 + 1] = static_cast<double>(it.syscall_id);
            mp[i * 3 + 2] = 0.0;
        } else {
            mp[i * 3] = static_cast<double>(it.shard_idx);
            mp[i * 3 + 1] = static_cast<double>(it.slab_offset);
            mp[i * 3 + 2] = static_cast<double>(it.bytes_read);
        }
    }
    Napi::Object out = Napi::Object::New(job->env);
    if (job->env.IsExceptionPending()) {
        RejectShardJobPending(job);
        return;
    }
    out.Set("slabs", slabs_arr);
    out.Set("meta", meta);
    job->deferred.Resolve(out);
}

static inline void ResolveShardStatxJob(ShardedBatchJob* job) {
    Napi::Float64Array out = Napi::Float64Array::New(job->env, job->stat_packed.size());
    if (job->env.IsExceptionPending() || (job->stat_packed.size() > 0 && out.Data() == nullptr)) {
        RejectShardJobPending(job);
        return;
    }
    if (!job->stat_packed.empty()) {
        std::memcpy(out.Data(), job->stat_packed.data(), job->stat_packed.size() * sizeof(double));
    }
    job->deferred.Resolve(out);
}

static inline void ResolveShardReaddirJob(ShardedBatchJob* job) {
    if (job->job_errno != 0) {
        job->deferred.Reject(CreateErrnoError(job->env, job->job_errno, "scandir", job->dir_path));
        return;
    }

    size_t m = job->dir_entries.size();
    bool want_dirents = job->readdir_with_types || job->readdir_with_stat;

    Napi::Value dtypes_val = job->env.Null();
    Napi::Uint8Array dtypes;
    if (want_dirents) {
        dtypes = Napi::Uint8Array::New(job->env, m);
        if (job->env.IsExceptionPending() || (m > 0 && dtypes.Data() == nullptr)) {
            RejectShardJobPending(job);
            return;
        }
        dtypes_val = dtypes;
    }

    Napi::Value names_val = job->env.Null();
    Napi::Value names_packed_val = job->env.Null();
    Napi::Value parent_rels_val = job->env.Null();
    Napi::Value parent_rels_packed_val = job->env.Null();

    if (m == 0) {
        names_val = Napi::Array::New(job->env, 0);
        if (job->env.IsExceptionPending()) {
            RejectShardJobPending(job);
            return;
        }
    } else if (job->readdir_buffer_names) {
        Napi::Array names = Napi::Array::New(job->env, m);
        if (job->env.IsExceptionPending()) {
            RejectShardJobPending(job);
            return;
        }
        bool pack_parents = want_dirents && job->readdir_recursive;
        std::string packed_parents;
        if (pack_parents) {
            size_t p_bytes = m - 1;
            for (const auto& ent : job->dir_entries) {
                p_bytes += ent.parent_rel.size();
            }
            packed_parents.reserve(p_bytes);
        }
        uint8_t* dp = want_dirents ? dtypes.Data() : nullptr;
        for (size_t i = 0; i < m; ++i) {
            const auto& ent = job->dir_entries[i];
            std::string full_rel;
            const std::string* name_ptr = &ent.name;
            if (!want_dirents && job->readdir_recursive && !ent.parent_rel.empty()) {
                full_rel = ent.parent_rel + "/" + ent.name;
                name_ptr = &full_rel;
            }
            Napi::Buffer<char> buf = Napi::Buffer<char>::Copy(job->env, name_ptr->data(), name_ptr->size());
            if (job->env.IsExceptionPending()) {
                RejectShardJobPending(job);
                return;
            }
            names.Set(static_cast<uint32_t>(i), buf);
            if (job->env.IsExceptionPending()) {
                RejectShardJobPending(job);
                return;
            }
            if (want_dirents) {
                dp[i] = ent.d_type;
                if (pack_parents) {
                    packed_parents.append(ent.parent_rel);
                    if (i + 1 < m) packed_parents.push_back('\0');
                }
            }
        }
        names_val = names;
        if (pack_parents) {
            parent_rels_packed_val = Napi::String::New(job->env, packed_parents);
            if (job->env.IsExceptionPending()) {
                RejectShardJobPending(job);
                return;
            }
        }
    } else {
        bool pack_parents = want_dirents && job->readdir_recursive;
        size_t n_bytes = m - 1;
        size_t p_bytes = pack_parents ? (m - 1) : 0;
        for (size_t i = 0; i < m; ++i) {
            const auto& ent = job->dir_entries[i];
            if (!want_dirents && job->readdir_recursive && !ent.parent_rel.empty()) {
                n_bytes += ent.parent_rel.size() + 1 + ent.name.size();
            } else {
                n_bytes += ent.name.size();
            }
            if (pack_parents) {
                p_bytes += ent.parent_rel.size();
            }
        }
        std::string packed_names;
        packed_names.reserve(n_bytes);
        std::string packed_parents;
        if (pack_parents) {
            packed_parents.reserve(p_bytes);
        }
        uint8_t* dp = want_dirents ? dtypes.Data() : nullptr;
        for (size_t i = 0; i < m; ++i) {
            const auto& ent = job->dir_entries[i];
            if (!want_dirents && job->readdir_recursive && !ent.parent_rel.empty()) {
                packed_names.append(ent.parent_rel);
                packed_names.push_back('/');
                packed_names.append(ent.name);
            } else {
                packed_names.append(ent.name);
            }
            if (i + 1 < m) packed_names.push_back('\0');
            if (want_dirents) {
                dp[i] = ent.d_type;
                if (pack_parents) {
                    packed_parents.append(ent.parent_rel);
                    if (i + 1 < m) packed_parents.push_back('\0');
                }
            }
        }
        names_packed_val = Napi::String::New(job->env, packed_names);
        if (job->env.IsExceptionPending()) {
            RejectShardJobPending(job);
            return;
        }
        if (pack_parents) {
            parent_rels_packed_val = Napi::String::New(job->env, packed_parents);
            if (job->env.IsExceptionPending()) {
                RejectShardJobPending(job);
                return;
            }
        }
    }

    Napi::Value stats_val = job->env.Null();
    if (job->readdir_with_stat) {
        Napi::Float64Array stats = Napi::Float64Array::New(job->env, job->stat_packed.size());
        if (job->env.IsExceptionPending() || (job->stat_packed.size() > 0 && stats.Data() == nullptr)) {
            RejectShardJobPending(job);
            return;
        }
        if (!job->stat_packed.empty()) {
            std::memcpy(stats.Data(), job->stat_packed.data(), job->stat_packed.size() * sizeof(double));
        }
        stats_val = stats;
    }

    Napi::Object out = Napi::Object::New(job->env);
    if (job->env.IsExceptionPending()) {
        RejectShardJobPending(job);
        return;
    }
    out.Set("names", names_val);
    out.Set("namesPacked", names_packed_val);
    out.Set("parentRels", parent_rels_val);
    out.Set("parentRelsPacked", parent_rels_packed_val);
    out.Set("dtypes", dtypes_val);
    out.Set("stats", stats_val);
    job->deferred.Resolve(out);
}

static inline void ResolveShardPosixJob(ShardedBatchJob* job) {
    if (job->job_errno != 0) {
        const char* sys = job->posix_syscall_name ? job->posix_syscall_name : "posix";
        job->deferred.Reject(CreateErrnoError(job->env, job->job_errno, sys, job->dir_path));
        return;
    }
    if (job->posix_op == POSIX_OP_READLINK_BATCH || job->posix_op == POSIX_OP_REALPATH_BATCH) {
        size_t n = job->items.size();
        bool any_err = false;
        size_t total_bytes = n > 0 ? (n - 1) : 0;
        for (const auto& it : job->items) {
            if (it.saved_errno != 0) {
                any_err = true;
            } else {
                total_bytes += it.owned_utf8.size();
            }
        }
        std::string packed;
        packed.reserve(total_bytes);
        for (size_t i = 0; i < n; ++i) {
            if (job->items[i].saved_errno == 0) {
                packed.append(job->items[i].owned_utf8);
            }
            if (i + 1 < n) packed.push_back('\0');
        }
        Napi::String packed_str = Napi::String::New(job->env, packed);
        if (job->env.IsExceptionPending()) {
            RejectShardJobPending(job);
            return;
        }
        Napi::Value errs_val = job->env.Null();
        if (any_err) {
            Napi::Int32Array errs = Napi::Int32Array::New(job->env, n);
            if (job->env.IsExceptionPending() || errs.Data() == nullptr) {
                RejectShardJobPending(job);
                return;
            }
            int32_t* ep = errs.Data();
            for (size_t i = 0; i < n; ++i) {
                ep[i] = -job->items[i].saved_errno;
            }
            errs_val = errs;
        }
        Napi::Object out = Napi::Object::New(job->env);
        if (job->env.IsExceptionPending()) {
            RejectShardJobPending(job);
            return;
        }
        out.Set("packed", packed_str);
        out.Set("errs", errs_val);
        job->deferred.Resolve(out);
        return;
    }
    if (job->posix_op == POSIX_OP_MKDIR_RECURSIVE) {
        if (!job->posix_has_result) {
            job->deferred.Resolve(job->env.Undefined());
            return;
        }
        Napi::String res_str = Napi::String::New(job->env, job->posix_result_str);
        if (job->env.IsExceptionPending()) {
            RejectShardJobPending(job);
            return;
        }
        job->deferred.Resolve(res_str);
        return;
    }
    bool returns_str_or_buf =
        job->posix_op == POSIX_OP_READLINK ||
        job->posix_op == POSIX_OP_REALPATH ||
        job->posix_op == POSIX_OP_MKDTEMP;
    if (returns_str_or_buf) {
        if (job->posix_return_buffer) {
            Napi::Buffer<char> buf = Napi::Buffer<char>::Copy(
                job->env, job->posix_result_str.data(), job->posix_result_str.size()
            );
            if (job->env.IsExceptionPending()) {
                RejectShardJobPending(job);
                return;
            }
            job->deferred.Resolve(buf);
        } else {
            Napi::String res_str = Napi::String::New(job->env, job->posix_result_str);
            if (job->env.IsExceptionPending()) {
                RejectShardJobPending(job);
                return;
            }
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

    switch (job->kind) {
        case BATCH_JOB_WRITE:
            ResolveShardWriteJob(job);
            break;
        case BATCH_JOB_STATX:
            ResolveShardStatxJob(job);
            break;
        case BATCH_JOB_READDIR:
            ResolveShardReaddirJob(job);
            break;
        case BATCH_JOB_POSIX:
            ResolveShardPosixJob(job);
            break;
        case BATCH_JOB_READ:
        default:
            ResolveShardReadJob(job);
            break;
    }
}

#endif // URING_FS_INTERNAL_SHARD_COMPLETE_HPP

#ifndef URING_FS_INTERNAL_IO_REQUEST_LIFECYCLE_HPP
#define URING_FS_INTERNAL_IO_REQUEST_LIFECYCLE_HPP

// Included from ring_state.hpp after RingContext is complete.

static inline bool AllocateReadBuffer(IORequest* req) {
    if (req->buffer != nullptr) {
        return true;
    }
    RingContext* ctx = req->ctx;
    if (!ctx) {
        return false;
    }
    if (req->size <= ctx->default_optimistic_read_size && ctx->default_optimistic_read_size > 0) {
        req->buffer = ctx->optimistic_pool.Acquire(ctx->default_optimistic_read_size, ctx->default_optimistic_read_size);
        req->buffer_capacity = req->buffer ? ctx->default_optimistic_read_size : 0;
    } else {
        size_t alloc_size = req->size > 0 ? req->size : 1;
        req->buffer = static_cast<char*>(std::malloc(alloc_size));
        req->buffer_capacity = req->buffer ? alloc_size : 0;
    }
    return req->buffer != nullptr;
}

inline IORequest::IORequest(RingContext* c, Napi::Env e, OperationType o, RequestStage initial_stage, std::string p)
    : ctx(c),
      env(e),
      deferred(Napi::Promise::Deferred::New(e)),
      op(o),
      stage(initial_stage),
      path(std::move(p)) {
    if (ctx != nullptr) {
        cancel_token = ++ctx->next_cancel_token;
        ctx->cancel_map.emplace(cancel_token, this);
        next_live = ctx->live_requests_head;
        if (ctx->live_requests_head != nullptr) {
            ctx->live_requests_head->prev_live = this;
        }
        ctx->live_requests_head = this;
    }
}

inline IORequest::~IORequest() {
    if (ctx != nullptr && cancel_token != 0) {
        ctx->cancel_map.erase(cancel_token);
        cancel_token = 0;
    }
    if (prev_live != nullptr) {
        prev_live->next_live = next_live;
    } else if (ctx != nullptr && ctx->live_requests_head == this) {
        ctx->live_requests_head = next_live;
    }
    if (next_live != nullptr) {
        next_live->prev_live = prev_live;
    }
    prev_live = nullptr;
    next_live = nullptr;

    if (owns_fixed_lease && fixed_slot >= 0 && ctx != nullptr) {
        ctx->fixed_buffers.ReleaseAndDrainIdle(
            fixed_lease_id, &ctx->ring, ctx->ring_supported, ctx->napi_env_raw
        );
        fixed_slot = -1;
        fixed_lease_id = 0;
    }
    if (buffer != nullptr && !buffer_is_external) {
        if (ctx != nullptr) {
            ctx->optimistic_pool.Release(buffer, buffer_capacity, ctx->default_optimistic_read_size);
        } else {
            std::free(buffer);
        }
        buffer = nullptr;
    }
    for (auto& s : batch_slices) {
        if (s.buffer != nullptr) {
            std::free(s.buffer);
            s.buffer = nullptr;
        }
    }
    if (owns_descriptor) {
        if (direct_slot >= 0 && direct_slot < DIRECT_FD_TABLE_SIZE &&
            ctx != nullptr && ctx->ring_supported && ctx->direct_slots.supported) {
            ctx->direct_slots.UnregisterAndFree(&ctx->ring, direct_slot);
            direct_slot = -1;
        }
        if (fd >= 0) {
            close(fd);
            fd = -1;
        }
        if (dest_fd >= 0) {
            close(dest_fd);
            dest_fd = -1;
        }
    }
    if (owns_dir_fd && dir_fd >= 0) {
        close(dir_fd);
        dir_fd = AT_FDCWD;
        owns_dir_fd = false;
    }
    if (pipefd[0] >= 0) {
        close(pipefd[0]);
        pipefd[0] = -1;
    }
    if (pipefd[1] >= 0) {
        close(pipefd[1]);
        pipefd[1] = -1;
    }
    if (!write_buf_ref.IsEmpty()) {
        write_buf_ref.Reset();
    }
}

#endif // URING_FS_INTERNAL_IO_REQUEST_LIFECYCLE_HPP

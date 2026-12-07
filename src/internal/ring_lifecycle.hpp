#ifndef URING_FS_INTERNAL_RING_LIFECYCLE_HPP
#define URING_FS_INTERNAL_RING_LIFECYCLE_HPP

static void DisarmPrepareHookIfNeeded(RingContext* ctx) {
    if (ctx->flush_hooks_active && ctx->handles_initialized && ctx->prepare_handle && ctx->check_handle) {
        uv_prepare_stop(ctx->prepare_handle);
        uv_check_stop(ctx->check_handle);
        ctx->flush_hooks_active = false;
    }
}

static void ArmPrepareHookIfNeeded(RingContext* ctx) {
    if (!ctx->in_poll_callback && !ctx->flush_hooks_active && ctx->handles_initialized && ctx->prepare_handle && ctx->check_handle) {
        uv_prepare_start(ctx->prepare_handle, OnPrepareFlush);
        uv_check_start(ctx->check_handle, OnCheckFlush);
        ctx->flush_hooks_active = true;
    }
}

static void FlushSubmissions(RingContext* ctx) {
    if (ctx->unsubmitted_sqes == 0 || !ctx->ring_supported) {
        return;
    }
    int ret = -EINTR;
    for (int attempt = 0; attempt < 8; ++attempt) {
        ret = io_uring_submit(&ctx->ring);
        if (ret != -EINTR) {
            break;
        }
    }
    if (ret >= 0) {
        ctx->stats.total_submit_syscalls++;
        if (static_cast<uint32_t>(ret) <= ctx->unsubmitted_sqes) {
            ctx->unsubmitted_sqes -= static_cast<uint32_t>(ret);
        } else {
            ctx->unsubmitted_sqes = 0;
        }
    } else if (ret != -EBUSY) {
        ctx->unsubmitted_sqes = 0;
        DisarmPrepareHookIfNeeded(ctx);
    }
}

static void EnqueueAsyncClose(RingContext* ctx, int fd) {
    if (fd < 0) return;
    if (!ctx || !ctx->ring_supported || ctx->in_flight_sqes >= ctx->stats.queue_depth) {
        close(fd);
        return;
    }
    struct io_uring_sqe* sqe = io_uring_get_sqe(&ctx->ring);
    if (!sqe && ctx->unsubmitted_sqes > 0) {
        FlushSubmissions(ctx);
        sqe = io_uring_get_sqe(&ctx->ring);
    }
    if (sqe) {
        io_uring_prep_close(sqe, fd);
        io_uring_sqe_set_data(sqe, nullptr);
        ctx->unsubmitted_sqes++;
        ctx->in_flight_sqes++;
        ctx->stats.total_sqes_prepared++;
    } else {
        close(fd);
    }
}

// Fire-and-forget close for a direct descriptor slot.
// Encodes `(slot << 1) | 1ULL` in CQE user_data so the slot is returned to the free list
// only after the kernel confirms the direct descriptor is closed.
static void EnqueueAsyncCloseDirect(RingContext* ctx, int slot) {
    if (slot < 0) return;
    if (!ctx || !ctx->ring_supported || ctx->in_flight_sqes >= ctx->stats.queue_depth) {
        if (ctx && ctx->ring_supported) {
            int empty_fd = -1;
            io_uring_register_files_update(&ctx->ring, static_cast<unsigned>(slot), &empty_fd, 1);
            ctx->direct_slots.Free(slot);
        }
        return;
    }
    struct io_uring_sqe* sqe = io_uring_get_sqe(&ctx->ring);
    if (!sqe && ctx->unsubmitted_sqes > 0) {
        FlushSubmissions(ctx);
        sqe = io_uring_get_sqe(&ctx->ring);
    }
    if (sqe) {
        io_uring_prep_close_direct(sqe, static_cast<unsigned>(slot));
        uint64_t tagged_slot = (static_cast<uint64_t>(static_cast<uint32_t>(slot)) << 1) | 1ULL;
        io_uring_sqe_set_data64(sqe, tagged_slot);
        ctx->unsubmitted_sqes++;
        ctx->in_flight_sqes++;
        ctx->stats.total_sqes_prepared++;
    } else {
        int empty_fd = -1;
        io_uring_register_files_update(&ctx->ring, static_cast<unsigned>(slot), &empty_fd, 1);
        ctx->direct_slots.Free(slot);
    }
}

static void CloseCopyPipes(IORequest* req) {
    if (req->pipefd[0] >= 0) {
        close(req->pipefd[0]);
        req->pipefd[0] = -1;
    }
    if (req->pipefd[1] >= 0) {
        close(req->pipefd[1]);
        req->pipefd[1] = -1;
    }
}

static void ClosePollHandle(RingContext* ctx) {
    if (ctx->poll_handle != nullptr) {
        uv_poll_t* old_poll = ctx->poll_handle;
        ctx->poll_handle = nullptr;
        old_poll->data = ctx;
        uv_poll_stop(old_poll);
        ctx->pending_uv_closes++;
        uv_close(reinterpret_cast<uv_handle_t*>(old_poll), RingContext::OnUvHandleClosed);
    }
}

static void InitPollHandle(RingContext* ctx) {
    ctx->poll_handle = new uv_poll_t();
    ctx->poll_handle->data = ctx;
    uv_poll_init(ctx->loop, ctx->poll_handle, ctx->ring.ring_fd);
    uv_poll_start(ctx->poll_handle, UV_READABLE, OnPollReadable);
    if (!ctx->poll_refd) {
        uv_unref(reinterpret_cast<uv_handle_t*>(ctx->poll_handle));
    }
}

static void RefEventLoopIfNeeded(RingContext* ctx) {
    if (!ctx->poll_refd && ctx->handles_initialized && ctx->poll_handle != nullptr) {
        uv_ref(reinterpret_cast<uv_handle_t*>(ctx->poll_handle));
        ctx->poll_refd = true;
    }
    if (ctx->active_requests > ctx->stats.peak_in_flight) {
        ctx->stats.peak_in_flight = ctx->active_requests;
    }
}

static void UnrefEventLoopIfIdle(RingContext* ctx) {
    if (ctx->active_requests == 0 && ctx->in_flight_sqes == 0 &&
        (!ctx->shard_pool || !ctx->shard_pool->HasActiveWork()) &&
        ctx->poll_refd && ctx->handles_initialized && ctx->poll_handle != nullptr) {
        uv_unref(reinterpret_cast<uv_handle_t*>(ctx->poll_handle));
        ctx->poll_refd = false;
    }
}

// Safely tears down and re-initializes the io_uring instance if no operations or live direct-FD
// handles are active. Used both for credential resets (CVE-2024-22017) and runtime configure({ restrictions }).
static bool ReinitIdleRing(RingContext* ctx, bool is_credential_reset = false) {
    if (!ctx || !ctx->ring_supported) return false;

    if (ctx->unsubmitted_sqes > 0) {
        FlushSubmissions(ctx);
    }

    if (ctx->active_requests > 0 || ctx->in_flight_sqes > 0 || ctx->direct_slots.AnyInUse() ||
        (ctx->shard_pool && ctx->shard_pool->HasActiveWork())) {
        return false;
    }

    ClosePollHandle(ctx);
    io_uring_queue_exit(&ctx->ring);

    int ret = InitRingWithRestrictionsAndBestFlags(ctx, ctx->stats.queue_depth);
    if (ret < 0) {
        ctx->ring_supported = false;
        ctx->ring_restrictions_supported = false;
        ctx->restricted_opcodes_count = 0;
        ctx->direct_slots.Reset();
        if (ctx->shard_pool) {
            ctx->shard_pool->StopThreads();
            uv_async_t* ah = ctx->shard_pool->TakeAsyncHandle();
            if (ah != nullptr) {
                ah->data = ctx;
                ctx->pending_uv_closes++;
                uv_close(reinterpret_cast<uv_handle_t*>(ah), RingContext::OnUvHandleClosed);
            }
            ctx->shard_pool.reset();
        }
        if (is_credential_reset) {
            ctx->unsupported_reason = std::string("Failed to reinitialize io_uring after UID/GID change: ") + uv_strerror(ret);
        }
        return false;
    }

    ctx->ring_euid = geteuid();
    ctx->ring_egid = getegid();
    if (is_credential_reset) {
        ctx->stats.credential_resets++;
    }

    InitPollHandle(ctx);
    if (ctx->shard_pool) {
        if (!ctx->shard_pool->ReinitRings(ctx->restrictions_enabled_config, ctx->ring_restrictions_supported)) {
            ctx->shard_pool->StopThreads();
            uv_async_t* ah = ctx->shard_pool->TakeAsyncHandle();
            if (ah != nullptr) {
                ah->data = ctx;
                ctx->pending_uv_closes++;
                uv_close(reinterpret_cast<uv_handle_t*>(ah), RingContext::OnUvHandleClosed);
            }
            ctx->shard_pool.reset();
        }
    }
    return true;
}

// Mitigates CVE-2024-22017: If the process changed UID/GID (e.g. via setuid/setgid) and no operations
// or live direct-FD handles are active, tears down and re-initializes the io_uring instance.
static bool EnsureCredentialsSafe(RingContext* ctx) {
    if (!ctx || !ctx->ring_supported) return false;

    uid_t cur_uid = geteuid();
    gid_t cur_gid = getegid();
    if (cur_uid == ctx->ring_euid && cur_gid == ctx->ring_egid) {
        return true;
    }

    return ReinitIdleRing(ctx, true);
}

#endif // URING_FS_INTERNAL_RING_LIFECYCLE_HPP

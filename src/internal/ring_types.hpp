#ifndef URING_FS_INTERNAL_RING_TYPES_HPP
#define URING_FS_INTERNAL_RING_TYPES_HPP

#include <poll.h>
#include <algorithm>
#include "uring_compat.hpp"

struct RingContext;

enum class LinkSchedResult {
    Scheduled,
    RetryLater,
    FallbackUnlinked,
    FatalOom
};

struct ReapedCqe {
    uint64_t data;
    int32_t res;
};

enum OperationType {
    OP_READ_FILE,
    OP_READ_AT,
    OP_READ_VIEW,
    OP_READ_BATCH_AT,
    OP_READV,
    OP_WRITEV,
    OP_FALLOCATE,
    OP_FADVISE,
    OP_FH_OPEN,
    OP_FH_READ,
    OP_FH_READ_AT,
    OP_FH_READ_VIEW_AT,
    OP_FH_WRITE,
    OP_FH_READV,
    OP_FH_WRITEV,
    OP_FH_FSYNC,
    OP_FH_FALLOCATE,
    OP_FH_FADVISE,
    OP_FH_FTRUNCATE,
    OP_FH_STAT,
    OP_FH_CLOSE,
    OP_WRITE_FILE,
    OP_COPY_FILE,
    OP_STAT,
    OP_LSTAT,
    OP_UNLINK,
    OP_RMDIR,
    OP_MKDIR,
    OP_RENAME,
    OP_SYMLINK,
    OP_LINK,
    OP_FSYNC,
    OP_ACCESS
};

enum RequestStage {
    STAGE_OPEN_DIRFD,
    STAGE_OPEN,
    STAGE_OPEN_DIRECT,
    STAGE_STATX,
    STAGE_OPEN_DEST,
    STAGE_READ,
    STAGE_READ_DIRECT_PAIR2,
    STAGE_READV,
    STAGE_WRITE,
    STAGE_WRITEV,
    STAGE_FALLOCATE,
    STAGE_FADVISE,
    STAGE_FTRUNCATE,
    STAGE_COPY_SPLICE_IN,
    STAGE_COPY_SPLICE_OUT,
    STAGE_FSYNC,
    STAGE_CLOSE,
    STAGE_CLOSE_DIRECT,
    STAGE_UNLINK,
    STAGE_RMDIR,
    STAGE_MKDIR,
    STAGE_RENAME,
    STAGE_SYMLINK,
    STAGE_LINK
};

struct BatchSlice {
    uint64_t file_offset;
    size_t size;
    size_t bytes_read;
    char* buffer;
};

struct IORequest {
    RingContext* ctx;
    Napi::Env env;
    Napi::Promise::Deferred deferred;
    OperationType op;
    RequestStage stage;

    std::string path;
    std::string dest_path;
    std::string dir_path;
    int fd = -1;
    int dest_fd = -1;
    int dir_fd = AT_FDCWD;
    bool owns_dir_fd = false;
    bool use_openat2 = false;
    uint64_t resolve_flags = 0;
    struct open_how open_how_buf = {};
    int pipefd[2] = { -1, -1 };
    int open_flags = 0;
    int copy_flags = 0;
    int access_mode = 0;
    unsigned int fsync_flags = 0;
    bool flush_after_write = false;
    mode_t mode = 0666;

    int direct_slot = -1;
    int fixed_slot = -1;
    uint32_t fixed_lease_id = 0;
    bool owns_fixed_lease = true;
    bool is_linked_chain = false;
    uint32_t pending_linked_cqes = 0;
    int linked_stage_index = 0;
    bool open_succeeded = false;
    bool needs_retry = false;
    bool skip_linked = false;
    bool close_canceled = false;
    bool writev_completed = false;
    bool continue_short_read = false;
    uint64_t cancel_token = 0;
    bool cancel_requested = false;
    bool delegated_to_shard = false;

    bool owns_descriptor = true;
    bool buffer_is_external = false;

    bool optimistic_read = false;
    size_t optimistic_read_size = 0;

    char* buffer = nullptr;
    size_t buffer_capacity = 0;
    size_t target_view_offset = 0;
    const char* write_ptr = nullptr;
    std::string write_str_holder;
    Napi::ObjectReference write_buf_ref;

    size_t size = 0;
    size_t offset = 0;
    uint64_t file_offset = 0;
    size_t write_offset = 0;
    size_t splice_in_pipe = 0;

    int falloc_mode = 0;
    int fadvise_advice = 0;
    std::vector<struct iovec> iovecs;
    std::vector<Napi::Reference<Napi::Object>> iovec_refs;

    std::vector<BatchSlice> batch_slices;
    size_t current_slice_idx = 0;

    int saved_errno = 0;
    const char* failed_syscall = nullptr;
    struct statx stx = {};

    IORequest* prev_live = nullptr;
    IORequest* next_live = nullptr;

    inline IORequest(RingContext* c, Napi::Env e, OperationType o, RequestStage initial_stage, std::string p);

    IORequest(const IORequest&) = delete;
    IORequest& operator=(const IORequest&) = delete;
    IORequest(IORequest&&) = delete;
    IORequest& operator=(IORequest&&) = delete;

    inline void BeginLinkedChain(uint32_t num_sqes, int slot = -2) noexcept {
        if (slot != -2) {
            direct_slot = slot;
            open_succeeded = false;
            writev_completed = false;
        }
        is_linked_chain = true;
        pending_linked_cqes = num_sqes;
        linked_stage_index = 0;
        needs_retry = false;
        close_canceled = false;
    }

    ~IORequest();
};

struct RingStats {
    uint64_t total_requests = 0;
    uint64_t total_sqes_prepared = 0;
    uint64_t total_submit_syscalls = 0;
    uint64_t total_cqes_reaped = 0;
    uint64_t peak_in_flight = 0;
    uint64_t overflow_queued = 0;
    uint64_t credential_resets = 0;
    uint64_t cq_overflows = 0;
    uint64_t cancel_requests = 0;
    uint32_t queue_depth = 0;
};

// Teardown guard: io_uring_queue_exit() tears the kernel context down asynchronously, so io-wq workers
// may still DMA into user buffers after close(). Submits every pending SQE plus an ASYNC_CANCEL(ANY|ALL),
// then reaps CQEs until all `in_flight` completions arrived or `timeout_ms` elapsed.
// Returns true only when the ring is fully quiescent and request buffers are safe to free.
template <typename OnCqeFn>
inline bool DrainRingForShutdown(struct io_uring* r, uint32_t in_flight, int timeout_ms, OnCqeFn&& on_cqe) {
    if (!r || in_flight == 0) return true;
    static constexpr __u64 SHUTDOWN_CANCEL_TAG = ~0ULL - 1ULL;
    struct io_uring_sqe* sqe = io_uring_get_sqe(r);
    if (!sqe) {
        (void)io_uring_submit(r);
        sqe = io_uring_get_sqe(r);
    }
    uint32_t expected = in_flight;
    if (sqe) {
        unsigned cancel_flags = 0;
#ifdef IORING_ASYNC_CANCEL_ANY
        cancel_flags |= IORING_ASYNC_CANCEL_ANY;
#endif
#ifdef IORING_ASYNC_CANCEL_ALL
        cancel_flags |= IORING_ASYNC_CANCEL_ALL;
#endif
        io_uring_prep_cancel64(sqe, 0, static_cast<int>(cancel_flags));
        io_uring_sqe_set_data64(sqe, SHUTDOWN_CANCEL_TAG);
        expected++;
    }
    while (io_uring_sq_ready(r) > 0) {
        int sret;
        do {
            sret = io_uring_submit(r);
        } while (sret == -EINTR);
        if (sret == -EBUSY) {
            bool reaped_any = false;
            struct io_uring_cqe* cqe = nullptr;
            while (io_uring_peek_cqe(r, &cqe) == 0 && cqe != nullptr) {
                reaped_any = true;
                __u64 tag = io_uring_cqe_get_data64(cqe);
                int32_t res = cqe->res;
                io_uring_cqe_seen(r, cqe);
                if (tag != SHUTDOWN_CANCEL_TAG && tag != LIBURING_UDATA_TIMEOUT) {
                    on_cqe(static_cast<uint64_t>(tag), res);
                }
                if (expected > 0) expected--;
                cqe = nullptr;
            }
            if (reaped_any) continue;
            return false;
        }
        if (sret <= 0) return false;
    }

    const bool has_ext_arg = (r->features & IORING_FEAT_EXT_ARG) != 0;
    struct timespec now{};
    clock_gettime(CLOCK_MONOTONIC, &now);
    const int64_t deadline_ns = static_cast<int64_t>(now.tv_sec) * 1000000000LL + now.tv_nsec +
        static_cast<int64_t>(timeout_ms) * 1000000LL;
    while (expected > 0) {
        clock_gettime(CLOCK_MONOTONIC, &now);
        int64_t left_ns = deadline_ns - (static_cast<int64_t>(now.tv_sec) * 1000000000LL + now.tv_nsec);
        if (left_ns <= 0) return false;
        struct io_uring_cqe* cqe = nullptr;
        if (has_ext_arg) {
            struct __kernel_timespec ts{};
            ts.tv_sec = left_ns / 1000000000LL;
            ts.tv_nsec = left_ns % 1000000000LL;
            int wret = io_uring_wait_cqe_timeout(r, &cqe, &ts);
            if (wret == -EINTR) continue;
            if (wret < 0 || cqe == nullptr) return false;
        } else {
            int wret = io_uring_peek_cqe(r, &cqe);
            if (wret == -EAGAIN) {
                struct pollfd pfd{ r->ring_fd, POLLIN, 0 };
                int poll_ms = static_cast<int>(std::min<int64_t>(std::max<int64_t>(1, (left_ns + 999999LL) / 1000000LL), 1000));
                int pret;
                do {
                    pret = ::poll(&pfd, 1, poll_ms);
                } while (pret < 0 && errno == EINTR);
                if (pret < 0) return false;
                if (pret == 0) continue;
                wret = io_uring_peek_cqe(r, &cqe);
                if (wret == -EAGAIN) continue;
            }
            if (wret < 0 || cqe == nullptr) return false;
        }
        unsigned head = 0;
        unsigned total_seen = 0;
        unsigned real_seen = 0;
        io_uring_for_each_cqe(r, head, cqe) {
            total_seen++;
            if (cqe->user_data != LIBURING_UDATA_TIMEOUT) {
                real_seen++;
                if (cqe->user_data != SHUTDOWN_CANCEL_TAG) {
                    on_cqe(static_cast<uint64_t>(cqe->user_data), static_cast<int32_t>(cqe->res));
                }
            }
        }
        io_uring_cq_advance(r, total_seen);
        expected = (real_seen >= expected) ? 0U : (expected - real_seen);
    }
    return true;
}

inline bool DrainRingForShutdown(struct io_uring* r, uint32_t in_flight, int timeout_ms) {
    return DrainRingForShutdown(r, in_flight, timeout_ms, [](uint64_t, int32_t) {});
}

#endif // URING_FS_INTERNAL_RING_TYPES_HPP

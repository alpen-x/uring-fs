#ifndef URING_FS_INTERNAL_RING_INIT_RESTRICTIONS_HPP
#define URING_FS_INTERNAL_RING_INIT_RESTRICTIONS_HPP

#include "uring_compat.hpp"

static constexpr uint8_t ALLOWED_URING_FS_OPCODES_ALL[] = {
    // [0..16] Linux 5.10 core prefix (COUNT_510 = 17)
    IORING_OP_NOP,
    IORING_OP_READV,
    IORING_OP_WRITEV,
    IORING_OP_FSYNC,
    IORING_OP_READ_FIXED,
    IORING_OP_WRITE_FIXED,
    IORING_OP_ASYNC_CANCEL,
    IORING_OP_FALLOCATE,
    IORING_OP_OPENAT,
    IORING_OP_CLOSE,
    IORING_OP_FILES_UPDATE,
    IORING_OP_STATX,
    IORING_OP_READ,
    IORING_OP_WRITE,
    IORING_OP_FADVISE,
    IORING_OP_OPENAT2,
    IORING_OP_SPLICE,
    // [17..18] Linux 5.11 additions (COUNT_511 = 19)
    IORING_OP_RENAMEAT,
    IORING_OP_UNLINKAT,
    // [19..21] Linux 5.15 additions (COUNT_515 = 22)
    IORING_OP_MKDIRAT,
    IORING_OP_SYMLINKAT,
    IORING_OP_LINKAT,
    // [22] Linux 6.9 addition (COUNT_69 = 23)
    IORING_OP_FTRUNCATE,
};

static constexpr uint32_t ALLOWED_URING_FS_OPCODES_COUNT_510 = 17U;
static constexpr uint32_t ALLOWED_URING_FS_OPCODES_COUNT_511 = 19U;
static constexpr uint32_t ALLOWED_URING_FS_OPCODES_COUNT_515 = 22U;
static constexpr uint32_t ALLOWED_URING_FS_OPCODES_COUNT_69 = 23U;
static_assert(
    sizeof(ALLOWED_URING_FS_OPCODES_ALL) / sizeof(ALLOWED_URING_FS_OPCODES_ALL[0]) == ALLOWED_URING_FS_OPCODES_COUNT_69,
    "ALLOWED_URING_FS_OPCODES_ALL must have 23 opcodes"
);

// Initializes io_uring using progressive modern kernel flags (CQSIZE 4x + SINGLE_ISSUER +
// COOP_TASKRUN + TASKRUN_FLAG) when supported, gracefully falling back on older kernels.
// When attach_wq_fd >= 0, first attempts IORING_SETUP_ATTACH_WQ and falls back cleanly if rejected.
inline int InitRingWithBestFlags(
    unsigned depth,
    struct io_uring* r,
    unsigned extra_flags = 0,
    int attach_wq_fd = -1,
    bool* out_wq_attached = nullptr
) {
    if (out_wq_attached) *out_wq_attached = false;
    auto try_tiers = [&](unsigned base_flags, int wq_fd) -> int {
        const unsigned flag_attempts[] = {
            base_flags | IORING_SETUP_CQSIZE | IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_COOP_TASKRUN | IORING_SETUP_TASKRUN_FLAG,
            base_flags | IORING_SETUP_CQSIZE | IORING_SETUP_COOP_TASKRUN | IORING_SETUP_TASKRUN_FLAG,
            base_flags | IORING_SETUP_CQSIZE,
        };
        for (unsigned flags : flag_attempts) {
            struct io_uring_params params = {};
            params.flags = flags;
            params.cq_entries = depth * 4U;
            if (wq_fd >= 0) {
                params.wq_fd = static_cast<__u32>(wq_fd);
            }
            int ret = io_uring_queue_init_params(depth, r, &params);
            if (ret == 0) {
                return 0;
            }
        }
        struct io_uring_params params = {};
        params.flags = base_flags;
        if (wq_fd >= 0) {
            params.wq_fd = static_cast<__u32>(wq_fd);
        }
        return io_uring_queue_init_params(depth, r, &params);
    };

    if (attach_wq_fd >= 0) {
        int ret = try_tiers(extra_flags | IORING_SETUP_ATTACH_WQ, attach_wq_fd);
        if (ret == 0) {
            if (out_wq_attached) *out_wq_attached = true;
            return 0;
        }
    }
    return try_tiers(extra_flags, -1);
}

// Registers an explicit SQE and register-op whitelist on a ring initialized with IORING_SETUP_R_DISABLED,
// then activates the ring via io_uring_enable_rings().
inline int ApplyRingRestrictions(struct io_uring* r, uint32_t* out_allowed_count) {
    static constexpr uint8_t MODERN_REGISTER_OPS[] = {
        IORING_REGISTER_ENABLE_RINGS,
        IORING_REGISTER_FILES,
        IORING_REGISTER_FILES_UPDATE,
        IORING_REGISTER_FILES2,
        IORING_REGISTER_FILES_UPDATE2,
        IORING_REGISTER_BUFFERS,
        IORING_REGISTER_BUFFERS2,
        IORING_REGISTER_BUFFERS_UPDATE,
        IORING_UNREGISTER_BUFFERS,
        IORING_REGISTER_PROBE,
    };
    static constexpr uint8_t CORE_REGISTER_OPS[] = {
        IORING_REGISTER_ENABLE_RINGS,
        IORING_REGISTER_FILES,
        IORING_REGISTER_FILES_UPDATE,
        IORING_REGISTER_BUFFERS,
        IORING_UNREGISTER_BUFFERS,
        IORING_REGISTER_PROBE,
    };

    auto try_register = [r](const uint8_t* sqe_ops, uint32_t sqe_count, const uint8_t* reg_ops, size_t reg_count) -> int {
        InplaceVector<struct io_uring_restriction, 64> res;
        size_t total_res = static_cast<size_t>(sqe_count) + reg_count + 1U;
        if (total_res > res.capacity()) return -EINVAL;
        res.resize(total_res);
        std::memset(res.data(), 0, res.size() * sizeof(struct io_uring_restriction));
        size_t idx = 0;
        for (uint32_t i = 0; i < sqe_count; ++i) {
            res[idx].opcode = IORING_RESTRICTION_SQE_OP;
            res[idx].sqe_op = sqe_ops[i];
            idx++;
        }
        for (size_t i = 0; i < reg_count; ++i) {
            res[idx].opcode = IORING_RESTRICTION_REGISTER_OP;
            res[idx].register_op = reg_ops[i];
            idx++;
        }
        res[idx].opcode = IORING_RESTRICTION_SQE_FLAGS_ALLOWED;
        res[idx].sqe_flags = static_cast<__u8>(
            IOSQE_FIXED_FILE | IOSQE_IO_LINK | IOSQE_IO_HARDLINK | IOSQE_IO_DRAIN | IOSQE_ASYNC
        );
        idx++;
        return io_uring_register_restrictions(r, res.data(), static_cast<unsigned int>(res.size()));
    };

    struct RestrictionTier {
        uint32_t sqe_count;
        const uint8_t* reg_ops;
        size_t reg_count;
    };
    const RestrictionTier tiers[] = {
        { ALLOWED_URING_FS_OPCODES_COUNT_69, MODERN_REGISTER_OPS, sizeof(MODERN_REGISTER_OPS) / sizeof(MODERN_REGISTER_OPS[0]) },
        { ALLOWED_URING_FS_OPCODES_COUNT_515, MODERN_REGISTER_OPS, sizeof(MODERN_REGISTER_OPS) / sizeof(MODERN_REGISTER_OPS[0]) },
        { ALLOWED_URING_FS_OPCODES_COUNT_515, CORE_REGISTER_OPS, sizeof(CORE_REGISTER_OPS) / sizeof(CORE_REGISTER_OPS[0]) },
        { ALLOWED_URING_FS_OPCODES_COUNT_511, CORE_REGISTER_OPS, sizeof(CORE_REGISTER_OPS) / sizeof(CORE_REGISTER_OPS[0]) },
        { ALLOWED_URING_FS_OPCODES_COUNT_510, CORE_REGISTER_OPS, sizeof(CORE_REGISTER_OPS) / sizeof(CORE_REGISTER_OPS[0]) },
    };

    uint32_t registered_count = 0;
    int ret = -EINVAL;
    for (const auto& tier : tiers) {
        ret = try_register(ALLOWED_URING_FS_OPCODES_ALL, tier.sqe_count, tier.reg_ops, tier.reg_count);
        if (ret != -EINVAL) {
            registered_count = tier.sqe_count;
            break;
        }
    }
    if (ret < 0) {
        if (out_allowed_count) *out_allowed_count = 0;
        return ret;
    }
    if (out_allowed_count) *out_allowed_count = registered_count;
    return io_uring_enable_rings(r);
}

inline int InitRingRestrictedOrPlain(
    unsigned depth,
    struct io_uring* r,
    bool want_restrictions,
    bool require_restrictions,
    int attach_wq_fd,
    bool* out_restricted,
    uint32_t* out_allowed_count,
    bool* out_wq_attached = nullptr
) {
    if (out_restricted) *out_restricted = false;
    if (out_allowed_count) *out_allowed_count = 0;
    if (out_wq_attached) *out_wq_attached = false;

    if (want_restrictions) {
        int ret = InitRingWithBestFlags(depth, r, IORING_SETUP_R_DISABLED, attach_wq_fd, out_wq_attached);
        if (ret == 0) {
            uint32_t allowed = 0;
            int rret = ApplyRingRestrictions(r, &allowed);
            if (rret == 0) {
                if (out_restricted) *out_restricted = true;
                if (out_allowed_count) *out_allowed_count = allowed;
                return 0;
            }
            io_uring_queue_exit(r);
            if (require_restrictions) {
                return rret;
            }
        } else if (require_restrictions) {
            return ret;
        }
    }

    return InitRingWithBestFlags(depth, r, 0, attach_wq_fd, out_wq_attached);
}

// Probes once on a freshly initialized idle ring whether disallowed socket opcodes are blocked (-EACCES).
inline void ProbeDisallowedOpcodeIdle(struct io_uring* r, bool* out_restricted, int* out_errno) {
    if (!r) {
        if (out_restricted) *out_restricted = false;
        if (out_errno) *out_errno = -ENOSYS;
        return;
    }
    static constexpr uint8_t PROBE_OP_CONNECT = 16; // IORING_OP_CONNECT (Linux 5.5+)
    struct io_uring_sqe* sqe = io_uring_get_sqe(r);
    if (!sqe) {
        if (out_restricted) *out_restricted = false;
        if (out_errno) *out_errno = -EAGAIN;
        return;
    }
    io_uring_prep_rw(PROBE_OP_CONNECT, sqe, -1, nullptr, 0U, 0ULL);
    io_uring_sqe_set_data64(sqe, 0ULL);

    int sub_ret;
    do {
        sub_ret = io_uring_submit_and_wait(r, 1);
    } while (sub_ret == -EINTR);

    if (sub_ret < 0) {
        if (out_restricted) *out_restricted = false;
        if (out_errno) *out_errno = sub_ret;
        return;
    }

    int res = -EIO;
    struct io_uring_cqe* cqe = nullptr;
    int wait_ret;
    do {
        wait_ret = io_uring_wait_cqe(r, &cqe);
    } while (wait_ret == -EINTR);

    if (wait_ret == 0 && cqe != nullptr) {
        res = cqe->res;
        io_uring_cqe_seen(r, cqe);
    } else if (wait_ret < 0) {
        res = wait_ret;
    }
    if (res >= 0) {
        close(res);
    }
    if (out_restricted) *out_restricted = (res == -EACCES);
    if (out_errno) *out_errno = res;
}

#endif // URING_FS_INTERNAL_RING_INIT_RESTRICTIONS_HPP

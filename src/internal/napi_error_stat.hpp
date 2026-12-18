#ifndef URING_FS_INTERNAL_NAPI_ERROR_STAT_HPP
#define URING_FS_INTERNAL_NAPI_ERROR_STAT_HPP

#include "uring_compat.hpp"

[[nodiscard]] static inline std::string FormatUvErrorMessage(int uv_err) {
    char msg_buf[256];
    const char* msg = uv_strerror_r(uv_err, msg_buf, sizeof(msg_buf));
    return msg ? std::string(msg) : std::string("Unknown error");
}

inline Napi::Object CreateErrnoError(
    Napi::Env env,
    int pos_errno,
    const char* syscall,
    std::string_view path,
    std::string_view dest_path = {}
) {
    int uv_err = -pos_errno;
    char code_buf[64];
    const char* code = uv_err_name_r(uv_err, code_buf, sizeof(code_buf));
    std::string msg = FormatUvErrorMessage(uv_err);

    std::string fullMsg = std::string(code) + ": " + msg + ", " + syscall;
    if (!path.empty()) {
        fullMsg.append(" '");
        fullMsg.append(path);
        fullMsg.push_back('\'');
    }
    if (!dest_path.empty()) {
        fullMsg.append(" -> '");
        fullMsg.append(dest_path);
        fullMsg.push_back('\'');
    }

    Napi::Error err = Napi::Error::New(env, fullMsg);
    Napi::Object obj = err.Value();
    obj.Set("errno", Napi::Number::New(env, uv_err));
    obj.Set("code", Napi::String::New(env, code));
    obj.Set("syscall", Napi::String::New(env, syscall));
    if (!path.empty()) {
        obj.Set("path", Napi::String::New(env, path.data(), path.size()));
    }
    if (!dest_path.empty()) {
        obj.Set("dest", Napi::String::New(env, dest_path.data(), dest_path.size()));
    }
    return obj;
}

inline bool CheckAccessPermissions(const struct statx& stx, int mode, uid_t ring_euid, gid_t ring_egid) {
    int req_bits = mode & (R_OK | W_OK | X_OK);
    if (req_bits == 0) {
        return true;
    }
    if (ring_euid == 0) {
        if ((req_bits & X_OK) && !S_ISDIR(stx.stx_mode)) {
            return (stx.stx_mode & 0111) != 0;
        }
        return true;
    }

    int granted = 0;
    if (stx.stx_uid == ring_euid) {
        granted = (stx.stx_mode >> 6) & 7;
    } else if (stx.stx_gid == ring_egid) {
        granted = (stx.stx_mode >> 3) & 7;
    } else {
        bool in_group = false;
        int ngroups = getgroups(0, nullptr);
        if (ngroups > 0) {
            std::vector<gid_t> groups(static_cast<size_t>(ngroups));
            int actual = getgroups(ngroups, groups.data());
            for (int i = 0; i < actual; ++i) {
                if (groups[static_cast<size_t>(i)] == stx.stx_gid) {
                    in_group = true;
                    break;
                }
            }
        }
        if (in_group) {
            granted = (stx.stx_mode >> 3) & 7;
        } else {
            granted = stx.stx_mode & 7;
        }
    }

    int needed = 0;
    if (req_bits & R_OK) needed |= 4;
    if (req_bits & W_OK) needed |= 2;
    if (req_bits & X_OK) needed |= 1;

    return (granted & needed) == needed;
}

[[nodiscard]] static inline double TimespecToMs(int64_t sec, int64_t nsec) noexcept {
    return static_cast<double>(sec) * 1000.0 + static_cast<double>(nsec) / 1e6;
}

inline Napi::Object BuildStatObject(Napi::Env env, const struct statx& stx) {
    Napi::Object obj = Napi::Object::New(env);
    obj.Set("dev", Napi::Number::New(env, static_cast<double>(makedev(stx.stx_dev_major, stx.stx_dev_minor))));
    obj.Set("rdev", Napi::Number::New(env, static_cast<double>(makedev(stx.stx_rdev_major, stx.stx_rdev_minor))));
    obj.Set("size", Napi::Number::New(env, static_cast<double>(stx.stx_size)));
    obj.Set("mode", Napi::Number::New(env, stx.stx_mode));
    obj.Set("uid", Napi::Number::New(env, stx.stx_uid));
    obj.Set("gid", Napi::Number::New(env, stx.stx_gid));
    obj.Set("ino", Napi::Number::New(env, static_cast<double>(stx.stx_ino)));
    obj.Set("nlink", Napi::Number::New(env, stx.stx_nlink));
    obj.Set("blksize", Napi::Number::New(env, stx.stx_blksize));
    obj.Set("blocks", Napi::Number::New(env, static_cast<double>(stx.stx_blocks)));

    double atimeMs = TimespecToMs(stx.stx_atime.tv_sec, stx.stx_atime.tv_nsec);
    double mtimeMs = TimespecToMs(stx.stx_mtime.tv_sec, stx.stx_mtime.tv_nsec);
    double ctimeMs = TimespecToMs(stx.stx_ctime.tv_sec, stx.stx_ctime.tv_nsec);
    double btimeMs = (stx.stx_mask & STATX_BTIME)
        ? TimespecToMs(stx.stx_btime.tv_sec, stx.stx_btime.tv_nsec)
        : ctimeMs;

    obj.Set("atimeMs", Napi::Number::New(env, atimeMs));
    obj.Set("mtimeMs", Napi::Number::New(env, mtimeMs));
    obj.Set("ctimeMs", Napi::Number::New(env, ctimeMs));
    obj.Set("birthtimeMs", Napi::Number::New(env, btimeMs));

    obj.Set("isFile", Napi::Boolean::New(env, S_ISREG(stx.stx_mode)));
    obj.Set("isDirectory", Napi::Boolean::New(env, S_ISDIR(stx.stx_mode)));
    obj.Set("isSymbolicLink", Napi::Boolean::New(env, S_ISLNK(stx.stx_mode)));
    return obj;
}

enum class BatchSyscallId : int32_t {
    Open = 0,
    Read = 1,
    Fstat = 2,
    Write = 3,
    Fsync = 4,
    Close = 5,
    Stat = 6,
    Lstat = 7,
    Openat2 = 8,
    Scandir = 9,
};

static constexpr size_t STAT_PACKED_STRIDE = 16;

static inline void PackStatxToDoubles(const struct statx& stx, double* dst) {
    dst[0] = 0.0;
    dst[1] = static_cast<double>(makedev(stx.stx_dev_major, stx.stx_dev_minor));
    dst[2] = static_cast<double>(makedev(stx.stx_rdev_major, stx.stx_rdev_minor));
    dst[3] = static_cast<double>(stx.stx_size);
    dst[4] = static_cast<double>(stx.stx_mode);
    dst[5] = static_cast<double>(stx.stx_uid);
    dst[6] = static_cast<double>(stx.stx_gid);
    dst[7] = static_cast<double>(stx.stx_ino);
    dst[8] = static_cast<double>(stx.stx_nlink);
    dst[9] = static_cast<double>(stx.stx_blksize);
    dst[10] = static_cast<double>(stx.stx_blocks);
    dst[11] = TimespecToMs(stx.stx_atime.tv_sec, stx.stx_atime.tv_nsec);
    dst[12] = TimespecToMs(stx.stx_mtime.tv_sec, stx.stx_mtime.tv_nsec);
    dst[13] = TimespecToMs(stx.stx_ctime.tv_sec, stx.stx_ctime.tv_nsec);
    dst[14] = (stx.stx_mask & STATX_BTIME)
        ? TimespecToMs(stx.stx_btime.tv_sec, stx.stx_btime.tv_nsec)
        : dst[13];
    dst[15] = 0.0;
}

static inline void PackPosixStatToDoubles(const struct stat& st, double* dst) {
    dst[0] = 0.0;
    dst[1] = static_cast<double>(st.st_dev);
    dst[2] = static_cast<double>(st.st_rdev);
    dst[3] = static_cast<double>(st.st_size);
    dst[4] = static_cast<double>(st.st_mode);
    dst[5] = static_cast<double>(st.st_uid);
    dst[6] = static_cast<double>(st.st_gid);
    dst[7] = static_cast<double>(st.st_ino);
    dst[8] = static_cast<double>(st.st_nlink);
    dst[9] = static_cast<double>(st.st_blksize);
    dst[10] = static_cast<double>(st.st_blocks);
    dst[11] = TimespecToMs(st.st_atim.tv_sec, st.st_atim.tv_nsec);
    dst[12] = TimespecToMs(st.st_mtim.tv_sec, st.st_mtim.tv_nsec);
    dst[13] = TimespecToMs(st.st_ctim.tv_sec, st.st_ctim.tv_nsec);
    dst[14] = dst[13];
    dst[15] = 0.0;
}

static inline void PackStatErrorToDoubles(int pos_errno, BatchSyscallId sys_id, double* dst) {
    dst[0] = -static_cast<double>(pos_errno > 0 ? pos_errno : EIO);
    dst[1] = static_cast<double>(ToUnderlying(sys_id));
    for (size_t i = 2; i < STAT_PACKED_STRIDE; ++i) {
        dst[i] = 0.0;
    }
}

#endif // URING_FS_INTERNAL_NAPI_ERROR_STAT_HPP

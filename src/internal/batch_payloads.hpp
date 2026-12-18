#ifndef URING_FS_INTERNAL_BATCH_PAYLOADS_HPP
#define URING_FS_INTERNAL_BATCH_PAYLOADS_HPP

#include <cstdint>
#include <fcntl.h>
#include <string>
#include <sys/types.h>
#include <variant>
#include <vector>

struct BatchReadPayload {
    int open_flags = O_RDONLY;
    size_t optimistic_read_size = 65536;
};

struct BatchWritePayload {
    int open_flags = O_WRONLY | O_CREAT | O_TRUNC;
    mode_t mode = 0666;
    bool flush_after_write = false;
    bool atomic_write = false;
    ShardSlab write_staging;
};

struct BatchStatxPayload {
    bool is_lstat = false;
    std::vector<double> stat_packed;
};

struct BatchReaddirPayload {
    std::string dir_path;
    bool with_types = false;
    bool with_stat = false;
    bool recursive = false;
    bool buffer_names = false;
    std::vector<ReaddirRawEntry> entries;
    std::vector<double> stat_packed;
};

struct BatchPosixPayload {
    PosixOffloadOp op = PosixOffloadOp::Truncate;
    const char* syscall_name = "posix";
    std::string path;
    std::string result_str;
    int fd = -1;
    int64_t len = 0;
    mode_t mode = 0666;
    uid_t uid = 0;
    gid_t gid = 0;
    double atime_sec = 0.0;
    double mtime_sec = 0.0;
    bool recursive = false;
    bool force = false;
    bool return_buffer = false;
    bool has_result = false;
};

using BatchJobPayload = std::variant<
    BatchReadPayload,
    BatchWritePayload,
    BatchStatxPayload,
    BatchReaddirPayload,
    BatchPosixPayload
>;

#endif // URING_FS_INTERNAL_BATCH_PAYLOADS_HPP

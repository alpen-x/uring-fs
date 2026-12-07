#ifndef URING_FS_INTERNAL_RING_TABLES_HPP
#define URING_FS_INTERNAL_RING_TABLES_HPP

#include "ring_types.hpp"

struct DirectSlotTable {
    bool supported = false;
    std::vector<int> free_list;
    bool allocated[DIRECT_FD_TABLE_SIZE] = { false };
    bool is_handle[DIRECT_FD_TABLE_SIZE] = { false };

    DirectSlotTable() = default;
    ~DirectSlotTable() = default;
    DirectSlotTable(const DirectSlotTable&) = delete;
    DirectSlotTable& operator=(const DirectSlotTable&) = delete;
    DirectSlotTable(DirectSlotTable&&) = delete;
    DirectSlotTable& operator=(DirectSlotTable&&) = delete;

    inline void Reset() {
        supported = false;
        free_list.clear();
        for (int i = 0; i < DIRECT_FD_TABLE_SIZE; ++i) {
            allocated[i] = false;
            is_handle[i] = false;
        }
    }

    inline void Init(struct io_uring* r) {
        Reset();
        if (r == nullptr) {
            return;
        }
        int ret = io_uring_register_files_sparse(r, DIRECT_FD_TABLE_SIZE);
        if (ret == 0) {
            supported = true;
            free_list.reserve(DIRECT_FD_TABLE_SIZE);
            for (int i = DIRECT_FD_TABLE_SIZE - 1; i >= 0; --i) {
                free_list.push_back(i);
            }
        }
    }

    inline int Allocate(bool for_handle = false) {
        if (!supported || free_list.empty()) {
            return -1;
        }
        int slot = free_list.back();
        free_list.pop_back();
        allocated[slot] = true;
        is_handle[slot] = for_handle;
        return slot;
    }

    inline void Free(int slot) {
        if (slot >= 0 && slot < DIRECT_FD_TABLE_SIZE && allocated[slot]) {
            allocated[slot] = false;
            is_handle[slot] = false;
            free_list.push_back(slot);
        }
    }

    inline bool IsValidHandleSlot(int slot) const {
        return supported && slot >= 0 && slot < DIRECT_FD_TABLE_SIZE && allocated[slot] && is_handle[slot];
    }

    inline size_t InUse() const {
        return supported ? (static_cast<size_t>(DIRECT_FD_TABLE_SIZE) - free_list.size()) : 0;
    }

    inline size_t FreeCount() const {
        return supported ? free_list.size() : 0;
    }

    inline bool AnyInUse() const {
        return supported && free_list.size() < static_cast<size_t>(DIRECT_FD_TABLE_SIZE);
    }
};

static_assert(
    !std::is_copy_constructible<DirectSlotTable>::value &&
    !std::is_copy_assignable<DirectSlotTable>::value &&
    !std::is_move_constructible<DirectSlotTable>::value &&
    !std::is_move_assignable<DirectSlotTable>::value,
    "DirectSlotTable must be non-copyable and non-movable"
);

struct OptimisticBufferPool {
    std::vector<char*> buffers;
    size_t pooled_size = 0;

    OptimisticBufferPool() = default;
    ~OptimisticBufferPool() {
        Clear();
    }
    OptimisticBufferPool(const OptimisticBufferPool&) = delete;
    OptimisticBufferPool& operator=(const OptimisticBufferPool&) = delete;
    OptimisticBufferPool(OptimisticBufferPool&&) = delete;
    OptimisticBufferPool& operator=(OptimisticBufferPool&&) = delete;

    inline void Clear() {
        for (char* buf : buffers) {
            std::free(buf);
        }
        buffers.clear();
    }

    inline char* Acquire(size_t size, size_t default_size) {
        if (size > 0 && size == default_size) {
            if (pooled_size != default_size) {
                Clear();
                pooled_size = default_size;
            }
            if (!buffers.empty()) {
                char* buf = buffers.back();
                buffers.pop_back();
                return buf;
            }
        }
        return static_cast<char*>(std::malloc(size));
    }

    inline void Release(char* buf, size_t capacity, size_t default_size) {
        if (!buf) return;
        if (capacity > 0 &&
            capacity == default_size &&
            pooled_size == default_size &&
            buffers.size() < MAX_POOLED_BUFFERS &&
            (buffers.size() + 1) * capacity <= MAX_POOLED_BYTES) {
            buffers.push_back(buf);
        } else {
            std::free(buf);
        }
    }
};

static_assert(
    !std::is_copy_constructible<OptimisticBufferPool>::value &&
    !std::is_copy_assignable<OptimisticBufferPool>::value &&
    !std::is_move_constructible<OptimisticBufferPool>::value &&
    !std::is_move_assignable<OptimisticBufferPool>::value,
    "OptimisticBufferPool must be non-copyable and non-movable"
);

#ifdef URING_FS_ENABLE_FAULT_INJECTION
struct FaultInjectionConfig {
    bool active = false;
    int next_cqe1_errno = 0;
    int next_write_short_bytes = 0;
    bool next_write_zero = false;
    int next_pair2_short_bytes = 0;
    int next_read_at_short_bytes = 0;

    inline void UpdateActive() {
        active = (next_cqe1_errno != 0) ||
                 (next_write_short_bytes > 0) ||
                 next_write_zero ||
                 (next_pair2_short_bytes > 0) ||
                 (next_read_at_short_bytes > 0);
    }
};
#endif

#endif // URING_FS_INTERNAL_RING_TABLES_HPP

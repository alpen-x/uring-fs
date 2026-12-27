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

    inline void UnregisterAndFree(struct io_uring* r, int slot) noexcept {
        if (slot < 0 || slot >= DIRECT_FD_TABLE_SIZE || !allocated[slot]) return;
        if (r != nullptr && supported) {
            int empty_fd = -1;
            io_uring_register_files_update(r, static_cast<unsigned>(slot), &empty_fd, 1);
        }
        Free(slot);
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

static inline char* AllocStagingBuffer(size_t size, bool force_aligned = false) noexcept {
    if (size == 0) return nullptr;
    if (force_aligned || (size >= 512 && (size & 511U) == 0)) {
        void* ptr = nullptr;
        if (posix_memalign(&ptr, 4096, size) == 0 && ptr != nullptr) {
            return static_cast<char*>(ptr);
        }
    }
    return static_cast<char*>(std::malloc(size));
}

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

struct FlatCancelMap {
    struct Entry {
        uint64_t key = 0;
        IORequest* val = nullptr;
    };

    static constexpr size_t INITIAL_CAPACITY = 256;

    std::vector<Entry> entries_;
    size_t size_ = 0;

    FlatCancelMap() : entries_(INITIAL_CAPACITY) {}
    ~FlatCancelMap() = default;
    FlatCancelMap(const FlatCancelMap&) = delete;
    FlatCancelMap& operator=(const FlatCancelMap&) = delete;
    FlatCancelMap(FlatCancelMap&&) = delete;
    FlatCancelMap& operator=(FlatCancelMap&&) = delete;

    [[nodiscard]] static constexpr size_t HashIndex(uint64_t key, size_t mask) noexcept {
        return static_cast<size_t>((key * 11400714819323198485ULL) >> 32) & mask;
    }

    inline void Rehash(size_t new_cap) {
        std::vector<Entry> next(new_cap);
        size_t mask = new_cap - 1U;
        for (const Entry& e : entries_) {
            if (e.key == 0) continue;
            size_t idx = HashIndex(e.key, mask);
            while (next[idx].key != 0) {
                idx = (idx + 1U) & mask;
            }
            next[idx] = e;
        }
        entries_.swap(next);
    }

    inline void emplace(uint64_t key, IORequest* val) {
        insert_or_assign(key, val);
    }

    inline void insert_or_assign(uint64_t key, IORequest* val) {
        if (key == 0) return;
        if (entries_.empty()) {
            entries_.assign(INITIAL_CAPACITY, Entry{});
        } else if ((size_ + 1U) * 10U > entries_.size() * 7U) {
            Rehash(entries_.size() * 2U);
        }
        size_t mask = entries_.size() - 1U;
        size_t idx = HashIndex(key, mask);
        while (entries_[idx].key != 0) {
            if (entries_[idx].key == key) {
                entries_[idx].val = val;
                return;
            }
            idx = (idx + 1U) & mask;
        }
        entries_[idx] = Entry{key, val};
        ++size_;
    }

    [[nodiscard]] inline IORequest* find_ptr(uint64_t key) const noexcept {
        if (key == 0 || entries_.empty()) return nullptr;
        size_t mask = entries_.size() - 1U;
        size_t idx = HashIndex(key, mask);
        while (entries_[idx].key != 0) {
            if (entries_[idx].key == key) {
                return entries_[idx].val;
            }
            idx = (idx + 1U) & mask;
        }
        return nullptr;
    }

    inline bool erase(uint64_t key) noexcept {
        if (key == 0 || entries_.empty()) return false;
        size_t mask = entries_.size() - 1U;
        size_t idx = HashIndex(key, mask);
        while (entries_[idx].key != 0) {
            if (entries_[idx].key == key) {
                size_t hole = idx;
                size_t cur = (hole + 1U) & mask;
                while (entries_[cur].key != 0) {
                    size_t natural = HashIndex(entries_[cur].key, mask);
                    if (((hole - natural) & mask) < ((cur - natural) & mask)) {
                        entries_[hole] = entries_[cur];
                        hole = cur;
                    }
                    cur = (cur + 1U) & mask;
                }
                entries_[hole] = Entry{};
                --size_;
                return true;
            }
            idx = (idx + 1U) & mask;
        }
        return false;
    }

    inline void clear() noexcept {
        for (Entry& e : entries_) {
            e = Entry{};
        }
        size_ = 0;
    }

    [[nodiscard]] inline size_t size() const noexcept {
        return size_;
    }
};

#ifdef URING_FS_ENABLE_FAULT_INJECTION
struct FaultInjectionConfig {
    bool active = false;
    int next_cqe1_errno = 0;
    int next_write_short_bytes = 0;
    bool next_write_zero = false;
    int next_pair2_short_bytes = 0;
    int next_read_at_short_bytes = 0;
    bool force_ftruncate_opcode = false;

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

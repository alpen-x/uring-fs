#ifndef URING_FS_INTERNAL_FIXED_BUFFERS_HPP
#define URING_FS_INTERNAL_FIXED_BUFFERS_HPP

#include "uring_compat.hpp"

static constexpr size_t FIXED_BUFFER_SLOT_SIZE = 65536ULL;
static constexpr size_t MAX_FIXED_BUFFER_SLOTS = 64ULL;
static constexpr size_t DEFAULT_FIXED_READ_MAX_BYTES = 4096ULL;
static constexpr size_t DEFAULT_FIXED_WRITE_MAX_BYTES = 4096ULL;

enum class FixedBuffersMode : uint8_t {
    Disabled = 0,
    Lazy = 1,
    Eager = 2,
};

struct FixedBufferArena {
    FixedBuffersMode mode = FixedBuffersMode::Lazy;
    size_t requested_slots = MAX_FIXED_BUFFER_SLOTS;
    size_t fixed_read_max_bytes = DEFAULT_FIXED_READ_MAX_BYTES;
    size_t fixed_write_max_bytes = DEFAULT_FIXED_WRITE_MAX_BYTES;
    bool registered = false;
    bool pending_unregister = false;
    int last_register_errno = 0;

    size_t slot_count = 0;
    size_t in_use = 0;
    char* base_ptr = nullptr;
    Napi::ObjectReference ab_ref;

    FixedBufferArena() = default;
    FixedBufferArena(const FixedBufferArena&) = delete;
    FixedBufferArena& operator=(const FixedBufferArena&) = delete;
    FixedBufferArena(FixedBufferArena&&) = delete;
    FixedBufferArena& operator=(FixedBufferArena&&) = delete;

    int free_stack[MAX_FIXED_BUFFER_SLOTS] = {};
    size_t free_top = 0;
    bool slot_allocated[MAX_FIXED_BUFFER_SLOTS] = {};
    uint32_t slot_generation[MAX_FIXED_BUFFER_SLOTS] = {};

    [[nodiscard]] inline bool AnyInUse() const noexcept {
        return in_use > 0;
    }

    [[nodiscard]] inline bool ValidateLease(int slot, uint32_t lease_id) const noexcept {
        return registered && slot >= 0 && static_cast<size_t>(slot) < slot_count &&
            slot_allocated[slot] &&
            (((slot_generation[slot] << 8) | static_cast<uint32_t>(slot)) == lease_id);
    }

    [[nodiscard]] inline char* SlotPtr(int slot) const noexcept {
        if (slot < 0 || static_cast<size_t>(slot) >= slot_count || base_ptr == nullptr) {
            return nullptr;
        }
        return base_ptr + static_cast<size_t>(slot) * FIXED_BUFFER_SLOT_SIZE;
    }

    [[nodiscard]] inline const char* ModeString() const noexcept {
        switch (mode) {
            case FixedBuffersMode::Disabled: return "disabled";
            case FixedBuffersMode::Eager: return "eager";
            case FixedBuffersMode::Lazy:
            default: return "lazy";
        }
    }

    inline bool EnsureRegistered(struct io_uring* ring, napi_env env) {
        if (registered) return true;
        if (mode == FixedBuffersMode::Disabled || pending_unregister || !ring || !env) {
            return false;
        }
        if (in_use > 0) {
            return false;
        }

        size_t req_slots = requested_slots;
        if (req_slots < 4) req_slots = 4;
        if (req_slots > MAX_FIXED_BUFFER_SLOTS) req_slots = MAX_FIXED_BUFFER_SLOTS;

        const size_t step_down_candidates[] = { req_slots, 16, 8, 4 };
        size_t prev_tried = 0;

        for (size_t count : step_down_candidates) {
            if (count > req_slots || count == prev_tried) continue;
            prev_tried = count;

            Napi::Env napi_env_obj(env);
            Napi::HandleScope scope(napi_env_obj);
            Napi::Value sab_ctor_val = napi_env_obj.Global().Get("SharedArrayBuffer");
            if (napi_env_obj.IsExceptionPending() || !sab_ctor_val.IsFunction()) {
                if (napi_env_obj.IsExceptionPending()) (void)napi_env_obj.GetAndClearPendingException();
                last_register_errno = -ENOMEM;
                break;
            }
            Napi::Value sab_val = sab_ctor_val.As<Napi::Function>().New({
                Napi::Number::New(napi_env_obj, static_cast<double>(count * FIXED_BUFFER_SLOT_SIZE))
            });
            if (napi_env_obj.IsExceptionPending() || !sab_val.IsObject()) {
                if (napi_env_obj.IsExceptionPending()) (void)napi_env_obj.GetAndClearPendingException();
                last_register_errno = -ENOMEM;
                continue;
            }
            Napi::Value u8_ctor_val = napi_env_obj.Global().Get("Uint8Array");
            if (napi_env_obj.IsExceptionPending() || !u8_ctor_val.IsFunction()) {
                if (napi_env_obj.IsExceptionPending()) (void)napi_env_obj.GetAndClearPendingException();
                last_register_errno = -ENOMEM;
                break;
            }
            Napi::Value u8_val = u8_ctor_val.As<Napi::Function>().New({ sab_val });
            if (napi_env_obj.IsExceptionPending() || !u8_val.IsTypedArray()) {
                if (napi_env_obj.IsExceptionPending()) (void)napi_env_obj.GetAndClearPendingException();
                last_register_errno = -ENOMEM;
                continue;
            }
            napi_typedarray_type ta_type = napi_uint8_array;
            size_t ta_len = 0;
            void* raw_data = nullptr;
            napi_value raw_ab = nullptr;
            size_t byte_off = 0;
            napi_status ta_st = napi_get_typedarray_info(
                env, u8_val, &ta_type, &ta_len, &raw_data, &raw_ab, &byte_off
            );
            char* ptr = (ta_st == napi_ok && ta_len == count * FIXED_BUFFER_SLOT_SIZE)
                ? static_cast<char*>(raw_data)
                : nullptr;
            if (!ptr) {
                last_register_errno = -ENOMEM;
                continue;
            }

            struct iovec iovs[MAX_FIXED_BUFFER_SLOTS];
            for (size_t i = 0; i < count; ++i) {
                iovs[i].iov_base = ptr + i * FIXED_BUFFER_SLOT_SIZE;
                iovs[i].iov_len = FIXED_BUFFER_SLOT_SIZE;
            }

            int ret = io_uring_register_buffers(ring, iovs, static_cast<unsigned>(count));
            if (ret == 0) {
                ab_ref = Napi::Persistent(sab_val.As<Napi::Object>());
                base_ptr = ptr;
                slot_count = count;
                registered = true;
                last_register_errno = 0;
                in_use = 0;
                free_top = count;
                for (size_t i = 0; i < count; ++i) {
                    free_stack[i] = static_cast<int>(count - 1 - i);
                    slot_allocated[i] = false;
                }
                return true;
            }
            last_register_errno = ret;
            if (ret != -ENOMEM && ret != -EPERM) {
                break;
            }
        }
        return false;
    }

    inline bool Acquire(int* out_slot, uint32_t* out_lease_id) noexcept {
        if (!registered || pending_unregister || free_top == 0) {
            return false;
        }
        int slot = free_stack[--free_top];
        slot_allocated[slot] = true;
        slot_generation[slot]++;
        if ((slot_generation[slot] & 0x00FFFFFFU) == 0U) {
            slot_generation[slot] = 1U;
        }
        in_use++;
        *out_slot = slot;
        *out_lease_id = (slot_generation[slot] << 8) | static_cast<uint32_t>(slot);
        return true;
    }

    inline bool Release(uint32_t lease_id) noexcept {
        uint32_t slot = lease_id & 0xFFU;
        if (slot >= slot_count || !slot_allocated[slot]) {
            return false;
        }
        uint32_t expected_id = (slot_generation[slot] << 8) | slot;
        if (expected_id != lease_id) {
            return false;
        }
        slot_allocated[slot] = false;
        free_stack[free_top++] = static_cast<int>(slot);
        if (in_use > 0) {
            in_use--;
        }
        return true;
    }

    inline bool ReleaseAndDrainIdle(
        uint32_t lease_id,
        struct io_uring* ring,
        bool ring_supported,
        napi_env env
    ) noexcept {
        bool released = Release(lease_id);
        if (released && pending_unregister && in_use == 0) {
            UnregisterIdle(ring_supported ? ring : nullptr, env);
        }
        return released;
    }

    inline bool UnregisterIdle(struct io_uring* ring, napi_env env) noexcept {
        if (in_use > 0) {
            pending_unregister = true;
            return false;
        }
        if (registered && ring != nullptr) {
            (void)io_uring_unregister_buffers(ring);
        }
        registered = false;
        pending_unregister = false;
        base_ptr = nullptr;
        slot_count = 0;
        free_top = 0;
        in_use = 0;
        for (size_t i = 0; i < MAX_FIXED_BUFFER_SLOTS; ++i) {
            slot_allocated[i] = false;
        }
        if (!ab_ref.IsEmpty()) {
            if (env != nullptr) {
                ab_ref.Reset();
            } else {
                ab_ref.SuppressDestruct();
            }
        }
        return true;
    }

    inline void Shutdown(struct io_uring* ring, napi_env env, bool ring_quiescent) noexcept {
        if (ring_quiescent) {
            if (registered && ring != nullptr) {
                (void)io_uring_unregister_buffers(ring);
                registered = false;
            }
            if (!ab_ref.IsEmpty()) {
                if (env != nullptr) {
                    ab_ref.Reset();
                } else {
                    ab_ref.SuppressDestruct();
                }
            }
        } else {
            if (!ab_ref.IsEmpty()) {
                ab_ref.SuppressDestruct();
            }
        }
        registered = false;
        pending_unregister = false;
        base_ptr = nullptr;
        slot_count = 0;
        free_top = 0;
        in_use = 0;
    }
};

#endif // URING_FS_INTERNAL_FIXED_BUFFERS_HPP

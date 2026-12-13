#ifndef URING_FS_INTERNAL_COMPAT_STD_HPP
#define URING_FS_INTERNAL_COMPAT_STD_HPP

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <type_traits>
#include <utility>

#if defined(__GNUC__) || defined(__clang__)
#define URING_LIKELY(x) __builtin_expect(!!(x), 1)
#define URING_UNLIKELY(x) __builtin_expect(!!(x), 0)
#define URING_UNREACHABLE() __builtin_unreachable()
#else
#define URING_LIKELY(x) (x)
#define URING_UNLIKELY(x) (x)
#define URING_UNREACHABLE() ((void)0)
#endif

#ifdef URING_FS_ENABLE_FAULT_INJECTION
#define URING_ASSERT(cond) assert(cond)
#else
#define URING_ASSERT(cond) ((void)0)
#endif

template <typename E>
[[nodiscard]] constexpr std::underlying_type_t<E> ToUnderlying(E e) noexcept {
    return static_cast<std::underlying_type_t<E>>(e);
}

// Stack-backed fixed-capacity vector (C++17 backport of C++26 std::inplace_vector for trivial types).
template <typename T, size_t N>
class InplaceVector {
    static_assert(std::is_trivially_copyable<T>::value, "InplaceVector requires trivially copyable T");
    static_assert(std::is_trivially_destructible<T>::value, "InplaceVector requires trivially destructible T");

public:
    constexpr InplaceVector() noexcept = default;

    [[nodiscard]] constexpr size_t size() const noexcept { return size_; }
    [[nodiscard]] constexpr size_t capacity() const noexcept { return N; }
    [[nodiscard]] constexpr bool empty() const noexcept { return size_ == 0; }
    [[nodiscard]] constexpr bool full() const noexcept { return size_ >= N; }

    constexpr void clear() noexcept { size_ = 0; }

    constexpr void resize(size_t new_size) noexcept {
        URING_ASSERT(new_size <= N);
        size_ = (new_size <= N) ? new_size : N;
    }

    constexpr bool push_back(const T& val) noexcept {
        if (URING_UNLIKELY(size_ >= N)) {
            URING_ASSERT(size_ < N);
            return false;
        }
        data_[size_++] = val;
        return true;
    }

    constexpr void pop_back() noexcept {
        URING_ASSERT(size_ > 0);
        if (size_ > 0) --size_;
    }

    [[nodiscard]] constexpr T& back() noexcept {
        URING_ASSERT(size_ > 0);
        return data_[size_ - 1];
    }

    [[nodiscard]] constexpr const T& back() const noexcept {
        URING_ASSERT(size_ > 0);
        return data_[size_ - 1];
    }

    [[nodiscard]] constexpr T& operator[](size_t idx) noexcept {
        URING_ASSERT(idx < size_);
        return data_[idx];
    }

    [[nodiscard]] constexpr const T& operator[](size_t idx) const noexcept {
        URING_ASSERT(idx < size_);
        return data_[idx];
    }

    [[nodiscard]] constexpr T* data() noexcept { return data_; }
    [[nodiscard]] constexpr const T* data() const noexcept { return data_; }
    [[nodiscard]] constexpr T* begin() noexcept { return data_; }
    [[nodiscard]] constexpr T* end() noexcept { return data_ + size_; }
    [[nodiscard]] constexpr const T* begin() const noexcept { return data_; }
    [[nodiscard]] constexpr const T* end() const noexcept { return data_ + size_; }

private:
    T data_[N]{};
    size_t size_ = 0;
};

// Non-owning contiguous view (C++17 backport of C++20 std::span).
template <typename T>
class Span {
public:
    constexpr Span() noexcept = default;
    constexpr Span(T* ptr, size_t len) noexcept : ptr_(ptr), len_(len) {}

    template <size_t M>
    constexpr Span(T (&arr)[M]) noexcept : ptr_(arr), len_(M) {}

    [[nodiscard]] constexpr T* data() const noexcept { return ptr_; }
    [[nodiscard]] constexpr size_t size() const noexcept { return len_; }
    [[nodiscard]] constexpr bool empty() const noexcept { return len_ == 0; }

    [[nodiscard]] constexpr T& operator[](size_t idx) const noexcept {
        URING_ASSERT(idx < len_);
        return ptr_[idx];
    }

    [[nodiscard]] constexpr T* begin() const noexcept { return ptr_; }
    [[nodiscard]] constexpr T* end() const noexcept { return ptr_ + len_; }

private:
    T* ptr_ = nullptr;
    size_t len_ = 0;
};

#endif // URING_FS_INTERNAL_COMPAT_STD_HPP

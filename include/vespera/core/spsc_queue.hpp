#pragma once
// Vespera - lock-free single-producer / single-consumer ring buffer.
//
// * Exactly one producer thread may call try_push/try_emplace and exactly one
//   consumer thread may call try_pop/front/pop; any other usage is a data race.
// * Head and tail indices live on separate cache lines (plus padding around
//   the shared storage pointer) to avoid false sharing; each side keeps a cached
//   copy of the opposite index so the common case touches only its own line.
// * Capacity is rounded up to a power of two. Indices are free-running 64-bit
//   counters, so the full capacity is usable (no "one empty slot" sacrifice).
// * Construction allocates once; push/pop never allocate. Requested capacities
//   above kMaxCapacity are clamped (an absurd request then fails like any
//   other oversized allocation with std::bad_alloc, never with overflow UB).

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <type_traits>
#include <utility>

namespace vespera {

inline constexpr std::size_t kCacheLineSize = 64;

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4324) // structure was padded due to alignment specifier (intentional)
#endif

template <typename T>
class SpscQueue {
    static_assert(std::is_nothrow_destructible_v<T>, "SpscQueue<T> requires a nothrow-destructible T");

public:
    // Largest power of two whose slot array size cannot overflow size_t.
    static constexpr std::size_t kMaxCapacity = std::bit_floor(
        std::min<std::size_t>(std::numeric_limits<std::size_t>::max() / sizeof(T),
                              std::size_t{1} << 62));

    explicit SpscQueue(std::size_t min_capacity)
        : capacity_(std::bit_ceil(std::clamp<std::size_t>(min_capacity, 2, kMaxCapacity))),
          mask_(capacity_ - 1),
          slots_(static_cast<Slot*>(::operator new(sizeof(Slot) * capacity_, std::align_val_t{alignof(Slot)}))) {}

    ~SpscQueue() {
        // Destroy elements that were pushed but never popped.
        std::uint64_t head = head_.load(std::memory_order_relaxed);
        const std::uint64_t tail = tail_.load(std::memory_order_relaxed);
        for (; head != tail; ++head) {
            slot_ptr(head)->~T();
        }
        ::operator delete(slots_, sizeof(Slot) * capacity_, std::align_val_t{alignof(Slot)});
    }

    SpscQueue(const SpscQueue&) = delete;
    SpscQueue& operator=(const SpscQueue&) = delete;
    SpscQueue(SpscQueue&&) = delete;
    SpscQueue& operator=(SpscQueue&&) = delete;

    // ---- producer side ----------------------------------------------------
    template <typename... Args>
    [[nodiscard]] bool try_emplace(Args&&... args) noexcept(std::is_nothrow_constructible_v<T, Args&&...>) {
        const std::uint64_t tail = tail_.load(std::memory_order_relaxed);
        if (tail - head_cache_ >= capacity_) {
            head_cache_ = head_.load(std::memory_order_acquire);
            if (tail - head_cache_ >= capacity_) {
                return false; // full
            }
        }
        ::new (static_cast<void*>(slot_ptr(tail))) T(std::forward<Args>(args)...);
        tail_.store(tail + 1, std::memory_order_release);
        return true;
    }

    [[nodiscard]] bool try_push(const T& value) noexcept(std::is_nothrow_copy_constructible_v<T>) {
        return try_emplace(value);
    }
    [[nodiscard]] bool try_push(T&& value) noexcept(std::is_nothrow_move_constructible_v<T>) {
        return try_emplace(std::move(value));
    }

    // ---- consumer side ----------------------------------------------------
    // Returns a pointer to the oldest element, or nullptr when empty.
    [[nodiscard]] T* front() noexcept {
        const std::uint64_t head = head_.load(std::memory_order_relaxed);
        if (head == tail_cache_) {
            tail_cache_ = tail_.load(std::memory_order_acquire);
            if (head == tail_cache_) {
                return nullptr; // empty
            }
        }
        return slot_ptr(head);
    }

    // Precondition: front() != nullptr.
    void pop() noexcept {
        const std::uint64_t head = head_.load(std::memory_order_relaxed);
        slot_ptr(head)->~T();
        head_.store(head + 1, std::memory_order_release);
    }

    [[nodiscard]] bool try_pop(T& out) noexcept(std::is_nothrow_move_assignable_v<T>) {
        T* item = front();
        if (item == nullptr) {
            return false;
        }
        out = std::move(*item);
        pop();
        return true;
    }

    [[nodiscard]] std::optional<T> try_pop() noexcept(std::is_nothrow_move_constructible_v<T>) {
        T* item = front();
        if (item == nullptr) {
            return std::nullopt;
        }
        std::optional<T> result{std::move(*item)};
        pop();
        return result;
    }

    // ---- observers (approximate when called concurrently) -----------------
    [[nodiscard]] std::size_t size_approx() const noexcept {
        const std::uint64_t tail = tail_.load(std::memory_order_acquire);
        const std::uint64_t head = head_.load(std::memory_order_acquire);
        return tail >= head ? static_cast<std::size_t>(tail - head) : 0;
    }
    [[nodiscard]] bool empty_approx() const noexcept { return size_approx() == 0; }
    [[nodiscard]] std::size_t capacity() const noexcept { return capacity_; }

private:
    struct Slot {
        alignas(T) std::byte storage[sizeof(T)];
    };

    [[nodiscard]] T* slot_ptr(std::uint64_t index) const noexcept {
        return std::launder(reinterpret_cast<T*>(slots_[static_cast<std::size_t>(index) & mask_].storage));
    }

    // Read-only after construction (shared by both sides).
    alignas(kCacheLineSize) const std::size_t capacity_;
    const std::size_t mask_;
    Slot* const slots_;

    // Consumer-owned line: head index + consumer's cached view of tail.
    alignas(kCacheLineSize) std::atomic<std::uint64_t> head_{0};
    std::uint64_t tail_cache_{0};

    // Producer-owned line: tail index + producer's cached view of head.
    alignas(kCacheLineSize) std::atomic<std::uint64_t> tail_{0};
    std::uint64_t head_cache_{0};

    // Trailing pad so adjacent objects never share the producer line.
    alignas(kCacheLineSize) std::byte tail_pad_[kCacheLineSize]{};
};

#if defined(_MSC_VER)
#pragma warning(pop)
#endif

static_assert(std::atomic<std::uint64_t>::is_always_lock_free, "SpscQueue requires lock-free 64-bit atomics");

} // namespace vespera

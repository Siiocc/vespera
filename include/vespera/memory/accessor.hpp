#pragma once
// Vespera - memory accessors: one interface, two implementations.
//   LocalMemoryAccessor    : in-process reads/writes (VirtualQuery pre-check, cached
//                            for reads, + SEH guard)
//   ExternalMemoryAccessor : cross-process (ReadProcessMemory / WriteProcessMemory / VirtualQueryEx)

#include "vespera/core/result.hpp"
#include "vespera/memory/types.hpp"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <shared_mutex>
#include <span>
#include <string_view>
#include <type_traits>
#include <vector>

namespace vespera::memory {

// Low-level memory access abstraction for in-process and cross-process targets.
class IMemoryAccessor {
public:
    virtual ~IMemoryAccessor() = default;

    [[nodiscard]] virtual Result<void> read_bytes(Address addr, std::span<std::byte> out) const = 0;
    [[nodiscard]] virtual Result<void> write_bytes(Address addr, std::span<const std::byte> data) = 0;

    // Module names are UTF-8 and matched case-insensitively. An empty name
    // selects the main executable module of the target process.
    [[nodiscard]] virtual Result<Address> get_module_base(std::string_view module_name) const = 0;
    [[nodiscard]] virtual Result<MemoryRegion> get_module_region(std::string_view module_name) const = 0;
    [[nodiscard]] virtual Result<std::vector<MemoryRegion>> enumerate_regions(const RegionFilter& filter) const = 0;

    template <typename T>
        requires std::is_trivially_copyable_v<T>
    [[nodiscard]] Result<T> read(Address addr) const {
        T val{};
        auto bytes = std::as_writable_bytes(std::span<T, 1>{&val, 1});
        if (auto res = read_bytes(addr, bytes); !res) return res.error();
        return val;
    }

    template <typename T>
        requires std::is_trivially_copyable_v<T>
    [[nodiscard]] Result<void> write(Address addr, const T& val) {
        auto bytes = std::as_bytes(std::span<const T, 1>{&val, 1});
        return write_bytes(addr, bytes);
    }

protected:
    IMemoryAccessor() = default;
    IMemoryAccessor(const IMemoryAccessor&) = default;
    IMemoryAccessor(IMemoryAccessor&&) = default;
    IMemoryAccessor& operator=(const IMemoryAccessor&) = default;
    IMemoryAccessor& operator=(IMemoryAccessor&&) = default;
};

// In-process accessor. Every access is pre-validated with VirtualQuery and the
// actual copy runs inside an SEH guard, so invalid / freed / guard pages yield
// ErrorCode::AccessDenied (or NullPointerDereference for the null page) instead
// of an access violation. Writes never change page protection.
//
// Read validation is cached: each accessor remembers the last kReadCacheSize
// VirtualQuery-validated readable spans, so repeated reads of the same objects
// (pointer chains, watchers) skip the syscall. A span that has since been
// freed / decommitted / made inaccessible still cannot crash the host: the SEH
// copy catches the fault, the stale span is evicted and the read reports
// AccessDenied. If a cached page was re-protected to PAGE_GUARD, the guard
// consumed by the faulting read is re-armed before returning. Writes are
// always validated with a fresh VirtualQuery (never cached). The cache is
// per-instance, thread-safe, and not copied with the accessor.
//
// Negative cache: when VirtualQuery reports a range unreadable (MEM_FREE,
// MEM_RESERVE, PAGE_NOACCESS, PAGE_GUARD, ...), the offending region is kept
// as an Invalid slot for negative_cache_ttl_ms (default 100 ms). Reads that
// overlap an unexpired Invalid slot fail with AccessDenied without a syscall
// and without touching the memory; after expiry the next read re-validates.
// A TTL of 0 disables it (pre-M7 behaviour). Trade-off: memory allocated at a
// just-freed address is refused for at most one TTL.
class LocalMemoryAccessor final : public IMemoryAccessor {
public:
    static constexpr std::size_t kReadCacheSize = 16;
    static constexpr uint32_t kDefaultNegativeCacheTtlMs = 100;
    // Regions in which a PAGE_GUARD was observed (guard sentinels).
    static constexpr std::size_t kGuardSentinelSize = 8;
    // Sentinel reads spanning more pages than this validate with VirtualQuery.
    static constexpr std::size_t kSentinelMaxPages = 8;

    LocalMemoryAccessor() = default;
    ~LocalMemoryAccessor() override = default;
    // The cache is never copied; the negative-cache TTL setting is.
    LocalMemoryAccessor(const LocalMemoryAccessor& other) noexcept
        : IMemoryAccessor(), negative_ttl_ms_(other.negative_cache_ttl_ms()),
          guard_sentinels_(other.guard_sentinels_enabled()) {}
    LocalMemoryAccessor& operator=(const LocalMemoryAccessor& other) noexcept {
        if (this != &other) {
            clear_read_cache();
            set_negative_cache_ttl_ms(other.negative_cache_ttl_ms());
            set_guard_sentinels(other.guard_sentinels_enabled());
        }
        return *this;
    }
    LocalMemoryAccessor(LocalMemoryAccessor&& other) noexcept
        : IMemoryAccessor(), negative_ttl_ms_(other.negative_cache_ttl_ms()),
          guard_sentinels_(other.guard_sentinels_enabled()) {}
    LocalMemoryAccessor& operator=(LocalMemoryAccessor&& other) noexcept {
        if (this != &other) {
            clear_read_cache();
            set_negative_cache_ttl_ms(other.negative_cache_ttl_ms());
            set_guard_sentinels(other.guard_sentinels_enabled());
        }
        return *this;
    }

    [[nodiscard]] Result<void> read_bytes(Address addr, std::span<std::byte> out) const override;
    [[nodiscard]] Result<void> write_bytes(Address addr, std::span<const std::byte> data) override;
    [[nodiscard]] Result<Address> get_module_base(std::string_view module_name) const override;
    [[nodiscard]] Result<MemoryRegion> get_module_region(std::string_view module_name) const override;
    [[nodiscard]] Result<std::vector<MemoryRegion>> enumerate_regions(const RegionFilter& filter) const override;

    // Forgets every cached readable span and guard sentinel; the next read of any address
    // re-validates with VirtualQuery. Call after freeing / re-protecting
    // memory the accessor has read, to get today's VirtualQuery-exact refusal
    // (including untouched guard pages) instead of the SEH fallback.
    void clear_read_cache() const noexcept;

    // Read counters since construction (diagnostics and tests):
    //   hits          = served by a Valid slot (hit_valid)
    //   negative_hits = refused by an unexpired Invalid slot (hit_negative)
    //   misses        = validated with VirtualQuery (miss_vq)
    [[nodiscard]] uint64_t read_cache_hits() const noexcept;
    [[nodiscard]] uint64_t read_cache_negative_hits() const noexcept;
    [[nodiscard]] uint64_t read_cache_misses() const noexcept;
    //   sentinel_reads = reads of a guard-sentinel region, validated per read
    //                    by a page-granular QueryWorkingSetEx (or VirtualQuery)
    [[nodiscard]] uint64_t read_sentinel_reads() const noexcept;

    // Guard sentinels (default on). Once a read observes PAGE_GUARD in a region
    // (VirtualQuery reports it, or a copy consumes it), that region is never
    // served from the span cache again: every read first checks the touched
    // pages with QueryWorkingSetEx, whose cost does not grow with the region
    // the way VirtualQuery's does, and refuses a guarded page without touching
    // it. Off = plain region cache (ablation baseline).
    void set_guard_sentinels(bool enabled) noexcept { guard_sentinels_.store(enabled, std::memory_order_relaxed); }
    [[nodiscard]] bool guard_sentinels_enabled() const noexcept { return guard_sentinels_.load(std::memory_order_relaxed); }

    // 0 disables the negative cache. Takes effect for later reads; existing
    // Invalid slots keep their expiry.
    void set_negative_cache_ttl_ms(uint32_t ttl_ms) noexcept { negative_ttl_ms_.store(ttl_ms, std::memory_order_relaxed); }
    [[nodiscard]] uint32_t negative_cache_ttl_ms() const noexcept { return negative_ttl_ms_.load(std::memory_order_relaxed); }

private:
    enum class SlotState : uint8_t { Empty, Valid, Invalid };
    enum class Lookup : uint8_t { Miss, Valid, Invalid };
    struct CachedSpan {
        Address begin{0};
        Address end{0}; // exclusive
        SlotState state{SlotState::Empty};
        uint64_t expire_ms{0}; // steady-clock ms deadline; Invalid slots only
    };
    [[nodiscard]] Lookup cache_lookup(Address addr, std::size_t len) const noexcept;
    void cache_insert(Address begin, Address end, SlotState state, uint64_t expire_ms) const noexcept;
    void cache_evict_overlapping(Address addr, std::size_t len) const noexcept;
    [[nodiscard]] bool sentinel_overlaps(Address addr, std::size_t len) const noexcept;
    void sentinel_add(Address begin, Address end) const noexcept;
    [[nodiscard]] Result<void> read_sentinel(Address addr, std::span<std::byte> out) const;

    mutable std::shared_mutex cache_mutex_;
    mutable std::array<CachedSpan, kReadCacheSize> cache_{};
    mutable std::size_t cache_next_{0};
    mutable std::atomic<uint64_t> cache_hits_{0};
    mutable std::atomic<uint64_t> cache_negative_hits_{0};
    mutable std::atomic<uint64_t> cache_misses_{0};
    mutable std::atomic<uint64_t> sentinel_reads_{0};
    mutable std::array<CachedSpan, kGuardSentinelSize> sentinels_{}; // guarded by cache_mutex_
    mutable std::size_t sentinel_next_{0};
    mutable std::atomic<bool> any_sentinel_{false};
    std::atomic<uint32_t> negative_ttl_ms_{kDefaultNegativeCacheTtlMs};
    std::atomic<bool> guard_sentinels_{true};
};

// Cross-process accessor owning a process HANDLE.
class ExternalMemoryAccessor final : public IMemoryAccessor {
public:
    // Opens the process with VM_READ | QUERY_INFORMATION (+ VM_WRITE | VM_OPERATION
    // when write_access is true).
    [[nodiscard]] static Result<ExternalMemoryAccessor> open(uint32_t pid, bool write_access = true);

    ~ExternalMemoryAccessor() override;
    ExternalMemoryAccessor(ExternalMemoryAccessor&& other) noexcept;
    ExternalMemoryAccessor& operator=(ExternalMemoryAccessor&& other) noexcept;
    ExternalMemoryAccessor(const ExternalMemoryAccessor&) = delete;
    ExternalMemoryAccessor& operator=(const ExternalMemoryAccessor&) = delete;

    [[nodiscard]] uint32_t pid() const noexcept { return pid_; }
    [[nodiscard]] void* native_handle() const noexcept { return process_; }

    [[nodiscard]] Result<void> read_bytes(Address addr, std::span<std::byte> out) const override;
    [[nodiscard]] Result<void> write_bytes(Address addr, std::span<const std::byte> data) override;
    [[nodiscard]] Result<Address> get_module_base(std::string_view module_name) const override;
    [[nodiscard]] Result<MemoryRegion> get_module_region(std::string_view module_name) const override;
    [[nodiscard]] Result<std::vector<MemoryRegion>> enumerate_regions(const RegionFilter& filter) const override;

private:
    ExternalMemoryAccessor(void* process, uint32_t pid) noexcept : process_(process), pid_(pid) {}
    void close() noexcept;

    void* process_{nullptr}; // HANDLE
    uint32_t pid_{0};
};

} // namespace vespera::memory

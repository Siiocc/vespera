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
class LocalMemoryAccessor final : public IMemoryAccessor {
public:
    static constexpr std::size_t kReadCacheSize = 16;

    LocalMemoryAccessor() = default;
    ~LocalMemoryAccessor() override = default;
    LocalMemoryAccessor(const LocalMemoryAccessor&) noexcept : IMemoryAccessor() {}
    LocalMemoryAccessor& operator=(const LocalMemoryAccessor& other) noexcept {
        if (this != &other) {
            clear_read_cache();
        }
        return *this;
    }
    LocalMemoryAccessor(LocalMemoryAccessor&&) noexcept : IMemoryAccessor() {}
    LocalMemoryAccessor& operator=(LocalMemoryAccessor&& other) noexcept {
        if (this != &other) {
            clear_read_cache();
        }
        return *this;
    }

    [[nodiscard]] Result<void> read_bytes(Address addr, std::span<std::byte> out) const override;
    [[nodiscard]] Result<void> write_bytes(Address addr, std::span<const std::byte> data) override;
    [[nodiscard]] Result<Address> get_module_base(std::string_view module_name) const override;
    [[nodiscard]] Result<MemoryRegion> get_module_region(std::string_view module_name) const override;
    [[nodiscard]] Result<std::vector<MemoryRegion>> enumerate_regions(const RegionFilter& filter) const override;

    // Forgets every cached readable span; the next read of any address
    // re-validates with VirtualQuery. Call after freeing / re-protecting
    // memory the accessor has read, to get today's VirtualQuery-exact refusal
    // (including untouched guard pages) instead of the SEH fallback.
    void clear_read_cache() const noexcept;

    // Number of reads served from the cache / validated with VirtualQuery
    // since construction (diagnostics and tests).
    [[nodiscard]] uint64_t read_cache_hits() const noexcept;
    [[nodiscard]] uint64_t read_cache_misses() const noexcept;

private:
    struct CachedSpan {
        Address begin{0};
        Address end{0}; // exclusive; begin == end means empty slot
    };
    [[nodiscard]] bool cache_contains(Address addr, std::size_t len) const noexcept;
    void cache_insert(Address begin, Address end) const noexcept;
    void cache_evict_overlapping(Address addr, std::size_t len) const noexcept;

    mutable std::shared_mutex cache_mutex_;
    mutable std::array<CachedSpan, kReadCacheSize> cache_{};
    mutable std::size_t cache_next_{0};
    mutable std::atomic<uint64_t> cache_hits_{0};
    mutable std::atomic<uint64_t> cache_misses_{0};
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

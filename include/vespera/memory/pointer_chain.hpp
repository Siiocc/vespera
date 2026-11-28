#pragma once
// Vespera - multi-level pointer chain resolver (Cheat-Engine semantics):
//   address = [[[[module + base_offset] + o1] + o2] + ...] + oN
// i.e. one dereference per offset; the final address is returned, not the value.

#include "vespera/core/result.hpp"
#include "vespera/memory/accessor.hpp"
#include "vespera/memory/types.hpp"

#include <atomic>
#include <cstddef>
#include <span>
#include <string>
#include <vector>

namespace vespera::memory {

class PointerChain {
public:
    PointerChain(std::string module_name, std::ptrdiff_t base_offset, std::vector<std::ptrdiff_t> offsets);
    PointerChain(Address absolute_base, std::vector<std::ptrdiff_t> offsets);

    PointerChain(const PointerChain& other);
    PointerChain(PointerChain&& other) noexcept;
    PointerChain& operator=(const PointerChain& other);
    PointerChain& operator=(PointerChain&& other) noexcept;
    ~PointerChain() = default;

    // Dereferences level by level. A null (or null-page) intermediate pointer
    // yields ErrorCode::NullPointerDereference; an unreadable / non-canonical
    // pointer yields ErrorCode::AccessDenied. The module base is cached after
    // the first successful lookup (one GetModuleHandle per chain lifetime);
    // the cache self-invalidates once if the base pointer becomes unreadable.
    // A module-relative chain with no offsets performs no read, so it cannot
    // detect a reloaded module: call invalidate_cache() after a module reload.
    // resolve() performs no heap allocation on success (error results carry a
    // message string and may allocate).
    [[nodiscard]] Result<Address> resolve(const IMemoryAccessor& accessor) const;
    void invalidate_cache() noexcept;

    [[nodiscard]] const std::string& module_name() const noexcept { return module_name_; }
    [[nodiscard]] std::ptrdiff_t base_offset() const noexcept { return base_offset_; }
    [[nodiscard]] std::span<const std::ptrdiff_t> offsets() const noexcept { return offsets_; }
    [[nodiscard]] bool is_module_relative() const noexcept { return module_relative_; }

private:
    [[nodiscard]] Result<Address> walk(const IMemoryAccessor& accessor, Address base) const;

    std::string module_name_;
    Address static_base_{0};
    std::ptrdiff_t base_offset_{0};
    std::vector<std::ptrdiff_t> offsets_;
    bool module_relative_{false};
    mutable std::atomic<Address> cached_module_base_{0}; // 0 = not cached
};

} // namespace vespera::memory

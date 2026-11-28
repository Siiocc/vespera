#pragma once
// Vespera - basic memory types shared by accessor / scanner / hook modules.

#include <cstddef>
#include <cstdint>
#include <limits>

namespace vespera::memory {

using Address = std::uintptr_t;

enum class MemoryProtect : uint32_t {
    None    = 0,
    Read    = 1 << 0,
    Write   = 1 << 1,
    Execute = 1 << 2,
};

[[nodiscard]] constexpr uint32_t operator|(MemoryProtect a, MemoryProtect b) noexcept {
    return static_cast<uint32_t>(a) | static_cast<uint32_t>(b);
}
[[nodiscard]] constexpr uint32_t operator|(uint32_t a, MemoryProtect b) noexcept {
    return a | static_cast<uint32_t>(b);
}
[[nodiscard]] constexpr bool has_protect(uint32_t mask, MemoryProtect flag) noexcept {
    return (mask & static_cast<uint32_t>(flag)) == static_cast<uint32_t>(flag) && flag != MemoryProtect::None;
}

struct MemoryRegion {
    Address base{0};
    std::size_t size{0};
    uint32_t protect_mask{0};   // Bitwise OR of MemoryProtect
    bool is_private{false};     // MEM_PRIVATE vs MEM_IMAGE / MEM_MAPPED

    [[nodiscard]] constexpr Address end() const noexcept { return base + size; }
    [[nodiscard]] constexpr bool contains(Address addr) const noexcept { return addr >= base && addr - base < size; }
};

struct RegionFilter {
    uint32_t required_protect{static_cast<uint32_t>(MemoryProtect::Read)};
    bool include_image{true};
    bool include_private{true};
    bool include_mapped{false};
    std::size_t min_size{0};
    // Vespera extension: restrict enumeration to [range_begin, range_end).
    // Regions straddling the bounds are clipped to the range.
    Address range_begin{0};
    Address range_end{std::numeric_limits<Address>::max()};
};

} // namespace vespera::memory

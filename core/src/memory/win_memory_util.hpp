#pragma once
// Private helpers shared by the Win32 accessors. Not part of the public API.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "vespera/memory/types.hpp"

#include <optional>
#include <string>
#include <string_view>

namespace vespera::memory::detail {

// Lowest address that can ever be mapped in a Win32 process (null page guard).
inline constexpr Address kNullPageLimit = 0x10000;
// Highest canonical user-mode address on x64 (47-bit user space).
inline constexpr Address kMaxUserAddress = 0x00007FFFFFFFFFFFull;

[[nodiscard]] inline bool is_plausible_user_pointer(Address p) noexcept {
    return p >= kNullPageLimit && p <= kMaxUserAddress;
}

[[nodiscard]] inline uint32_t protect_to_mask(DWORD protect) noexcept {
    if ((protect & PAGE_GUARD) != 0 || (protect & PAGE_NOACCESS) != 0) {
        return static_cast<uint32_t>(MemoryProtect::None);
    }
    const DWORD base = protect & 0xFFu; // strip PAGE_NOCACHE / PAGE_WRITECOMBINE etc.
    uint32_t mask = 0;
    switch (base) {
    case PAGE_READONLY: mask = static_cast<uint32_t>(MemoryProtect::Read); break;
    case PAGE_READWRITE:
    case PAGE_WRITECOPY: mask = MemoryProtect::Read | MemoryProtect::Write; break;
    case PAGE_EXECUTE: mask = static_cast<uint32_t>(MemoryProtect::Execute); break;
    case PAGE_EXECUTE_READ: mask = MemoryProtect::Read | MemoryProtect::Execute; break;
    case PAGE_EXECUTE_READWRITE:
    case PAGE_EXECUTE_WRITECOPY: mask = (MemoryProtect::Read | MemoryProtect::Write) | MemoryProtect::Execute; break;
    default: mask = 0; break;
    }
    return mask;
}

[[nodiscard]] inline bool mbi_readable(const MEMORY_BASIC_INFORMATION& mbi) noexcept {
    return mbi.State == MEM_COMMIT && has_protect(protect_to_mask(mbi.Protect), MemoryProtect::Read);
}
[[nodiscard]] inline bool mbi_writable(const MEMORY_BASIC_INFORMATION& mbi) noexcept {
    return mbi.State == MEM_COMMIT && has_protect(protect_to_mask(mbi.Protect), MemoryProtect::Write);
}
[[nodiscard]] inline bool mbi_executable(const MEMORY_BASIC_INFORMATION& mbi) noexcept {
    return mbi.State == MEM_COMMIT && has_protect(protect_to_mask(mbi.Protect), MemoryProtect::Execute);
}

// Applies a RegionFilter to one VirtualQuery(Ex) record. Returns the (possibly
// clipped) region when it passes.
[[nodiscard]] inline std::optional<MemoryRegion> filter_region(const MEMORY_BASIC_INFORMATION& mbi,
                                                               const RegionFilter& f) noexcept {
    if (mbi.State != MEM_COMMIT) {
        return std::nullopt;
    }
    switch (mbi.Type) {
    case MEM_IMAGE: if (!f.include_image) return std::nullopt; break;
    case MEM_PRIVATE: if (!f.include_private) return std::nullopt; break;
    case MEM_MAPPED: if (!f.include_mapped) return std::nullopt; break;
    default: return std::nullopt;
    }
    const uint32_t mask = protect_to_mask(mbi.Protect);
    if ((mask & f.required_protect) != f.required_protect) {
        return std::nullopt;
    }
    Address begin = reinterpret_cast<Address>(mbi.BaseAddress);
    Address end = begin + mbi.RegionSize;
    if (begin < f.range_begin) begin = f.range_begin;
    if (end > f.range_end) end = f.range_end;
    if (end <= begin) {
        return std::nullopt;
    }
    const std::size_t size = static_cast<std::size_t>(end - begin);
    if (size < f.min_size) {
        return std::nullopt;
    }
    return MemoryRegion{begin, size, mask, mbi.Type == MEM_PRIVATE};
}

// UTF-8 -> UTF-16. Returns false on invalid input.
[[nodiscard]] inline bool utf8_to_wide(std::string_view in, std::wstring& out) {
    out.clear();
    if (in.empty()) {
        return true;
    }
    const int needed = ::MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, in.data(), static_cast<int>(in.size()), nullptr, 0);
    if (needed <= 0) {
        return false;
    }
    out.resize(static_cast<std::size_t>(needed));
    return ::MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, in.data(), static_cast<int>(in.size()), out.data(), needed) == needed;
}

// Shared module-name rule for every accessor: case-insensitive match against
// either the full module file name ("game.exe") or the name without its last
// extension ("game"). `wanted` must be non-empty.
[[nodiscard]] inline bool module_name_matches(const wchar_t* module_file_name, const std::wstring& wanted) {
    if (::lstrcmpiW(module_file_name, wanted.c_str()) == 0) {
        return true;
    }
    const wchar_t* dot = nullptr;
    for (const wchar_t* p = module_file_name; *p != L'\0'; ++p) {
        if (*p == L'.') dot = p;
    }
    if (dot == nullptr) {
        return false;
    }
    const std::wstring stem(module_file_name, static_cast<std::size_t>(dot - module_file_name));
    return ::lstrcmpiW(stem.c_str(), wanted.c_str()) == 0;
}

// Range overflow guard: [addr, addr + len) must not wrap.
[[nodiscard]] inline bool range_wraps(Address addr, std::size_t len) noexcept {
    return len != 0 && addr + len - 1 < addr;
}

} // namespace vespera::memory::detail

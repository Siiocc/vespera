#include "win_memory_util.hpp"

#include <psapi.h>

#include "../common/seh_guard.h"
#include "vespera/memory/accessor.hpp"

#include <string>
#include <vector>

namespace vespera::memory {
namespace {

enum class Access { Read, Write };

// Verifies with VirtualQuery that every page of [addr, addr+len) is committed
// and has the requested access. Sets `touches_code` when any page is executable.
Result<void> validate_range(Address addr, std::size_t len, Access access, bool* touches_code) {
    if (addr < detail::kNullPageLimit) {
        return make_error(ErrorCode::NullPointerDereference, "null page access");
    }
    if (detail::range_wraps(addr, len) || addr + len - 1 > detail::kMaxUserAddress) {
        return make_error(ErrorCode::OutOfBounds, "range outside user address space");
    }
    Address cursor = addr;
    const Address end = addr + len;
    while (cursor < end) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (::VirtualQuery(reinterpret_cast<LPCVOID>(cursor), &mbi, sizeof(mbi)) == 0) {
            return make_error(ErrorCode::AccessDenied, "VirtualQuery failed");
        }
        const bool ok = access == Access::Read ? detail::mbi_readable(mbi) : detail::mbi_writable(mbi);
        if (!ok) {
            return make_error(ErrorCode::AccessDenied, access == Access::Read ? "page not readable" : "page not writable");
        }
        if (touches_code != nullptr && detail::mbi_executable(mbi)) {
            *touches_code = true;
        }
        const Address region_end = reinterpret_cast<Address>(mbi.BaseAddress) + mbi.RegionSize;
        if (region_end <= cursor) {
            return make_error(ErrorCode::InternalError, "VirtualQuery made no progress");
        }
        cursor = region_end;
    }
    return {};
}

Result<HMODULE> find_module(std::string_view module_name) {
    if (module_name.empty()) {
        HMODULE main = ::GetModuleHandleW(nullptr);
        if (main == nullptr) {
            return make_error(ErrorCode::NotFound, "main module not found");
        }
        return main;
    }
    std::wstring wide;
    if (!detail::utf8_to_wide(module_name, wide)) {
        return make_error(ErrorCode::InvalidArgument, "module name is not valid UTF-8");
    }
    // Same matching rule as ExternalMemoryAccessor (full name or stem, first
    // module in load order). GetModuleHandleW alone would append ".dll" to
    // extension-less names and miss "game" -> game.exe.
    HANDLE self = ::GetCurrentProcess();
    std::vector<HMODULE> modules(256);
    for (int attempt = 0; attempt < 4; ++attempt) {
        DWORD needed = 0;
        const auto bytes = static_cast<DWORD>(modules.size() * sizeof(HMODULE));
        if (::K32EnumProcessModules(self, modules.data(), bytes, &needed) == 0) {
            return make_error(ErrorCode::InternalError, "EnumProcessModules failed");
        }
        if (needed <= bytes) {
            modules.resize(needed / sizeof(HMODULE));
            break;
        }
        modules.resize(needed / sizeof(HMODULE) + 16); // modules were loaded meanwhile
    }
    wchar_t file_name[MAX_PATH];
    for (HMODULE candidate : modules) {
        if (::K32GetModuleBaseNameW(self, candidate, file_name, MAX_PATH) == 0) {
            continue;
        }
        if (detail::module_name_matches(file_name, wide)) {
            return candidate;
        }
    }
    return make_error(ErrorCode::NotFound, "module not loaded: " + std::string(module_name));
}

} // namespace

Result<void> LocalMemoryAccessor::read_bytes(Address addr, std::span<std::byte> out) const {
    if (out.empty()) {
        return {};
    }
    if (auto valid = validate_range(addr, out.size(), Access::Read, nullptr); !valid) {
        return valid;
    }
    // The page may still be freed/decommitted between the check and the copy:
    // the SEH guard turns that race into AccessDenied instead of a crash.
    if (vsp_seh_memcpy(out.data(), reinterpret_cast<const void*>(addr), out.size()) == 0) {
        return make_error(ErrorCode::AccessDenied, "access violation during read");
    }
    return {};
}

Result<void> LocalMemoryAccessor::write_bytes(Address addr, std::span<const std::byte> data) {
    if (data.empty()) {
        return {};
    }
    bool touches_code = false;
    if (auto valid = validate_range(addr, data.size(), Access::Write, &touches_code); !valid) {
        return valid;
    }
    if (vsp_seh_memcpy(reinterpret_cast<void*>(addr), data.data(), data.size()) == 0) {
        return make_error(ErrorCode::AccessDenied, "access violation during write");
    }
    if (touches_code) {
        ::FlushInstructionCache(::GetCurrentProcess(), reinterpret_cast<LPCVOID>(addr), data.size());
    }
    return {};
}

Result<Address> LocalMemoryAccessor::get_module_base(std::string_view module_name) const {
    auto mod = find_module(module_name);
    if (!mod) {
        return mod.error();
    }
    return reinterpret_cast<Address>(mod.value());
}

Result<MemoryRegion> LocalMemoryAccessor::get_module_region(std::string_view module_name) const {
    auto mod = find_module(module_name);
    if (!mod) {
        return mod.error();
    }
    MODULEINFO info{};
    if (::K32GetModuleInformation(::GetCurrentProcess(), mod.value(), &info, sizeof(info)) == 0) {
        return make_error(ErrorCode::InternalError, "GetModuleInformation failed");
    }
    return MemoryRegion{reinterpret_cast<Address>(info.lpBaseOfDll), static_cast<std::size_t>(info.SizeOfImage),
                        static_cast<uint32_t>(MemoryProtect::Read), false};
}

Result<std::vector<MemoryRegion>> LocalMemoryAccessor::enumerate_regions(const RegionFilter& filter) const {
    if (filter.range_end <= filter.range_begin) {
        return make_error(ErrorCode::InvalidArgument, "empty enumeration range");
    }
    std::vector<MemoryRegion> regions;
    SYSTEM_INFO si{};
    ::GetSystemInfo(&si);
    Address cursor = reinterpret_cast<Address>(si.lpMinimumApplicationAddress);
    const Address max_addr = reinterpret_cast<Address>(si.lpMaximumApplicationAddress);
    if (cursor < filter.range_begin) {
        cursor = filter.range_begin;
    }
    while (cursor < max_addr && cursor < filter.range_end) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (::VirtualQuery(reinterpret_cast<LPCVOID>(cursor), &mbi, sizeof(mbi)) == 0) {
            break;
        }
        if (auto region = detail::filter_region(mbi, filter)) {
            regions.push_back(*region);
        }
        const Address next = reinterpret_cast<Address>(mbi.BaseAddress) + mbi.RegionSize;
        if (next <= cursor) {
            break;
        }
        cursor = next;
    }
    return regions;
}

} // namespace vespera::memory

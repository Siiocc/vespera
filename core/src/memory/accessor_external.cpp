#include "win_memory_util.hpp"

#include <tlhelp32.h>

#include "vespera/memory/accessor.hpp"

#include <string>
#include <utility>

namespace vespera::memory {
namespace {

std::string win32_error(const char* what) {
    return std::string(what) + " (Win32 error " + std::to_string(::GetLastError()) + ")";
}

struct ModuleHit {
    Address base{0};
    std::size_t size{0};
};

// Toolhelp module lookup. An empty wide name selects the first module (the
// main executable). Matches either the full module name ("game.exe") or the
// name without extension ("game").
Result<ModuleHit> find_remote_module(uint32_t pid, std::string_view module_name) {
    std::wstring wanted;
    if (!detail::utf8_to_wide(module_name, wanted)) {
        return make_error(ErrorCode::InvalidArgument, "module name is not valid UTF-8");
    }

    HANDLE snap = INVALID_HANDLE_VALUE;
    for (int attempt = 0; attempt < 8; ++attempt) {
        snap = ::CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid);
        if (snap != INVALID_HANDLE_VALUE || ::GetLastError() != ERROR_BAD_LENGTH) {
            break; // ERROR_BAD_LENGTH: target was loading modules, retry
        }
    }
    if (snap == INVALID_HANDLE_VALUE) {
        return make_error(ErrorCode::AccessDenied, win32_error("CreateToolhelp32Snapshot failed"));
    }

    MODULEENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    Result<ModuleHit> result = make_error(ErrorCode::NotFound, "module not loaded: " + std::string(module_name));
    for (BOOL ok = ::Module32FirstW(snap, &entry); ok != FALSE; ok = ::Module32NextW(snap, &entry)) {
        const bool match = wanted.empty() || detail::module_name_matches(entry.szModule, wanted);
        if (match) {
            result = ModuleHit{reinterpret_cast<Address>(entry.modBaseAddr), static_cast<std::size_t>(entry.modBaseSize)};
            break;
        }
    }
    ::CloseHandle(snap);
    return result;
}

} // namespace

Result<ExternalMemoryAccessor> ExternalMemoryAccessor::open(uint32_t pid, bool write_access) {
    if (pid == 0) {
        return make_error(ErrorCode::InvalidArgument, "pid must be non-zero");
    }
    DWORD rights = PROCESS_VM_READ | PROCESS_QUERY_INFORMATION;
    if (write_access) {
        rights |= PROCESS_VM_WRITE | PROCESS_VM_OPERATION;
    }
    HANDLE process = ::OpenProcess(rights, FALSE, pid);
    if (process == nullptr) {
        const DWORD err = ::GetLastError();
        const ErrorCode code = err == ERROR_INVALID_PARAMETER ? ErrorCode::NotFound : ErrorCode::AccessDenied;
        return make_error(code, "OpenProcess failed (Win32 error " + std::to_string(err) + ")");
    }
    return ExternalMemoryAccessor{process, pid};
}

ExternalMemoryAccessor::~ExternalMemoryAccessor() { close(); }

ExternalMemoryAccessor::ExternalMemoryAccessor(ExternalMemoryAccessor&& other) noexcept
    : IMemoryAccessor(std::move(other)),
      process_(std::exchange(other.process_, nullptr)),
      pid_(std::exchange(other.pid_, 0)) {}

ExternalMemoryAccessor& ExternalMemoryAccessor::operator=(ExternalMemoryAccessor&& other) noexcept {
    if (this != &other) {
        close();
        process_ = std::exchange(other.process_, nullptr);
        pid_ = std::exchange(other.pid_, 0);
    }
    return *this;
}

void ExternalMemoryAccessor::close() noexcept {
    if (process_ != nullptr) {
        ::CloseHandle(static_cast<HANDLE>(process_));
        process_ = nullptr;
    }
}

Result<void> ExternalMemoryAccessor::read_bytes(Address addr, std::span<std::byte> out) const {
    if (out.empty()) {
        return {};
    }
    if (process_ == nullptr) {
        return make_error(ErrorCode::InvalidArgument, "accessor has no process handle");
    }
    if (addr < detail::kNullPageLimit) {
        return make_error(ErrorCode::NullPointerDereference, "null page access");
    }
    if (detail::range_wraps(addr, out.size())) {
        return make_error(ErrorCode::OutOfBounds, "address range wraps");
    }
    SIZE_T done = 0;
    if (::ReadProcessMemory(static_cast<HANDLE>(process_), reinterpret_cast<LPCVOID>(addr), out.data(), out.size(), &done) == FALSE ||
        done != out.size()) {
        return make_error(ErrorCode::AccessDenied, win32_error("ReadProcessMemory failed"));
    }
    return {};
}

Result<void> ExternalMemoryAccessor::write_bytes(Address addr, std::span<const std::byte> data) {
    if (data.empty()) {
        return {};
    }
    if (process_ == nullptr) {
        return make_error(ErrorCode::InvalidArgument, "accessor has no process handle");
    }
    if (addr < detail::kNullPageLimit) {
        return make_error(ErrorCode::NullPointerDereference, "null page access");
    }
    if (detail::range_wraps(addr, data.size())) {
        return make_error(ErrorCode::OutOfBounds, "address range wraps");
    }
    // Pre-check writability so read-only pages are refused consistently with
    // LocalMemoryAccessor (WriteProcessMemory may otherwise silently re-protect
    // image pages on some Windows builds).
    bool touches_code = false;
    Address cursor = addr;
    const Address end = addr + data.size();
    while (cursor < end) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (::VirtualQueryEx(static_cast<HANDLE>(process_), reinterpret_cast<LPCVOID>(cursor), &mbi, sizeof(mbi)) == 0) {
            return make_error(ErrorCode::AccessDenied, win32_error("VirtualQueryEx failed"));
        }
        if (!detail::mbi_writable(mbi)) {
            return make_error(ErrorCode::AccessDenied, "page not writable");
        }
        touches_code = touches_code || detail::mbi_executable(mbi);
        const Address next = reinterpret_cast<Address>(mbi.BaseAddress) + mbi.RegionSize;
        if (next <= cursor) {
            return make_error(ErrorCode::InternalError, "VirtualQueryEx made no progress");
        }
        cursor = next;
    }
    SIZE_T done = 0;
    if (::WriteProcessMemory(static_cast<HANDLE>(process_), reinterpret_cast<LPVOID>(addr), data.data(), data.size(), &done) == FALSE ||
        done != data.size()) {
        return make_error(ErrorCode::AccessDenied, win32_error("WriteProcessMemory failed"));
    }
    if (touches_code) {
        ::FlushInstructionCache(static_cast<HANDLE>(process_), reinterpret_cast<LPCVOID>(addr), data.size());
    }
    return {};
}

Result<Address> ExternalMemoryAccessor::get_module_base(std::string_view module_name) const {
    if (process_ == nullptr) {
        return make_error(ErrorCode::InvalidArgument, "accessor has no process handle");
    }
    auto hit = find_remote_module(pid_, module_name);
    if (!hit) {
        return hit.error();
    }
    return hit.value().base;
}

Result<MemoryRegion> ExternalMemoryAccessor::get_module_region(std::string_view module_name) const {
    if (process_ == nullptr) {
        return make_error(ErrorCode::InvalidArgument, "accessor has no process handle");
    }
    auto hit = find_remote_module(pid_, module_name);
    if (!hit) {
        return hit.error();
    }
    return MemoryRegion{hit.value().base, hit.value().size, static_cast<uint32_t>(MemoryProtect::Read), false};
}

Result<std::vector<MemoryRegion>> ExternalMemoryAccessor::enumerate_regions(const RegionFilter& filter) const {
    if (process_ == nullptr) {
        return make_error(ErrorCode::InvalidArgument, "accessor has no process handle");
    }
    if (filter.range_end <= filter.range_begin) {
        return make_error(ErrorCode::InvalidArgument, "empty enumeration range");
    }
    std::vector<MemoryRegion> regions;
    SYSTEM_INFO si{};
    ::GetNativeSystemInfo(&si);
    Address cursor = reinterpret_cast<Address>(si.lpMinimumApplicationAddress);
    const Address max_addr = reinterpret_cast<Address>(si.lpMaximumApplicationAddress);
    if (cursor < filter.range_begin) {
        cursor = filter.range_begin;
    }
    while (cursor < max_addr && cursor < filter.range_end) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (::VirtualQueryEx(static_cast<HANDLE>(process_), reinterpret_cast<LPCVOID>(cursor), &mbi, sizeof(mbi)) == 0) {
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

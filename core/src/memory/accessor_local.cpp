#include "win_memory_util.hpp"

#include <psapi.h>

#include "../common/seh_guard.h"
#include "vespera/memory/accessor.hpp"

#include <chrono>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <vector>

namespace vespera::memory {
namespace {

// Negative-cache expiry clock. steady_clock is QueryPerformanceCounter on
// MSVC, so a TTL of N ms expires after N ms rather than at the next
// ~15.6 ms GetTickCount64 tick (which made TTL 1 and TTL 10 indistinguishable).
uint64_t monotonic_ms() noexcept {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

enum class Access { Read, Write };

// Cheap address-space checks shared by reads and writes (no syscall).
Result<void> check_user_range(Address addr, std::size_t len) {
    if (addr < detail::kNullPageLimit) {
        return make_error(ErrorCode::NullPointerDereference, "null page access");
    }
    if (detail::range_wraps(addr, len) || addr + len - 1 > detail::kMaxUserAddress) {
        return make_error(ErrorCode::OutOfBounds, "range outside user address space");
    }
    return {};
}

// Verifies with VirtualQuery that every page of [addr, addr+len) is committed
// and has the requested access. Sets `touches_code` when any page is executable.
// On success `span_out` (optional) receives the contiguous run of validated
// regions [first region base, last region end), which covers the range.
// When a page is refused because of its state / protection, `bad_begin` /
// `bad_end` (optional) receive that VirtualQuery region (the negative-cache span).
// The caller must have passed check_user_range first.
Result<void> validate_range(Address addr, std::size_t len, Access access, bool* touches_code,
                            Address* span_begin = nullptr, Address* span_end = nullptr,
                            Address* bad_begin = nullptr, Address* bad_end = nullptr, bool* bad_guard = nullptr) {
    Address cursor = addr;
    const Address end = addr + len;
    while (cursor < end) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (::VirtualQuery(reinterpret_cast<LPCVOID>(cursor), &mbi, sizeof(mbi)) == 0) {
            return make_error(ErrorCode::AccessDenied, "VirtualQuery failed");
        }
        const bool ok = access == Access::Read ? detail::mbi_readable(mbi) : detail::mbi_writable(mbi);
        if (!ok) {
            if (bad_begin != nullptr && bad_end != nullptr) {
                *bad_begin = reinterpret_cast<Address>(mbi.BaseAddress);
                *bad_end = *bad_begin + mbi.RegionSize;
            }
            if (bad_guard != nullptr) {
                *bad_guard = mbi.State == MEM_COMMIT && (mbi.Protect & PAGE_GUARD) != 0;
            }
            return make_error(ErrorCode::AccessDenied, access == Access::Read ? "page not readable" : "page not writable");
        }
        if (touches_code != nullptr && detail::mbi_executable(mbi)) {
            *touches_code = true;
        }
        const Address region_end = reinterpret_cast<Address>(mbi.BaseAddress) + mbi.RegionSize;
        if (region_end <= cursor) {
            return make_error(ErrorCode::InternalError, "VirtualQuery made no progress");
        }
        if (span_begin != nullptr && cursor == addr) {
            *span_begin = reinterpret_cast<Address>(mbi.BaseAddress);
        }
        cursor = region_end;
    }
    if (span_end != nullptr) {
        *span_end = cursor;
    }
    return {};
}

// Page-granular readability check. QueryWorkingSetEx inspects only the pages
// asked about, so unlike VirtualQuery its cost does not grow with the run of
// resident pages after the address. A PAGE_GUARD page is never reported Valid
// (its PTE is invalid so the access can fault); a Valid page also carries its
// Win32 protection, which is checked for good measure. Returns true only when
// every page is resident and readable; false means "unknown, ask VirtualQuery"
// (untouched, trimmed, guarded, no-access, decommitted, or API failure).
bool pages_resident_readable(Address addr, std::size_t len, std::size_t page_size) noexcept {
    PSAPI_WORKING_SET_EX_INFORMATION info[LocalMemoryAccessor::kSentinelMaxPages]{};
    const Address first = addr & ~(static_cast<Address>(page_size) - 1);
    const Address last = (addr + len - 1) & ~(static_cast<Address>(page_size) - 1);
    const std::size_t pages = static_cast<std::size_t>((last - first) / page_size) + 1;
    if (pages > LocalMemoryAccessor::kSentinelMaxPages) {
        return false;
    }
    for (std::size_t i = 0; i < pages; ++i) {
        info[i].VirtualAddress = reinterpret_cast<PVOID>(first + i * page_size);
    }
    if (::K32QueryWorkingSetEx(::GetCurrentProcess(), info, static_cast<DWORD>(pages * sizeof(info[0]))) == 0) {
        return false;
    }
    for (std::size_t i = 0; i < pages; ++i) {
        const auto& a = info[i].VirtualAttributes;
        if (a.Valid == 0) {
            return false;
        }
        const auto prot = static_cast<DWORD>(a.Win32Protection);
        if (!has_protect(detail::protect_to_mask(prot), MemoryProtect::Read)) {
            return false;
        }
    }
    return true;
}

std::size_t system_page_size() noexcept {
    SYSTEM_INFO si{};
    ::GetSystemInfo(&si);
    return si.dwPageSize;
}

// A guard page consumed by a stale-cache read is re-armed, so the owner of the
// page (stack growth, a game's own tripwire) still sees its one-shot fault.
void rearm_guard_page(Address fault_addr) {
    MEMORY_BASIC_INFORMATION mbi{};
    if (fault_addr == 0 ||
        ::VirtualQuery(reinterpret_cast<LPCVOID>(fault_addr), &mbi, sizeof(mbi)) == 0 ||
        mbi.State != MEM_COMMIT || (mbi.Protect & PAGE_GUARD) != 0 || (mbi.Protect & PAGE_NOACCESS) != 0) {
        return;
    }
    DWORD old = 0;
    ::VirtualProtect(reinterpret_cast<LPVOID>(fault_addr), 1, mbi.Protect | PAGE_GUARD, &old);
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

LocalMemoryAccessor::Lookup LocalMemoryAccessor::cache_lookup(Address addr, std::size_t len) const noexcept {
    const Address last = addr + len - 1; // len >= 1, range checked: no wrap
    bool valid = false;
    uint64_t now = 0; // read lazily: only Invalid slots need the clock
    std::shared_lock lock(cache_mutex_);
    for (const CachedSpan& span : cache_) {
        if (span.state == SlotState::Valid) {
            if (addr >= span.begin && last < span.end) valid = true;
        } else if (span.state == SlotState::Invalid && addr < span.end && last >= span.begin) {
            if (now == 0) now = monotonic_ms();
            if (now < span.expire_ms) return Lookup::Invalid; // overlaps an unreadable region
        }
    }
    return valid ? Lookup::Valid : Lookup::Miss;
}

void LocalMemoryAccessor::cache_insert(Address begin, Address end, SlotState state, uint64_t expire_ms) const noexcept {
    if (end <= begin) {
        return;
    }
    std::unique_lock lock(cache_mutex_);
    for (CachedSpan& span : cache_) {
        if (span.state != SlotState::Empty && span.begin == begin) { // same region queried again: refresh it
            span = CachedSpan{begin, end, state, expire_ms};
            return;
        }
    }
    cache_[cache_next_] = CachedSpan{begin, end, state, expire_ms};
    cache_next_ = (cache_next_ + 1) % kReadCacheSize;
}

void LocalMemoryAccessor::cache_evict_overlapping(Address addr, std::size_t len) const noexcept {
    const Address last = addr + len - 1;
    std::unique_lock lock(cache_mutex_);
    for (CachedSpan& span : cache_) {
        if (span.state == SlotState::Valid && addr < span.end && last >= span.begin) {
            span = CachedSpan{};
        }
    }
}

bool LocalMemoryAccessor::sentinel_overlaps(Address addr, std::size_t len) const noexcept {
    if (!any_sentinel_.load(std::memory_order_acquire)) {
        return false; // common case: no guard ever seen, no lock taken
    }
    const Address last = addr + len - 1;
    std::shared_lock lock(cache_mutex_);
    for (const CachedSpan& span : sentinels_) {
        if (span.state != SlotState::Empty && addr < span.end && last >= span.begin) {
            return true;
        }
    }
    return false;
}

void LocalMemoryAccessor::sentinel_add(Address begin, Address end) const noexcept {
    if (end <= begin) {
        return;
    }
    std::unique_lock lock(cache_mutex_);
    for (CachedSpan& span : cache_) { // the region is no longer served from the span cache
        if (span.state == SlotState::Valid && begin < span.end && end > span.begin) {
            span = CachedSpan{};
        }
    }
    for (const CachedSpan& span : sentinels_) {
        if (span.state != SlotState::Empty && span.begin <= begin && end <= span.end) {
            return; // already covered
        }
    }
    sentinels_[sentinel_next_] = CachedSpan{begin, end, SlotState::Invalid, 0};
    sentinel_next_ = (sentinel_next_ + 1) % kGuardSentinelSize;
    any_sentinel_.store(true, std::memory_order_release);
}

// Read of a region known to carry a guard page: validated per read, never
// cached, never negative-cached (a refusal costs one page query, so there is
// no reason to keep refusing once the host has disarmed the page).
Result<void> LocalMemoryAccessor::read_sentinel(Address addr, std::span<std::byte> out) const {
    sentinel_reads_.fetch_add(1, std::memory_order_relaxed);
    static const std::size_t page = system_page_size();
    if (!pages_resident_readable(addr, out.size(), page)) {
        if (auto valid = validate_range(addr, out.size(), Access::Read, nullptr); !valid) {
            return valid;
        }
    }
    unsigned long code = 0;
    uintptr_t fault_addr = 0;
    if (vsp_seh_memcpy_ex(out.data(), reinterpret_cast<const void*>(addr), out.size(), &code, &fault_addr) == 0) {
        if (code == static_cast<unsigned long>(EXCEPTION_GUARD_PAGE)) { // armed between check and copy
            rearm_guard_page(static_cast<Address>(fault_addr));
        }
        return make_error(ErrorCode::AccessDenied, "access violation during read");
    }
    return {};
}

void LocalMemoryAccessor::clear_read_cache() const noexcept {
    std::unique_lock lock(cache_mutex_);
    cache_.fill(CachedSpan{});
    cache_next_ = 0;
    sentinels_.fill(CachedSpan{});
    sentinel_next_ = 0;
    any_sentinel_.store(false, std::memory_order_release);
}

uint64_t LocalMemoryAccessor::read_cache_hits() const noexcept {
    return cache_hits_.load(std::memory_order_relaxed);
}

uint64_t LocalMemoryAccessor::read_cache_negative_hits() const noexcept {
    return cache_negative_hits_.load(std::memory_order_relaxed);
}

uint64_t LocalMemoryAccessor::read_cache_misses() const noexcept {
    return cache_misses_.load(std::memory_order_relaxed);
}

uint64_t LocalMemoryAccessor::read_sentinel_reads() const noexcept {
    return sentinel_reads_.load(std::memory_order_relaxed);
}

Result<void> LocalMemoryAccessor::read_bytes(Address addr, std::span<std::byte> out) const {
    if (out.empty()) {
        return {};
    }
    if (auto valid = check_user_range(addr, out.size()); !valid) {
        return valid;
    }
    // Fast paths: the range lies inside a span VirtualQuery already reported
    // readable (Valid), or overlaps a region it reported unreadable less than
    // one TTL ago (Invalid: refused without a syscall or a dereference).
    // Slow path: validate (refusing guard / no-access / uncommitted pages
    // before touching them) and remember the validated or refused region.
    const bool sentinels = guard_sentinels_enabled();
    if (sentinels && sentinel_overlaps(addr, out.size())) {
        return read_sentinel(addr, out);
    }
    const Lookup hit = cache_lookup(addr, out.size());
    if (hit == Lookup::Invalid) {
        cache_negative_hits_.fetch_add(1, std::memory_order_relaxed);
        return make_error(ErrorCode::AccessDenied, "page not readable (negative cache)");
    }
    if (hit == Lookup::Valid) {
        cache_hits_.fetch_add(1, std::memory_order_relaxed);
    } else {
        cache_misses_.fetch_add(1, std::memory_order_relaxed);
        Address span_begin = 0, span_end = 0, bad_begin = 0, bad_end = 0;
        bool bad_guard = false;
        if (auto valid = validate_range(addr, out.size(), Access::Read, nullptr, &span_begin, &span_end, &bad_begin,
                                        &bad_end, &bad_guard);
            !valid) {
            if (sentinels && bad_guard) { // a guard seen without touching it: watch this region from now on
                sentinel_add(bad_begin, bad_end);
                return valid;
            }
            const uint32_t ttl = negative_cache_ttl_ms();
            if (ttl != 0 && bad_end > bad_begin) {
                cache_insert(bad_begin, bad_end, SlotState::Invalid, monotonic_ms() + ttl);
            }
            return valid;
        }
        cache_insert(span_begin, span_end, SlotState::Valid, 0);
    }
    // The page may be freed / decommitted / re-protected after validation (or
    // after it was cached): the SEH guard turns that into AccessDenied instead
    // of a crash, and the stale span is dropped.
    unsigned long code = 0;
    uintptr_t fault_addr = 0;
    if (vsp_seh_memcpy_ex(out.data(), reinterpret_cast<const void*>(addr), out.size(), &code, &fault_addr) == 0) {
        cache_evict_overlapping(addr, out.size());
        if (code == static_cast<unsigned long>(EXCEPTION_GUARD_PAGE)) {
            rearm_guard_page(static_cast<Address>(fault_addr));
            if (sentinels) { // consumed once; never again from a stale span
                static const std::size_t page = system_page_size();
                const Address fp = static_cast<Address>(fault_addr) & ~(static_cast<Address>(page) - 1);
                sentinel_add(fp, fp + page);
            }
        }
        return make_error(ErrorCode::AccessDenied, "access violation during read");
    }
    return {};
}

Result<void> LocalMemoryAccessor::write_bytes(Address addr, std::span<const std::byte> data) {
    if (data.empty()) {
        return {};
    }
    if (auto valid = check_user_range(addr, data.size()); !valid) {
        return valid;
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

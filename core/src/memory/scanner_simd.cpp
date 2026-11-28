// Vespera - IDA-style pattern compiler and AVX2 / SSE2 / scalar scan kernels.
//
// All kernels share the same contract and are verified for bit-identical
// output by tests/test_memory.cpp. The SIMD kernels filter candidate positions
// by comparing two anchor bytes (first and last non-wildcard byte) 16/32
// positions at a time, then confirm each candidate with the masked scalar check.
// No /arch:AVX2 is required: the AVX2 kernel is selected at runtime via CPUID +
// XGETBV, so the binary still runs on SSE2-only x64 machines.

#include "vespera/memory/scanner.hpp"

#include <immintrin.h>
#include <intrin.h>

#include <algorithm>
#include <bit>
#include <cctype>
#include <string>

#if defined(__clang__)
#define VESPERA_TARGET_AVX2 __attribute__((target("avx2")))
#else
#define VESPERA_TARGET_AVX2
#endif

namespace vespera::memory {
namespace {

constexpr std::size_t kMaxPatternBytes = 4096;
constexpr std::size_t kScanChunkBytes = 1u << 20; // 1 MiB of start positions per read

int hex_value(char c) noexcept {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

bool is_space(char c) noexcept {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f';
}

// Common "push and check limit" helper. Returns true when the limit is reached.
inline bool emit(std::vector<std::size_t>& out, std::size_t pos, std::size_t& appended, std::size_t limit) {
    out.push_back(pos);
    ++appended;
    return limit != 0 && appended >= limit;
}

std::size_t scan_scalar(const uint8_t* hay, std::size_t n, const Pattern& pat, std::size_t limit,
                        std::vector<std::size_t>& out) {
    const std::size_t len = pat.size();
    if (n < len) return 0;
    const std::size_t a = pat.anchor_index();
    const uint8_t first = pat.bytes()[a];
    const std::size_t last = n - len;
    std::size_t appended = 0;
    for (std::size_t p = 0; p <= last; ++p) {
        if (hay[p + a] == first && pat.matches(hay + p)) {
            if (emit(out, p, appended, limit)) return appended;
        }
    }
    return appended;
}

std::size_t scan_sse2(const uint8_t* hay, std::size_t n, const Pattern& pat, std::size_t limit,
                      std::vector<std::size_t>& out) {
    const std::size_t len = pat.size();
    if (n < len) return 0;
    const std::size_t a = pat.anchor_index();
    const std::size_t t = pat.tail_anchor_index();
    const std::size_t last = n - len;           // last valid start position
    const std::size_t positions = last + 1;
    const __m128i va = _mm_set1_epi8(static_cast<char>(pat.bytes()[a]));
    const __m128i vt = _mm_set1_epi8(static_cast<char>(pat.bytes()[t]));

    std::size_t appended = 0;
    std::size_t p = 0;
    // Highest byte loaded: p + t + 15 <= (positions - 16) + t + 15 = last + t <= n - 1.
    for (; p + 16 <= positions; p += 16) {
        const __m128i x = _mm_loadu_si128(reinterpret_cast<const __m128i*>(hay + p + a));
        const __m128i y = _mm_loadu_si128(reinterpret_cast<const __m128i*>(hay + p + t));
        auto bits = static_cast<uint32_t>(_mm_movemask_epi8(_mm_and_si128(_mm_cmpeq_epi8(x, va), _mm_cmpeq_epi8(y, vt))));
        while (bits != 0) {
            const std::size_t i = static_cast<std::size_t>(std::countr_zero(bits));
            bits &= bits - 1;
            if (pat.matches(hay + p + i)) {
                if (emit(out, p + i, appended, limit)) return appended;
            }
        }
    }
    for (; p <= last; ++p) {
        if (pat.matches(hay + p)) {
            if (emit(out, p, appended, limit)) return appended;
        }
    }
    return appended;
}

VESPERA_TARGET_AVX2
std::size_t scan_avx2(const uint8_t* hay, std::size_t n, const Pattern& pat, std::size_t limit,
                      std::vector<std::size_t>& out) {
    const std::size_t len = pat.size();
    if (n < len) return 0;
    const std::size_t a = pat.anchor_index();
    const std::size_t t = pat.tail_anchor_index();
    const std::size_t last = n - len;
    const std::size_t positions = last + 1;
    const __m256i va = _mm256_set1_epi8(static_cast<char>(pat.bytes()[a]));
    const __m256i vt = _mm256_set1_epi8(static_cast<char>(pat.bytes()[t]));

    std::size_t appended = 0;
    std::size_t p = 0;
    bool done = false;
    // Highest byte loaded: p + t + 31 <= last + t <= n - 1.
    for (; p + 32 <= positions && !done; p += 32) {
        const __m256i x = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(hay + p + a));
        const __m256i y = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(hay + p + t));
        auto bits = static_cast<uint32_t>(
            _mm256_movemask_epi8(_mm256_and_si256(_mm256_cmpeq_epi8(x, va), _mm256_cmpeq_epi8(y, vt))));
        while (bits != 0) {
            const std::size_t i = static_cast<std::size_t>(std::countr_zero(bits));
            bits &= bits - 1;
            if (pat.matches(hay + p + i)) {
                if (emit(out, p + i, appended, limit)) {
                    done = true;
                    break;
                }
            }
        }
    }
    _mm256_zeroupper();
    if (done) return appended;
    for (; p <= last; ++p) {
        if (pat.matches(hay + p)) {
            if (emit(out, p, appended, limit)) return appended;
        }
    }
    return appended;
}

bool detect_avx2() noexcept {
    int regs[4]{};
    __cpuid(regs, 0);
    if (regs[0] < 7) return false;
    __cpuid(regs, 1);
    const bool osxsave = (regs[2] & (1 << 27)) != 0;
    const bool avx = (regs[2] & (1 << 28)) != 0;
    if (!osxsave || !avx) return false;
    // OS must save/restore XMM (bit 1) and YMM (bit 2) state.
    if ((_xgetbv(0) & 0x6) != 0x6) return false;
    __cpuidex(regs, 7, 0);
    return (regs[1] & (1 << 5)) != 0;
}

} // namespace

// ---------------------------------------------------------------------------
// Pattern
// ---------------------------------------------------------------------------
Result<Pattern> Pattern::compile(std::string_view ida_pattern) {
    Pattern pat;
    std::size_t i = 0;
    const std::size_t n = ida_pattern.size();
    while (i < n) {
        while (i < n && is_space(ida_pattern[i])) ++i;
        if (i >= n) break;
        std::size_t j = i;
        while (j < n && !is_space(ida_pattern[j])) ++j;
        const std::string_view tok = ida_pattern.substr(i, j - i);
        i = j;

        if (tok == "?" || tok == "??") {
            pat.bytes_.push_back(0);
            pat.mask_.push_back(0x00);
        } else if (tok.size() == 2 && hex_value(tok[0]) >= 0 && hex_value(tok[1]) >= 0) {
            pat.bytes_.push_back(static_cast<uint8_t>((hex_value(tok[0]) << 4) | hex_value(tok[1])));
            pat.mask_.push_back(0xFF);
        } else {
            return make_error(ErrorCode::InvalidArgument, "invalid pattern token '" + std::string(tok) + "'");
        }
        if (pat.bytes_.size() > kMaxPatternBytes) {
            return make_error(ErrorCode::InvalidArgument, "pattern longer than 4096 bytes");
        }
    }
    if (pat.bytes_.empty()) {
        return make_error(ErrorCode::InvalidArgument, "empty pattern");
    }
    const auto first = std::find(pat.mask_.begin(), pat.mask_.end(), uint8_t{0xFF});
    if (first == pat.mask_.end()) {
        return make_error(ErrorCode::InvalidArgument, "pattern consists only of wildcards");
    }
    pat.anchor_idx_ = static_cast<std::size_t>(first - pat.mask_.begin());
    const auto last = std::find(pat.mask_.rbegin(), pat.mask_.rend(), uint8_t{0xFF});
    pat.tail_idx_ = pat.mask_.size() - 1 - static_cast<std::size_t>(last - pat.mask_.rbegin());
    return pat;
}

bool Pattern::matches(const uint8_t* data) const noexcept {
    const std::size_t n = bytes_.size();
    const uint8_t* b = bytes_.data();
    const uint8_t* m = mask_.data();
    for (std::size_t k = 0; k < n; ++k) {
        if (((data[k] ^ b[k]) & m[k]) != 0) {
            return false;
        }
    }
    return true;
}

// ---------------------------------------------------------------------------
// PatternScanner
// ---------------------------------------------------------------------------
bool PatternScanner::cpu_supports_avx2() noexcept {
    static const bool supported = detect_avx2(); // immutable CPU capability, computed once
    return supported;
}

ScanBackend PatternScanner::resolve_backend(ScanBackend requested) noexcept {
    switch (requested) {
    case ScanBackend::Scalar: return ScanBackend::Scalar;
    case ScanBackend::Sse2: return ScanBackend::Sse2;
    case ScanBackend::Avx2:
    case ScanBackend::Auto: return cpu_supports_avx2() ? ScanBackend::Avx2 : ScanBackend::Sse2;
    }
    return ScanBackend::Sse2;
}

std::size_t PatternScanner::find_in_buffer(std::span<const uint8_t> haystack, const Pattern& pattern,
                                           std::size_t max_results, ScanBackend backend,
                                           std::vector<std::size_t>& out) {
    if (pattern.size() == 0 || haystack.size() < pattern.size()) {
        return 0;
    }
    switch (resolve_backend(backend)) {
    case ScanBackend::Scalar: return scan_scalar(haystack.data(), haystack.size(), pattern, max_results, out);
    case ScanBackend::Avx2: return scan_avx2(haystack.data(), haystack.size(), pattern, max_results, out);
    case ScanBackend::Sse2:
    case ScanBackend::Auto:
    default: return scan_sse2(haystack.data(), haystack.size(), pattern, max_results, out);
    }
}

// Fallback for a chunk whose single bulk read failed: enumerate the readable
// regions inside [chunk_base, chunk_base + read_len) and scan each contiguous
// run separately. Only matches starting before chunk_base + starts are kept
// (later starts belong to the next chunk). Returns true if anything was readable.
bool PatternScanner::scan_readable_subranges(Address chunk_base, std::size_t read_len, std::size_t starts,
                                             const Pattern& pattern, std::size_t max_results,
                                             std::vector<uint8_t>& buffer, std::vector<std::size_t>& offsets,
                                             std::vector<Address>& results) const {
    RegionFilter filter;
    filter.required_protect = static_cast<uint32_t>(MemoryProtect::Read);
    filter.include_image = true;
    filter.include_private = true;
    filter.include_mapped = true;
    filter.range_begin = chunk_base;
    filter.range_end = chunk_base + read_len;
    auto regions = accessor_.enumerate_regions(filter);
    if (!regions) {
        return false;
    }
    std::vector<MemoryRegion> runs;
    for (const MemoryRegion& r : regions.value()) {
        if (!runs.empty() && runs.back().end() == r.base) {
            runs.back().size += r.size;
        } else {
            runs.push_back(r);
        }
    }
    bool any = false;
    const Address start_limit = chunk_base + starts;
    for (const MemoryRegion& run : runs) {
        if (run.size < pattern.size() || run.base >= start_limit) {
            continue;
        }
        auto bytes = std::as_writable_bytes(std::span<uint8_t>(buffer.data(), run.size));
        if (auto rd = accessor_.read_bytes(run.base, bytes); !rd) {
            continue;
        }
        any = true;
        offsets.clear();
        find_in_buffer(std::span<const uint8_t>(buffer.data(), run.size), pattern, 0, ScanBackend::Auto, offsets);
        for (const std::size_t off : offsets) {
            const Address hit = run.base + off;
            if (hit >= start_limit) {
                break;
            }
            results.push_back(hit);
            if (max_results != 0 && results.size() >= max_results) {
                return true;
            }
        }
    }
    return any;
}

Result<std::vector<Address>> PatternScanner::scan_region(const MemoryRegion& region, const Pattern& pattern,
                                                         std::size_t max_results) const {
    std::vector<Address> results;
    const std::size_t len = pattern.size();
    if (len == 0) {
        return make_error(ErrorCode::InvalidArgument, "empty pattern");
    }
    if (region.size < len) {
        return results;
    }
    const std::size_t total_starts = region.size - len + 1;
    const std::size_t chunk_starts = std::min(kScanChunkBytes, total_starts);

    std::vector<uint8_t> buffer(chunk_starts + len - 1);
    std::vector<std::size_t> offsets;
    std::size_t start = 0;
    std::size_t readable_chunks = 0;
    std::size_t failed_chunks = 0;

    while (start < total_starts) {
        const std::size_t starts_here = std::min(chunk_starts, total_starts - start);
        const std::size_t read_len = starts_here + len - 1;
        auto bytes = std::as_writable_bytes(std::span<uint8_t>(buffer.data(), read_len));
        if (auto rd = accessor_.read_bytes(region.base + start, bytes); !rd) {
            // Part of this chunk is unreadable: scan its readable sub-ranges
            // individually so one bad page only loses the starts touching it.
            const bool any = scan_readable_subranges(region.base + start, read_len, starts_here, pattern,
                                                     max_results, buffer, offsets, results);
            if (any) ++readable_chunks; else ++failed_chunks;
            if (max_results != 0 && results.size() >= max_results) break;
            start += starts_here;
            continue;
        }
        ++readable_chunks;
        offsets.clear();
        const std::size_t remaining = max_results == 0 ? 0 : max_results - results.size();
        find_in_buffer(std::span<const uint8_t>(buffer.data(), read_len), pattern, remaining, ScanBackend::Auto, offsets);
        for (const std::size_t off : offsets) {
            results.push_back(region.base + start + off);
        }
        if (max_results != 0 && results.size() >= max_results) {
            break;
        }
        start += starts_here;
    }
    if (readable_chunks == 0 && failed_chunks != 0) {
        return make_error(ErrorCode::AccessDenied, "region is not readable");
    }
    return results;
}

Result<Address> PatternScanner::scan_module_first(std::string_view module_name, const Pattern& pattern) const {
    auto module = accessor_.get_module_region(module_name);
    if (!module) {
        return module.error();
    }
    RegionFilter filter;
    filter.required_protect = static_cast<uint32_t>(MemoryProtect::Read);
    filter.include_image = true;
    filter.include_private = true;
    filter.include_mapped = true;
    filter.range_begin = module.value().base;
    filter.range_end = module.value().end();
    auto regions = accessor_.enumerate_regions(filter);
    if (!regions) {
        return regions.error();
    }
    // Merge address-contiguous readable regions so a signature can straddle
    // section boundaries (e.g. .text -> .rdata).
    std::vector<MemoryRegion> merged;
    for (const MemoryRegion& r : regions.value()) {
        if (!merged.empty() && merged.back().end() == r.base) {
            merged.back().size += r.size;
            merged.back().protect_mask &= r.protect_mask;
        } else {
            merged.push_back(r);
        }
    }
    for (const MemoryRegion& r : merged) {
        auto hits = scan_region(r, pattern, 1);
        if (hits && !hits.value().empty()) {
            return hits.value().front();
        }
    }
    return make_error(ErrorCode::NotFound, "pattern not found in module");
}

Result<Address> PatternScanner::resolve_rip_relative(Address instruction_addr, std::size_t disp_offset,
                                                     std::size_t instruction_len) const {
    if (instruction_len == 0 || instruction_len > 15 || disp_offset > instruction_len ||
        instruction_len - disp_offset < sizeof(int32_t)) {
        return make_error(ErrorCode::InvalidArgument, "displacement must lie inside a 1..15 byte instruction");
    }
    auto disp = accessor_.read<int32_t>(instruction_addr + disp_offset);
    if (!disp) {
        return disp.error();
    }
    const Address next_ip = instruction_addr + instruction_len;
    return next_ip + static_cast<Address>(static_cast<std::intptr_t>(disp.value()));
}

} // namespace vespera::memory

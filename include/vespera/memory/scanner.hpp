#pragma once
// Vespera - IDA-style masked byte patterns and SIMD (AVX2 / SSE2) scanner.

#include "vespera/core/result.hpp"
#include "vespera/memory/accessor.hpp"
#include "vespera/memory/types.hpp"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

namespace vespera::memory {

// Pre-compiled IDA-style signature: "48 8B 05 ? ? ? ? 48 85 C0".
// Tokens are whitespace separated; "?" and "??" are single-byte wildcards.
class Pattern {
public:
    [[nodiscard]] static Result<Pattern> compile(std::string_view ida_pattern);

    [[nodiscard]] std::span<const uint8_t> bytes() const noexcept { return bytes_; }
    [[nodiscard]] std::span<const uint8_t> mask() const noexcept { return mask_; } // 0xFF=match, 0x00=wildcard
    [[nodiscard]] std::size_t anchor_index() const noexcept { return anchor_idx_; } // first non-wildcard byte (SIMD filter #1)
    [[nodiscard]] std::size_t tail_anchor_index() const noexcept { return tail_idx_; } // last non-wildcard byte (SIMD filter #2)
    [[nodiscard]] std::size_t size() const noexcept { return bytes_.size(); }

    // Scalar reference check: does `data` (at least size() bytes) match?
    [[nodiscard]] bool matches(const uint8_t* data) const noexcept;

private:
    std::vector<uint8_t> bytes_;
    std::vector<uint8_t> mask_;
    std::size_t anchor_idx_{0};
    std::size_t tail_idx_{0};
};

// Scan kernel selection. Auto picks AVX2 when the CPU + OS support it, else SSE2.
enum class ScanBackend : uint8_t { Auto, Scalar, Sse2, Avx2 };

class PatternScanner {
public:
    explicit PatternScanner(const IMemoryAccessor& accessor) : accessor_(accessor) {}

    // Scans a region with the fastest available kernel. The region is read through
    // the accessor in overlapping chunks, so it works in-process and cross-process.
    // Unreadable pages are skipped (only matches touching them are lost).
    // Results are ascending addresses of match starts.
    // max_results == 0 means "no limit".
    [[nodiscard]] Result<std::vector<Address>> scan_region(
        const MemoryRegion& region, const Pattern& pattern, std::size_t max_results = 64) const;

    // First match inside the module image (adjacent readable regions are merged
    // so a signature may straddle section boundaries).
    [[nodiscard]] Result<Address> scan_module_first(
        std::string_view module_name, const Pattern& pattern) const;

    // For RIP-relative instructions (e.g. mov rax, [rip+disp32]) returns
    // instruction_addr + instruction_len + disp32.
    [[nodiscard]] Result<Address> resolve_rip_relative(
        Address instruction_addr, std::size_t disp_offset, std::size_t instruction_len) const;

    // ---- Vespera extensions (pure in-buffer kernels; used for kernel parity tests) ----
    // Appends match offsets (ascending) in `haystack` to `out`, stopping after
    // `max_results` matches have been appended by this call (0 = no limit).
    // Returns the number appended.
    // Requesting an unsupported kernel (Avx2 on a CPU without AVX2) falls back to SSE2.
    static std::size_t find_in_buffer(std::span<const uint8_t> haystack, const Pattern& pattern,
                                      std::size_t max_results, ScanBackend backend,
                                      std::vector<std::size_t>& out);

    [[nodiscard]] static bool cpu_supports_avx2() noexcept;
    [[nodiscard]] static ScanBackend resolve_backend(ScanBackend requested) noexcept;

private:
    bool scan_readable_subranges(Address chunk_base, std::size_t read_len, std::size_t starts, const Pattern& pattern,
                                 std::size_t max_results, std::vector<uint8_t>& buffer,
                                 std::vector<std::size_t>& offsets, std::vector<Address>& results) const;

    const IMemoryAccessor& accessor_;
};

} // namespace vespera::memory

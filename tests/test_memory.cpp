// Vespera M1 - core + memory acceptance tests.
//
// Covers: Result<T>, SpscQueue (incl. 2-thread stress), Pattern compile,
// AVX2 / SSE2 / scalar kernel parity, PatternScanner (region, module, RIP),
// Local/External accessors (incl. invalid / protected pages), 4-level
// PointerChain (happy path + null / invalid intermediates), MemoryWatcher.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <intrin.h>

#include <catch2/catch_test_macros.hpp>

#include "vespera/core/log.hpp"
#include "vespera/core/result.hpp"
#include "vespera/core/spsc_queue.hpp"
#include "vespera/memory/accessor.hpp"
#include "vespera/memory/pointer_chain.hpp"
#include "vespera/memory/probe_set.hpp"
#include "vespera/memory/scanner.hpp"
#include "vespera/memory/watcher.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cctype>
#include <limits>
#include <stdexcept>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <new>
#include <random>
#include <string>
#include <thread>
#include <vector>

using namespace vespera;
using namespace vespera::memory;

// ---------------------------------------------------------------------------
// Allocation counter (used to prove MemoryWatcher::poll / PointerChain::resolve
// do not allocate on the hot path). Only counts while tracking is enabled on
// the current thread.
// ---------------------------------------------------------------------------
namespace {
thread_local bool t_track_allocs = false;
std::atomic<std::size_t> g_tracked_allocs{0};

struct AllocTracker {
    AllocTracker() {
        g_tracked_allocs.store(0);
        t_track_allocs = true;
    }
    ~AllocTracker() { t_track_allocs = false; }
    [[nodiscard]] std::size_t count() const { return g_tracked_allocs.load(); }
};
} // namespace

void* operator new(std::size_t size) {
    if (t_track_allocs) {
        g_tracked_allocs.fetch_add(1);
    }
    if (void* p = std::malloc(size == 0 ? 1 : size)) {
        return p;
    }
    throw std::bad_alloc();
}
void* operator new[](std::size_t size) { return ::operator new(size); }
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }

namespace {

// RAII VirtualAlloc block for protection-sensitive tests.
struct VirtualBlock {
    void* base{nullptr};
    std::size_t size{0};
    VirtualBlock(std::size_t bytes, DWORD protect) : size(bytes) {
        base = ::VirtualAlloc(nullptr, bytes, MEM_RESERVE | MEM_COMMIT, protect);
        REQUIRE(base != nullptr);
    }
    ~VirtualBlock() {
        if (base != nullptr) ::VirtualFree(base, 0, MEM_RELEASE);
    }
    VirtualBlock(const VirtualBlock&) = delete;
    VirtualBlock& operator=(const VirtualBlock&) = delete;
    [[nodiscard]] Address addr(std::size_t off = 0) const { return reinterpret_cast<Address>(base) + off; }
    [[nodiscard]] uint8_t* bytes() const { return static_cast<uint8_t*>(base); }
};

std::size_t page_size() {
    SYSTEM_INFO si{};
    ::GetSystemInfo(&si);
    return si.dwPageSize;
}

// Distinctive signature that lives in the test executable's read-only data.
extern "C" const uint8_t g_vespera_module_signature[24] = {
    0x56, 0x45, 0x53, 0x50, 0xC3, 0x9F, 0x13, 0x37, 0xDE, 0xAD, 0xBE, 0xEF,
    0x42, 0x24, 0x99, 0x11, 0x7E, 0x57, 0x5C, 0xA1, 0x0F, 0xF1, 0xCE, 0xD0};

} // namespace

// ===========================================================================
// Result<T>
// ===========================================================================
TEST_CASE("Result<T> carries value or error", "[core][result]") {
    Result<int> ok = 42;
    REQUIRE(ok.has_value());
    REQUIRE(static_cast<bool>(ok));
    REQUIRE(ok.value() == 42);
    REQUIRE(*ok == 42);
    REQUIRE(ok.code() == ErrorCode::Ok);

    Result<int> bad = make_error(ErrorCode::NotFound, "nope");
    REQUIRE_FALSE(bad.has_value());
    REQUIRE(bad.error().code == ErrorCode::NotFound);
    REQUIRE(bad.error().message == "nope");
    REQUIRE(bad.value_or(7) == 7);

    Result<void> v;
    REQUIRE(v.has_value());
    Result<void> verr = make_error(ErrorCode::Timeout, "t");
    REQUIRE_FALSE(verr);
    REQUIRE(verr.code() == ErrorCode::Timeout);

    Result<std::unique_ptr<int>> moved = std::make_unique<int>(5);
    std::unique_ptr<int> taken = std::move(moved).value();
    REQUIRE(*taken == 5);
    REQUIRE(to_string(ErrorCode::AccessDenied) == "AccessDenied");
}

// ===========================================================================
// SpscQueue
// ===========================================================================
TEST_CASE("SpscQueue single-thread semantics", "[core][spsc]") {
    SpscQueue<int> q(5);
    REQUIRE(q.capacity() == 8);
    REQUIRE(q.empty_approx());
    REQUIRE_FALSE(q.try_pop().has_value());

    for (int i = 0; i < 8; ++i) {
        REQUIRE(q.try_push(i));
    }
    REQUIRE_FALSE(q.try_push(99)); // full: whole capacity usable
    REQUIRE(q.size_approx() == 8);

    for (int i = 0; i < 8; ++i) {
        int out = -1;
        REQUIRE(q.try_pop(out));
        REQUIRE(out == i);
    }
    REQUIRE_FALSE(q.try_pop().has_value());

    // wrap-around many times
    for (int round = 0; round < 1000; ++round) {
        REQUIRE(q.try_push(round));
        REQUIRE(q.try_push(round + 1));
        REQUIRE(q.try_pop().value() == round);
        REQUIRE(*q.front() == round + 1);
        q.pop();
    }
}

TEST_CASE("SpscQueue destroys unconsumed non-trivial elements", "[core][spsc]") {
    auto tracker = std::make_shared<int>(0);
    {
        SpscQueue<std::shared_ptr<int>> q(4);
        REQUIRE(q.try_push(tracker));
        REQUIRE(q.try_push(tracker));
        REQUIRE(q.try_emplace(tracker));
        REQUIRE(tracker.use_count() == 4);
        auto popped = q.try_pop();
        REQUIRE(popped.has_value());
        REQUIRE(tracker.use_count() == 4); // one moved out into `popped`
    }
    REQUIRE(tracker.use_count() == 1); // remaining two destroyed with the queue
}

TEST_CASE("SpscQueue layout keeps producer/consumer indices on separate cache lines", "[core][spsc]") {
    REQUIRE(alignof(SpscQueue<int>) >= kCacheLineSize);
    REQUIRE(sizeof(SpscQueue<int>) >= 3 * kCacheLineSize);
}

TEST_CASE("SpscQueue two-thread stress preserves order with no loss", "[core][spsc][stress]") {
    constexpr uint64_t kCount = 2'000'000;
    SpscQueue<uint64_t> q(1024);
    std::atomic<bool> start{false};

    std::thread producer([&] {
        while (!start.load(std::memory_order_acquire)) {
        }
        for (uint64_t i = 0; i < kCount; ++i) {
            while (!q.try_push(i)) {
                std::this_thread::yield();
            }
        }
    });

    uint64_t expected = 0;
    uint64_t checksum = 0;
    bool in_order = true;
    std::thread consumer([&] {
        while (!start.load(std::memory_order_acquire)) {
        }
        while (expected < kCount) {
            uint64_t v = 0;
            if (q.try_pop(v)) {
                if (v != expected) {
                    in_order = false;
                }
                checksum += v;
                ++expected;
            } else {
                std::this_thread::yield();
            }
        }
    });

    start.store(true, std::memory_order_release);
    producer.join();
    consumer.join();

    REQUIRE(in_order);
    REQUIRE(expected == kCount);
    REQUIRE(checksum == kCount * (kCount - 1) / 2);
    REQUIRE(q.empty_approx());
}

TEST_CASE("SpscQueue two-thread stress with heap-owning payloads", "[core][spsc][stress]") {
    constexpr int kCount = 200'000;
    SpscQueue<std::string> q(64);
    std::thread producer([&] {
        for (int i = 0; i < kCount; ++i) {
            std::string s = "payload-" + std::to_string(i) + std::string(static_cast<std::size_t>(i % 40), 'x');
            while (!q.try_push(std::move(s))) {
                std::this_thread::yield();
            }
        }
    });
    int received = 0;
    bool ok = true;
    while (received < kCount) {
        if (auto s = q.try_pop()) {
            const std::string want = "payload-" + std::to_string(received) + std::string(static_cast<std::size_t>(received % 40), 'x');
            ok = ok && (*s == want);
            ++received;
        } else {
            std::this_thread::yield();
        }
    }
    producer.join();
    REQUIRE(ok);
    REQUIRE(received == kCount);
}

// ===========================================================================
// Logger (no global registry)
// ===========================================================================
TEST_CASE("Logger writes to an explicit file sink without global state", "[core][log]") {
    const auto path = std::filesystem::temp_directory_path() / "vespera_test_log.txt";
    std::error_code ec;
    std::filesystem::remove(path, ec);
    {
        LogConfig cfg;
        cfg.name = "test";
        cfg.file_path = path;
        cfg.async = true;
        cfg.level = LogLevel::Debug;
        auto logger = Logger::create(cfg);
        REQUIRE(logger.has_value());
        logger.value().info("hello {}", 42);
        logger.value().debug("dbg {}", "x");
        logger.value().flush();
    }
    std::ifstream in(path);
    std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    in.close();
    REQUIRE(content.find("hello 42") != std::string::npos);
    REQUIRE(content.find("dbg x") != std::string::npos);
    REQUIRE(spdlog::get("test") == nullptr); // not registered globally
    std::filesystem::remove(path, ec);

    Logger null_logger;
    REQUIRE_FALSE(null_logger.enabled());
    null_logger.info("discarded {}", 1); // must be a harmless no-op
}

// ===========================================================================
// Pattern
// ===========================================================================
TEST_CASE("Pattern::compile parses IDA syntax with ? and ?? wildcards", "[memory][pattern]") {
    auto p = Pattern::compile("48 8B 05 ? ?? ? ? 48 85 c0");
    REQUIRE(p.has_value());
    const Pattern& pat = p.value();
    REQUIRE(pat.size() == 10);
    const std::array<uint8_t, 10> bytes{0x48, 0x8B, 0x05, 0, 0, 0, 0, 0x48, 0x85, 0xC0};
    const std::array<uint8_t, 10> mask{0xFF, 0xFF, 0xFF, 0, 0, 0, 0, 0xFF, 0xFF, 0xFF};
    REQUIRE(std::equal(pat.bytes().begin(), pat.bytes().end(), bytes.begin()));
    REQUIRE(std::equal(pat.mask().begin(), pat.mask().end(), mask.begin()));
    REQUIRE(pat.anchor_index() == 0);
    REQUIRE(pat.tail_anchor_index() == 9);

    auto leading = Pattern::compile("  ?? ? AB\t?\n");
    REQUIRE(leading.has_value());
    REQUIRE(leading.value().size() == 4);
    REQUIRE(leading.value().anchor_index() == 2);
    REQUIRE(leading.value().tail_anchor_index() == 2);

    REQUIRE(Pattern::compile("").code() == ErrorCode::InvalidArgument);
    REQUIRE(Pattern::compile("   ").code() == ErrorCode::InvalidArgument);
    REQUIRE(Pattern::compile("? ?? ?").code() == ErrorCode::InvalidArgument);
    REQUIRE(Pattern::compile("4G").code() == ErrorCode::InvalidArgument);
    REQUIRE(Pattern::compile("488B").code() == ErrorCode::InvalidArgument);
    REQUIRE(Pattern::compile("4 8").code() == ErrorCode::InvalidArgument);
    REQUIRE(Pattern::compile("???").code() == ErrorCode::InvalidArgument);
}

namespace {

std::vector<std::size_t> run_kernel(std::span<const uint8_t> hay, const Pattern& pat, ScanBackend b, std::size_t limit = 0) {
    std::vector<std::size_t> out;
    PatternScanner::find_in_buffer(hay, pat, limit, b, out);
    return out;
}

std::vector<std::size_t> brute_force(std::span<const uint8_t> hay, const Pattern& pat) {
    std::vector<std::size_t> out;
    if (hay.size() < pat.size()) return out;
    for (std::size_t p = 0; p + pat.size() <= hay.size(); ++p) {
        bool m = true;
        for (std::size_t k = 0; k < pat.size(); ++k) {
            if (pat.mask()[k] != 0 && hay[p + k] != pat.bytes()[k]) {
                m = false;
                break;
            }
        }
        if (m) out.push_back(p);
    }
    return out;
}

std::string random_pattern(std::mt19937& rng, std::size_t len, double wildcard_ratio, const uint8_t* source) {
    std::uniform_real_distribution<double> coin(0.0, 1.0);
    static constexpr char hexd[] = "0123456789ABCDEF";
    std::string s;
    bool any_fixed = false;
    for (std::size_t i = 0; i < len; ++i) {
        const bool wild = coin(rng) < wildcard_ratio && !(i + 1 == len && !any_fixed);
        if (!s.empty()) s += ' ';
        if (wild) {
            s += (coin(rng) < 0.5) ? "?" : "??";
        } else {
            any_fixed = true;
            const uint8_t b = source[i];
            s += hexd[b >> 4];
            s += hexd[b & 0xF];
        }
    }
    return s;
}

} // namespace

TEST_CASE("AVX2, SSE2 and scalar kernels produce identical results", "[memory][scanner][simd]") {
    INFO("CPU AVX2 support: " << PatternScanner::cpu_supports_avx2());
    if (!PatternScanner::cpu_supports_avx2()) {
        WARN("CPU lacks AVX2: the Avx2 request falls back to SSE2; parity is still checked");
    }
    std::mt19937 rng(0xC0FFEEu);
    std::uniform_int_distribution<int> byte_dist(0, 255);
    std::uniform_int_distribution<int> small_alpha(0, 3); // low-entropy data -> many anchor hits

    std::size_t comparisons = 0;
    std::size_t total_matches = 0;
    const std::array<std::size_t, 14> sizes{0, 1, 2, 7, 15, 16, 17, 31, 32, 33, 63, 64, 65, 4099};
    for (int alphabet = 0; alphabet < 2; ++alphabet) {
        for (std::size_t hay_size : sizes) {
            for (int trial = 0; trial < 24; ++trial) {
                std::vector<uint8_t> hay(hay_size);
                for (auto& b : hay) {
                    b = static_cast<uint8_t>(alphabet == 0 ? small_alpha(rng) : byte_dist(rng));
                }
                const std::size_t plen = 1 + static_cast<std::size_t>(trial % 12);
                std::vector<uint8_t> src(plen);
                // Sample the pattern from the haystack when possible so matches exist,
                // including at offset 0 and at the very last valid start.
                if (hay_size >= plen) {
                    std::size_t at = 0;
                    if (trial % 3 == 1) at = hay_size - plen;
                    else if (trial % 3 == 2) at = static_cast<std::size_t>(rng() % (hay_size - plen + 1));
                    std::copy_n(hay.begin() + static_cast<std::ptrdiff_t>(at), plen, src.begin());
                } else {
                    for (auto& b : src) b = static_cast<uint8_t>(byte_dist(rng));
                }
                auto pat = Pattern::compile(random_pattern(rng, plen, 0.35, src.data()));
                REQUIRE(pat.has_value());

                const auto expect = brute_force(hay, pat.value());
                const auto scalar = run_kernel(hay, pat.value(), ScanBackend::Scalar);
                const auto sse2 = run_kernel(hay, pat.value(), ScanBackend::Sse2);
                const auto avx2 = run_kernel(hay, pat.value(), ScanBackend::Avx2);
                const auto autob = run_kernel(hay, pat.value(), ScanBackend::Auto);
                REQUIRE(scalar == expect);
                REQUIRE(sse2 == expect);
                REQUIRE(avx2 == expect);
                REQUIRE(autob == expect);

                // max_results truncation must agree too.
                const std::size_t lim = 1 + static_cast<std::size_t>(trial % 3);
                const auto s_lim = run_kernel(hay, pat.value(), ScanBackend::Scalar, lim);
                REQUIRE(run_kernel(hay, pat.value(), ScanBackend::Sse2, lim) == s_lim);
                REQUIRE(run_kernel(hay, pat.value(), ScanBackend::Avx2, lim) == s_lim);
                REQUIRE(s_lim.size() == std::min(lim, expect.size()));
                ++comparisons;
                total_matches += expect.size();
            }
        }
    }
    REQUIRE(comparisons > 600);
    REQUIRE(total_matches > 1000); // the corpus really exercises the match path
}

TEST_CASE("Kernels agree on a large buffer with planted signatures", "[memory][scanner][simd]") {
    std::mt19937 rng(1234);
    std::vector<uint8_t> hay(3 * 1024 * 1024 + 77);
    for (auto& b : hay) b = static_cast<uint8_t>(rng() & 0xFF);
    const std::array<uint8_t, 10> sig{0x48, 0x8B, 0x05, 0x11, 0x22, 0x33, 0x44, 0x48, 0x85, 0xC0};
    const std::array<std::size_t, 6> plants{0, 33, 77, 1024 * 1024 - 3, 2 * 1024 * 1024 + 5, hay.size() - sig.size()};
    for (auto off : plants) std::copy(sig.begin(), sig.end(), hay.begin() + static_cast<std::ptrdiff_t>(off));
    auto pat = Pattern::compile("48 8B 05 ? ? ? ? 48 85 C0");
    REQUIRE(pat.has_value());
    const auto scalar = run_kernel(hay, pat.value(), ScanBackend::Scalar);
    REQUIRE(scalar.size() >= plants.size());
    for (auto off : plants) REQUIRE(std::find(scalar.begin(), scalar.end(), off) != scalar.end());
    REQUIRE(run_kernel(hay, pat.value(), ScanBackend::Sse2) == scalar);
    REQUIRE(run_kernel(hay, pat.value(), ScanBackend::Avx2) == scalar);
}

TEST_CASE("Overlapping matches are all reported", "[memory][scanner]") {
    std::vector<uint8_t> hay(100, 0xAA);
    auto pat = Pattern::compile("AA ? AA");
    REQUIRE(pat.has_value());
    for (auto b : {ScanBackend::Scalar, ScanBackend::Sse2, ScanBackend::Avx2}) {
        const auto r = run_kernel(hay, pat.value(), b);
        REQUIRE(r.size() == 98);
        REQUIRE(r.front() == 0);
        REQUIRE(r.back() == 97);
    }
}

// ===========================================================================
// PatternScanner over real memory
// ===========================================================================
TEST_CASE("PatternScanner::scan_region finds signatures across chunk boundaries", "[memory][scanner]") {
    const std::size_t size = 3 * 1024 * 1024;
    VirtualBlock block(size, PAGE_READWRITE);
    std::memset(block.base, 0x90, size);
    const std::array<uint8_t, 8> sig{0xE8, 0x12, 0x34, 0x56, 0x78, 0xCC, 0x0F, 0x1F};
    // 1 MiB - 3 straddles the scanner's internal 1 MiB chunk boundary.
    const std::array<std::size_t, 5> plants{0, 4096, 1024 * 1024 - 3, 2 * 1024 * 1024 + 17, size - sig.size()};
    for (auto off : plants) std::memcpy(block.bytes() + off, sig.data(), sig.size());

    LocalMemoryAccessor local;
    PatternScanner scanner(local);
    auto pat = Pattern::compile("E8 ? ? ? ? CC 0F 1F");
    REQUIRE(pat.has_value());
    const MemoryRegion region{block.addr(), size, static_cast<uint32_t>(MemoryProtect::Read | MemoryProtect::Write), true};

    auto all = scanner.scan_region(region, pat.value(), 0);
    REQUIRE(all.has_value());
    REQUIRE(all.value().size() == plants.size());
    for (std::size_t i = 0; i < plants.size(); ++i) {
        REQUIRE(all.value()[i] == block.addr(plants[i]));
    }

    auto first_two = scanner.scan_region(region, pat.value(), 2);
    REQUIRE(first_two.has_value());
    REQUIRE(first_two.value().size() == 2);
    REQUIRE(first_two.value()[1] == block.addr(4096));

    // Cross-process path produces the same result.
    auto ext = ExternalMemoryAccessor::open(::GetCurrentProcessId());
    REQUIRE(ext.has_value());
    PatternScanner ext_scanner(ext.value());
    auto ext_all = ext_scanner.scan_region(region, pat.value(), 0);
    REQUIRE(ext_all.has_value());
    REQUIRE(ext_all.value() == all.value());
}

TEST_CASE("PatternScanner::scan_region on an unreadable region fails safely", "[memory][scanner]") {
    VirtualBlock block(page_size(), PAGE_NOACCESS);
    LocalMemoryAccessor local;
    PatternScanner scanner(local);
    auto pat = Pattern::compile("00 00");
    REQUIRE(pat.has_value());
    auto r = scanner.scan_region(MemoryRegion{block.addr(), block.size, 0, true}, pat.value());
    REQUIRE_FALSE(r.has_value());
    REQUIRE(r.code() == ErrorCode::AccessDenied);
}

TEST_CASE("PatternScanner::scan_module_first locates data in the main module", "[memory][scanner]") {
    LocalMemoryAccessor local;
    PatternScanner scanner(local);
    auto pat = Pattern::compile("56 45 53 50 C3 9F ? ? DE AD BE EF 42 24 ?? 11 7E 57 5C A1");
    REQUIRE(pat.has_value());
    auto hit = scanner.scan_module_first("", pat.value());
    REQUIRE(hit.has_value());
    REQUIRE(hit.value() == reinterpret_cast<Address>(&g_vespera_module_signature[0]));

    auto miss = Pattern::compile("56 45 53 50 C3 9F 13 37 DE AD BE EF 42 24 99 11 7E 57 5C A1 0F F1 CE D1");
    REQUIRE(miss.has_value());
    REQUIRE(scanner.scan_module_first("", miss.value()).code() == ErrorCode::NotFound);
    REQUIRE(scanner.scan_module_first("definitely_not_loaded_vespera.dll", pat.value()).code() == ErrorCode::NotFound);
}

TEST_CASE("PatternScanner::resolve_rip_relative computes absolute targets", "[memory][scanner]") {
    LocalMemoryAccessor local;
    PatternScanner scanner(local);
    VirtualBlock block(page_size(), PAGE_READWRITE);

    // mov rax, [rip+disp32] = 48 8B 05 <disp32>, 7 bytes long, at offset 0x100.
    const std::size_t insn_off = 0x100;
    const Address insn = block.addr(insn_off);
    const Address target_fwd = block.addr(0x800);
    const int32_t disp_fwd = static_cast<int32_t>(static_cast<std::intptr_t>(target_fwd) - static_cast<std::intptr_t>(insn + 7));
    const uint8_t prefix[3] = {0x48, 0x8B, 0x05};
    std::memcpy(block.bytes() + insn_off, prefix, 3);
    std::memcpy(block.bytes() + insn_off + 3, &disp_fwd, 4);
    auto fwd = scanner.resolve_rip_relative(insn, 3, 7);
    REQUIRE(fwd.has_value());
    REQUIRE(fwd.value() == target_fwd);

    // Negative displacement (lea rcx, [rip-0x40]) = 48 8D 0D <disp32>
    const int32_t disp_back = -0x40;
    std::memcpy(block.bytes() + insn_off + 3, &disp_back, 4);
    auto back = scanner.resolve_rip_relative(insn, 3, 7);
    REQUIRE(back.has_value());
    REQUIRE(back.value() == insn + 7 - 0x40);

    // Scan + resolve end-to-end.
    std::memcpy(block.bytes() + insn_off + 3, &disp_fwd, 4);
    auto pat = Pattern::compile("48 8B 05 ? ? ? ?");
    REQUIRE(pat.has_value());
    auto hits = scanner.scan_region(MemoryRegion{block.addr(), block.size, 3, true}, pat.value(), 1);
    REQUIRE(hits.has_value());
    REQUIRE(hits.value().size() == 1);
    auto resolved = scanner.resolve_rip_relative(hits.value()[0], 3, 7);
    REQUIRE(resolved.has_value());
    REQUIRE(resolved.value() == target_fwd);

    REQUIRE(scanner.resolve_rip_relative(insn, 4, 7).code() == ErrorCode::InvalidArgument);
    REQUIRE(scanner.resolve_rip_relative(insn, 0, 0).code() == ErrorCode::InvalidArgument);
    REQUIRE(scanner.resolve_rip_relative(insn, 3, 16).code() == ErrorCode::InvalidArgument);
    REQUIRE(scanner.resolve_rip_relative(0, 3, 7).code() == ErrorCode::NullPointerDereference);
}

// ===========================================================================
// Accessors
// ===========================================================================
TEST_CASE("LocalMemoryAccessor reads and writes valid memory", "[memory][accessor]") {
    LocalMemoryAccessor local;
    struct Pod {
        int a;
        float b;
        uint64_t c;
    } pod{1, 2.5f, 0x1122334455667788ull};
    auto r = local.read<Pod>(reinterpret_cast<Address>(&pod));
    REQUIRE(r.has_value());
    REQUIRE(r.value().a == 1);
    REQUIRE(r.value().c == 0x1122334455667788ull);

    REQUIRE(local.write<int>(reinterpret_cast<Address>(&pod.a), 99).has_value());
    REQUIRE(pod.a == 99);

    REQUIRE(local.read_bytes(0x12345, std::span<std::byte>{}).has_value()); // empty span: no-op
}

TEST_CASE("LocalMemoryAccessor rejects invalid addresses without crashing", "[memory][accessor]") {
    LocalMemoryAccessor local;
    const std::size_t pg = page_size();

    SECTION("null and null-page addresses") {
        REQUIRE(local.read<int>(0).code() == ErrorCode::NullPointerDereference);
        REQUIRE(local.read<int>(0x10).code() == ErrorCode::NullPointerDereference);
        REQUIRE(local.write<int>(0x8, 1).code() == ErrorCode::NullPointerDereference);
    }
    SECTION("freed memory") {
        void* p = ::VirtualAlloc(nullptr, pg, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        REQUIRE(p != nullptr);
        ::VirtualFree(p, 0, MEM_RELEASE);
        REQUIRE(local.read<int>(reinterpret_cast<Address>(p)).code() == ErrorCode::AccessDenied);
        REQUIRE(local.write<int>(reinterpret_cast<Address>(p), 1).code() == ErrorCode::AccessDenied);
    }
    SECTION("PAGE_NOACCESS") {
        VirtualBlock block(pg, PAGE_NOACCESS);
        REQUIRE(local.read<int>(block.addr()).code() == ErrorCode::AccessDenied);
    }
    SECTION("guard page is refused without consuming the guard") {
        VirtualBlock block(pg, PAGE_READWRITE | PAGE_GUARD);
        REQUIRE(local.read<int>(block.addr()).code() == ErrorCode::AccessDenied);
        MEMORY_BASIC_INFORMATION mbi{};
        REQUIRE(::VirtualQuery(block.base, &mbi, sizeof(mbi)) != 0);
        REQUIRE((mbi.Protect & PAGE_GUARD) != 0);
    }
    SECTION("read-only page refuses writes and keeps contents") {
        VirtualBlock block(pg, PAGE_READWRITE);
        *reinterpret_cast<int*>(block.base) = 1234;
        DWORD old = 0;
        REQUIRE(::VirtualProtect(block.base, pg, PAGE_READONLY, &old));
        REQUIRE(local.write<int>(block.addr(), 1).code() == ErrorCode::AccessDenied);
        REQUIRE(local.read<int>(block.addr()).value() == 1234);
    }
    SECTION("range spanning into an inaccessible page") {
        VirtualBlock block(2 * pg, PAGE_READWRITE);
        DWORD old = 0;
        REQUIRE(::VirtualProtect(block.bytes() + pg, pg, PAGE_NOACCESS, &old));
        REQUIRE(local.read<int>(block.addr(pg - 4)).has_value());
        REQUIRE(local.read<uint64_t>(block.addr(pg - 4)).code() == ErrorCode::AccessDenied);
    }
    SECTION("non-canonical / kernel addresses") {
        REQUIRE(local.read<int>(0xFFFF800000000000ull).code() == ErrorCode::OutOfBounds);
        REQUIRE(local.read<int>(0x0000800000000000ull).code() == ErrorCode::OutOfBounds);
    }
}

TEST_CASE("LocalMemoryAccessor caches read validation without losing crash safety", "[memory][accessor][cache]") {
    LocalMemoryAccessor local;
    const std::size_t pg = page_size();

    SECTION("repeated reads of one region hit the cache") {
        VirtualBlock block(2 * pg, PAGE_READWRITE);
        *reinterpret_cast<int*>(block.base) = 7;
        REQUIRE(local.read<int>(block.addr()).value() == 7);
        const uint64_t misses = local.read_cache_misses();
        for (int i = 0; i < 100; ++i) {
            REQUIRE(local.read<int>(block.addr(static_cast<std::size_t>(i) * 16)).value() ==
                    (i == 0 ? 7 : 0));
        }
        REQUIRE(local.read<uint64_t>(block.addr(pg - 4)).has_value()); // spans both pages, same region
        REQUIRE(local.read_cache_misses() == misses);
        REQUIRE(local.read_cache_hits() >= 101);
    }
    SECTION("freed after caching -> AccessDenied, span evicted") {
        void* p = ::VirtualAlloc(nullptr, pg, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        REQUIRE(p != nullptr);
        const auto a = reinterpret_cast<Address>(p);
        REQUIRE(local.read<int>(a).has_value());
        ::VirtualFree(p, 0, MEM_RELEASE);
        REQUIRE(local.read<int>(a).code() == ErrorCode::AccessDenied); // stale hit, SEH fallback
        const uint64_t misses = local.read_cache_misses();
        REQUIRE(local.read<int>(a).code() == ErrorCode::AccessDenied); // re-validated
        REQUIRE(local.read_cache_misses() == misses + 1);
    }
    SECTION("re-protected to PAGE_NOACCESS after caching") {
        VirtualBlock block(pg, PAGE_READWRITE);
        REQUIRE(local.read<int>(block.addr()).has_value());
        DWORD old = 0;
        REQUIRE(::VirtualProtect(block.base, pg, PAGE_NOACCESS, &old));
        REQUIRE(local.read<int>(block.addr()).code() == ErrorCode::AccessDenied);
        REQUIRE(local.read<int>(block.addr()).code() == ErrorCode::AccessDenied);
    }
    SECTION("re-protected to PAGE_GUARD after caching keeps the guard armed") {
        VirtualBlock block(pg, PAGE_READWRITE);
        REQUIRE(local.read<int>(block.addr()).has_value());
        DWORD old = 0;
        REQUIRE(::VirtualProtect(block.base, pg, PAGE_READWRITE | PAGE_GUARD, &old));
        REQUIRE(local.read<int>(block.addr()).code() == ErrorCode::AccessDenied); // stale: guard fires, re-armed
        MEMORY_BASIC_INFORMATION mbi{};
        REQUIRE(::VirtualQuery(block.base, &mbi, sizeof(mbi)) != 0);
        REQUIRE((mbi.Protect & PAGE_GUARD) != 0);
        REQUIRE(local.read<int>(block.addr()).code() == ErrorCode::AccessDenied); // VirtualQuery refusal
        REQUIRE(::VirtualQuery(block.base, &mbi, sizeof(mbi)) != 0);
        REQUIRE((mbi.Protect & PAGE_GUARD) != 0);
    }
    SECTION("clear_read_cache forces VirtualQuery-exact refusal") {
        VirtualBlock block(pg, PAGE_READWRITE);
        REQUIRE(local.read<int>(block.addr()).has_value());
        local.clear_read_cache();
        DWORD old = 0;
        REQUIRE(::VirtualProtect(block.base, pg, PAGE_READWRITE | PAGE_GUARD, &old));
        REQUIRE(local.read<int>(block.addr()).code() == ErrorCode::AccessDenied);
        MEMORY_BASIC_INFORMATION mbi{};
        REQUIRE(::VirtualQuery(block.base, &mbi, sizeof(mbi)) != 0);
        REQUIRE((mbi.Protect & PAGE_GUARD) != 0);
    }
    SECTION("cached reads never make writes skip validation") {
        VirtualBlock block(pg, PAGE_READWRITE);
        *reinterpret_cast<int*>(block.base) = 55;
        REQUIRE(local.read<int>(block.addr()).value() == 55);
        DWORD old = 0;
        REQUIRE(::VirtualProtect(block.base, pg, PAGE_READONLY, &old));
        REQUIRE(local.write<int>(block.addr(), 1).code() == ErrorCode::AccessDenied);
        REQUIRE(local.read<int>(block.addr()).value() == 55);
    }
    SECTION("cache holds more spans than slots without losing correctness") {
        std::vector<std::unique_ptr<VirtualBlock>> blocks;
        for (std::size_t i = 0; i < LocalMemoryAccessor::kReadCacheSize * 2; ++i) {
            blocks.push_back(std::make_unique<VirtualBlock>(pg, PAGE_READWRITE));
            *reinterpret_cast<std::size_t*>(blocks.back()->base) = i;
        }
        for (int round = 0; round < 3; ++round) {
            for (std::size_t i = 0; i < blocks.size(); ++i) {
                REQUIRE(local.read<std::size_t>(blocks[i]->addr()).value() == i);
            }
        }
    }
    SECTION("copies start with an empty cache") {
        VirtualBlock block(pg, PAGE_READWRITE);
        REQUIRE(local.read<int>(block.addr()).has_value());
        LocalMemoryAccessor copy = local;
        DWORD old = 0;
        REQUIRE(::VirtualProtect(block.base, pg, PAGE_READWRITE | PAGE_GUARD, &old));
        REQUIRE(copy.read<int>(block.addr()).code() == ErrorCode::AccessDenied);
        REQUIRE(copy.read_cache_hits() == 0);
    }
}

TEST_CASE("LocalMemoryAccessor module and region queries", "[memory][accessor]") {
    LocalMemoryAccessor local;
    auto main_base = local.get_module_base("");
    REQUIRE(main_base.has_value());
    REQUIRE(main_base.value() == reinterpret_cast<Address>(::GetModuleHandleW(nullptr)));

    auto k32 = local.get_module_base("KERNEL32.dll");
    REQUIRE(k32.has_value());
    REQUIRE(k32.value() == reinterpret_cast<Address>(::GetModuleHandleW(L"kernel32.dll")));
    REQUIRE(local.get_module_base("kernel32").value() == k32.value());
    REQUIRE(local.get_module_base("no_such_module_vespera.dll").code() == ErrorCode::NotFound);

    auto mod = local.get_module_region("");
    REQUIRE(mod.has_value());
    REQUIRE(mod.value().contains(reinterpret_cast<Address>(&g_vespera_module_signature[0])));

    VirtualBlock rw(64 * 1024, PAGE_READWRITE);
    VirtualBlock rx(page_size(), PAGE_EXECUTE_READ);

    RegionFilter writable;
    writable.required_protect = MemoryProtect::Read | MemoryProtect::Write;
    auto regions = local.enumerate_regions(writable);
    REQUIRE(regions.has_value());
    const auto has = [](const std::vector<MemoryRegion>& v, Address a) {
        return std::any_of(v.begin(), v.end(), [a](const MemoryRegion& r) { return r.contains(a); });
    };
    REQUIRE(has(regions.value(), rw.addr()));
    REQUIRE_FALSE(has(regions.value(), rx.addr()));
    for (const auto& r : regions.value()) {
        REQUIRE(has_protect(r.protect_mask, MemoryProtect::Write));
    }

    RegionFilter exec;
    exec.required_protect = MemoryProtect::Read | MemoryProtect::Execute;
    exec.include_image = false;
    auto exec_regions = local.enumerate_regions(exec);
    REQUIRE(exec_regions.has_value());
    REQUIRE(has(exec_regions.value(), rx.addr()));

    RegionFilter ranged;
    ranged.range_begin = rw.addr(4096);
    ranged.range_end = rw.addr(8192);
    auto clipped = local.enumerate_regions(ranged);
    REQUIRE(clipped.has_value());
    REQUIRE(clipped.value().size() == 1);
    REQUIRE(clipped.value()[0].base == rw.addr(4096));
    REQUIRE(clipped.value()[0].size == 4096);
    REQUIRE(clipped.value()[0].is_private);

    RegionFilter big;
    big.min_size = static_cast<std::size_t>(1) << 40;
    REQUIRE(local.enumerate_regions(big).value().empty());
}

TEST_CASE("ExternalMemoryAccessor works against a live process (self)", "[memory][accessor][external]") {
    REQUIRE(ExternalMemoryAccessor::open(0).code() == ErrorCode::InvalidArgument);

    auto opened = ExternalMemoryAccessor::open(::GetCurrentProcessId());
    REQUIRE(opened.has_value());
    ExternalMemoryAccessor ext = std::move(opened).value();
    REQUIRE(ext.native_handle() != nullptr);
    REQUIRE(ext.pid() == ::GetCurrentProcessId());

    volatile uint64_t value = 0xABCDEF0123456789ull;
    const Address addr = reinterpret_cast<Address>(&value);
    REQUIRE(ext.read<uint64_t>(addr).value() == 0xABCDEF0123456789ull);
    REQUIRE(ext.write<uint64_t>(addr, 42).has_value());
    REQUIRE(value == 42);

    REQUIRE(ext.read<int>(0).code() == ErrorCode::NullPointerDereference);
    {
        void* p = ::VirtualAlloc(nullptr, page_size(), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        REQUIRE(p != nullptr);
        ::VirtualFree(p, 0, MEM_RELEASE);
        REQUIRE(ext.read<int>(reinterpret_cast<Address>(p)).code() == ErrorCode::AccessDenied);
    }
    {
        VirtualBlock ro(page_size(), PAGE_READONLY);
        REQUIRE(ext.write<int>(ro.addr(), 5).code() == ErrorCode::AccessDenied);
    }

    auto base = ext.get_module_base("");
    REQUIRE(base.has_value());
    REQUIRE(base.value() == reinterpret_cast<Address>(::GetModuleHandleW(nullptr)));
    auto k32 = ext.get_module_base("kernel32.dll");
    REQUIRE(k32.has_value());
    REQUIRE(k32.value() == reinterpret_cast<Address>(::GetModuleHandleW(L"kernel32.dll")));
    REQUIRE(ext.get_module_base("KERNEL32").value() == k32.value());
    REQUIRE(ext.get_module_base("not_here_vespera.dll").code() == ErrorCode::NotFound);
    auto region = ext.get_module_region("");
    REQUIRE(region.has_value());
    REQUIRE(region.value().contains(reinterpret_cast<Address>(&g_vespera_module_signature[0])));

    VirtualBlock rw(64 * 1024, PAGE_READWRITE);
    RegionFilter f;
    f.required_protect = MemoryProtect::Read | MemoryProtect::Write;
    f.include_image = false;
    auto regions = ext.enumerate_regions(f);
    REQUIRE(regions.has_value());
    REQUIRE(std::any_of(regions.value().begin(), regions.value().end(),
                        [&](const MemoryRegion& r) { return r.contains(rw.addr()) && r.is_private; }));

    // Moved-from accessor is inert.
    ExternalMemoryAccessor moved = std::move(ext);
    REQUIRE(ext.native_handle() == nullptr); // NOLINT(bugprone-use-after-move)
    REQUIRE(ext.read<int>(addr).code() == ErrorCode::InvalidArgument);
    REQUIRE(moved.read<uint64_t>(addr).value() == 42);
}

// ===========================================================================
// PointerChain
// ===========================================================================
namespace {

struct PlayerState {
    float x, y, z;
    uint32_t scene_id;
    int32_t health;
};
struct Level3 {
    std::array<std::byte, 0x28> pad;
    PlayerState* player; // +0x28
};
struct Level2 {
    std::array<std::byte, 0x10> pad;
    Level3* inner;       // +0x10
};
struct Level1 {
    std::array<std::byte, 0x48> pad;
    Level2* next;        // +0x48
};

// Static slot inside the test executable image (module-relative base).
Level1* g_chain_root = nullptr;

struct ChainFixture {
    std::unique_ptr<PlayerState> player = std::make_unique<PlayerState>(PlayerState{1.f, 2.f, 3.f, 7, 100});
    std::unique_ptr<Level3> l3 = std::make_unique<Level3>();
    std::unique_ptr<Level2> l2 = std::make_unique<Level2>();
    std::unique_ptr<Level1> l1 = std::make_unique<Level1>();

    ChainFixture() {
        l3->player = player.get();
        l2->inner = l3.get();
        l1->next = l2.get();
        g_chain_root = l1.get();
    }
    ~ChainFixture() { g_chain_root = nullptr; }

    // [[[[module + rva(g_chain_root)] + 0x48] + 0x10] + 0x28] + offsetof(health)
    static PointerChain module_chain() {
        const Address base = reinterpret_cast<Address>(::GetModuleHandleW(nullptr));
        const auto rva = static_cast<std::ptrdiff_t>(reinterpret_cast<Address>(&g_chain_root) - base);
        return PointerChain("", rva, {0x48, 0x10, 0x28, static_cast<std::ptrdiff_t>(offsetof(PlayerState, health))});
    }
};

} // namespace

TEST_CASE("PointerChain resolves a 4-level chain (module-relative and absolute)", "[memory][pointer_chain]") {
    ChainFixture fx;
    LocalMemoryAccessor local;

    PointerChain chain = ChainFixture::module_chain();
    REQUIRE(chain.is_module_relative());
    REQUIRE(chain.offsets().size() == 4);
    auto addr = chain.resolve(local);
    REQUIRE(addr.has_value());
    REQUIRE(addr.value() == reinterpret_cast<Address>(&fx.player->health));
    REQUIRE(local.read<int32_t>(addr.value()).value() == 100);

    // Absolute base form, resolving the float position.
    PointerChain abs_chain(reinterpret_cast<Address>(&g_chain_root), {0x48, 0x10, 0x28, 4});
    auto y = abs_chain.resolve(local);
    REQUIRE(y.has_value());
    REQUIRE(y.value() == reinterpret_cast<Address>(&fx.player->y));

    // Re-pointing an intermediate level is picked up on the next resolve.
    auto other = std::make_unique<PlayerState>(PlayerState{9.f, 9.f, 9.f, 2, 55});
    fx.l3->player = other.get();
    REQUIRE(chain.resolve(local).value() == reinterpret_cast<Address>(&other->health));

    // Cache survives copies and can be invalidated.
    PointerChain copy = chain;
    REQUIRE(copy.resolve(local).value() == chain.resolve(local).value());
    copy.invalidate_cache();
    REQUIRE(copy.resolve(local).value() == reinterpret_cast<Address>(&other->health));

    // Same chain through the cross-process accessor.
    auto ext = ExternalMemoryAccessor::open(::GetCurrentProcessId(), false);
    REQUIRE(ext.has_value());
    PointerChain ext_chain = ChainFixture::module_chain();
    REQUIRE(ext_chain.resolve(ext.value()).value() == reinterpret_cast<Address>(&other->health));

    // Zero-offset chains return the base itself.
    PointerChain no_deref(reinterpret_cast<Address>(&fx.player->x), {});
    REQUIRE(no_deref.resolve(local).value() == reinterpret_cast<Address>(&fx.player->x));
}

TEST_CASE("PointerChain::resolve does not allocate on the hot path", "[memory][pointer_chain]") {
    ChainFixture fx;
    LocalMemoryAccessor local;
    PointerChain chain = ChainFixture::module_chain();
    REQUIRE(chain.resolve(local).has_value()); // warm the module-base cache
    std::size_t allocs = 0;
    {
        AllocTracker tracker;
        for (int i = 0; i < 1000; ++i) {
            auto r = chain.resolve(local);
            if (!r) break;
        }
        allocs = tracker.count();
    }
    REQUIRE(allocs == 0);
}

TEST_CASE("PointerChain reports broken intermediates safely", "[memory][pointer_chain]") {
    ChainFixture fx;
    LocalMemoryAccessor local;
    PointerChain chain = ChainFixture::module_chain();

    SECTION("null root") {
        g_chain_root = nullptr;
        REQUIRE(chain.resolve(local).code() == ErrorCode::NullPointerDereference);
    }
    SECTION("null at level 2") {
        fx.l1->next = nullptr;
        REQUIRE(chain.resolve(local).code() == ErrorCode::NullPointerDereference);
    }
    SECTION("null at the last level") {
        fx.l3->player = nullptr;
        REQUIRE(chain.resolve(local).code() == ErrorCode::NullPointerDereference);
    }
    SECTION("small garbage pointer inside the null page") {
        fx.l2->inner = reinterpret_cast<Level3*>(static_cast<Address>(0x40));
        REQUIRE(chain.resolve(local).code() == ErrorCode::NullPointerDereference);
    }
    SECTION("dangling pointer into freed pages") {
        void* p = ::VirtualAlloc(nullptr, page_size(), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        REQUIRE(p != nullptr);
        ::VirtualFree(p, 0, MEM_RELEASE);
        fx.l1->next = static_cast<Level2*>(p);
        REQUIRE(chain.resolve(local).code() == ErrorCode::AccessDenied);
    }
    SECTION("non-canonical pointer") {
        fx.l2->inner = reinterpret_cast<Level3*>(static_cast<Address>(0xDEAD'BEEF'DEAD'BEEFull));
        REQUIRE(chain.resolve(local).code() == ErrorCode::AccessDenied);
    }
    SECTION("pointer into a PAGE_NOACCESS page") {
        VirtualBlock block(page_size(), PAGE_NOACCESS);
        fx.l1->next = static_cast<Level2*>(block.base);
        REQUIRE(chain.resolve(local).code() == ErrorCode::AccessDenied);
    }
    SECTION("unknown module") {
        PointerChain bad("no_such_module_vespera.dll", 0x10, {0x8});
        REQUIRE(bad.resolve(local).code() == ErrorCode::NotFound);
    }
    SECTION("cross-process accessor reports the same codes") {
        auto ext = ExternalMemoryAccessor::open(::GetCurrentProcessId(), false);
        REQUIRE(ext.has_value());
        fx.l1->next = nullptr;
        REQUIRE(chain.resolve(ext.value()).code() == ErrorCode::NullPointerDereference);
        fx.l1->next = reinterpret_cast<Level2*>(static_cast<Address>(0x7FFF'FFFF'0000ull));
        REQUIRE(chain.resolve(ext.value()).code() == ErrorCode::AccessDenied);
    }
    // After every failure the chain keeps working once repaired.
    g_chain_root = fx.l1.get();
    fx.l1->next = fx.l2.get();
    fx.l2->inner = fx.l3.get();
    fx.l3->player = fx.player.get();
    REQUIRE(chain.resolve(local).value() == reinterpret_cast<Address>(&fx.player->health));
}

// ===========================================================================
// MemoryWatcher
// ===========================================================================
TEST_CASE("MemoryWatcher fires only on change", "[memory][watcher]") {
    ChainFixture fx;
    LocalMemoryAccessor local;
    MemoryWatcher watcher(local);

    struct Event {
        WatchId id;
        int32_t old_v;
        int32_t new_v;
    };
    std::vector<Event> events;
    events.reserve(64);
    const WatchId id = watcher.add_watch(ChainFixture::module_chain(), sizeof(int32_t),
                                         [&](WatchId wid, std::span<const std::byte> o, std::span<const std::byte> n) {
                                             Event e{wid, 0, 0};
                                             std::memcpy(&e.old_v, o.data(), sizeof(int32_t));
                                             std::memcpy(&e.new_v, n.data(), sizeof(int32_t));
                                             events.push_back(e);
                                         });
    REQUIRE(id != kInvalidWatchId);
    REQUIRE(watcher.size() == 1);

    watcher.poll(); // baseline
    watcher.poll();
    watcher.poll();
    REQUIRE(events.empty());

    fx.player->health = 75;
    watcher.poll();
    REQUIRE(events.size() == 1);
    REQUIRE(events[0].id == id);
    REQUIRE(events[0].old_v == 100);
    REQUIRE(events[0].new_v == 75);

    watcher.poll();
    watcher.poll();
    REQUIRE(events.size() == 1);

    fx.player->health = 10;
    fx.player->health = 75; // net no-op between polls
    watcher.poll();
    REQUIRE(events.size() == 1);

    // Broken chain: skipped silently, baseline kept.
    fx.l1->next = nullptr;
    watcher.poll();
    REQUIRE(events.size() == 1);
    fx.player->health = 50;
    fx.l1->next = fx.l2.get();
    watcher.poll();
    REQUIRE(events.size() == 2);
    REQUIRE(events[1].old_v == 75);
    REQUIRE(events[1].new_v == 50);

    // Chain retargeted to an object with a different value -> change detected.
    auto other = std::make_unique<PlayerState>(PlayerState{0, 0, 0, 0, 999});
    fx.l3->player = other.get();
    watcher.poll();
    REQUIRE(events.size() == 3);
    REQUIRE(events[2].new_v == 999);

    REQUIRE(watcher.remove_watch(id));
    REQUIRE_FALSE(watcher.remove_watch(id));
    other->health = 1;
    watcher.poll();
    REQUIRE(events.size() == 3);
    REQUIRE(watcher.size() == 0);

    REQUIRE(watcher.add_watch(ChainFixture::module_chain(), 0, [](WatchId, auto, auto) {}) == kInvalidWatchId);
    REQUIRE(watcher.add_watch(ChainFixture::module_chain(), 4, WatchCallback{}) == kInvalidWatchId);
}

TEST_CASE("MemoryWatcher::poll performs no heap allocation", "[memory][watcher]") {
    ChainFixture fx;
    LocalMemoryAccessor local;
    MemoryWatcher watcher(local);
    std::size_t hits = 0;
    std::array<float, 3> last_pos{};
    // Watch a 12-byte vector (x, y, z) and the health field.
    const Address base = reinterpret_cast<Address>(::GetModuleHandleW(nullptr));
    const auto rva = static_cast<std::ptrdiff_t>(reinterpret_cast<Address>(&g_chain_root) - base);
    REQUIRE(watcher.add_watch(PointerChain("", rva, {0x48, 0x10, 0x28, 0}), sizeof(float) * 3,
                              [&](WatchId, std::span<const std::byte>, std::span<const std::byte> n) {
                                  std::memcpy(last_pos.data(), n.data(), sizeof(last_pos));
                                  ++hits;
                              }) != kInvalidWatchId);
    REQUIRE(watcher.add_watch(ChainFixture::module_chain(), 4, [&](WatchId, auto, auto) { ++hits; }) != kInvalidWatchId);
    watcher.poll(); // baseline + module-base cache warm-up

    std::size_t allocs = 0;
    {
        AllocTracker tracker;
        for (int frame = 0; frame < 500; ++frame) {
            if (frame % 10 == 0) {
                fx.player->x += 1.0f;
            }
            if (frame % 25 == 0) {
                fx.player->health -= 1;
            }
            watcher.poll();
        }
        allocs = tracker.count();
    }
    REQUIRE(allocs == 0);
    REQUIRE(hits == 50 + 20);
    REQUIRE(last_pos[0] == fx.player->x);
}

TEST_CASE("MemoryWatcher tolerates add/remove from inside callbacks", "[memory][watcher]") {
    LocalMemoryAccessor local;
    MemoryWatcher watcher(local);
    int a = 1;
    int b = 1;
    int a_hits = 0;
    int b_hits = 0;
    WatchId id_b = kInvalidWatchId;
    WatchId added = kInvalidWatchId;

    const WatchId id_a = watcher.add_watch(PointerChain(reinterpret_cast<Address>(&a), {}), sizeof(int),
                                           [&](WatchId self, auto, auto) {
                                               ++a_hits;
                                               watcher.remove_watch(self);          // remove itself
                                               watcher.remove_watch(id_b);          // and a sibling
                                               added = watcher.add_watch(PointerChain(reinterpret_cast<Address>(&b), {}),
                                                                         sizeof(int), [&](WatchId, auto, auto) { ++b_hits; });
                                           });
    id_b = watcher.add_watch(PointerChain(reinterpret_cast<Address>(&b), {}), sizeof(int),
                             [&](WatchId, auto, auto) { b_hits += 100; });
    REQUIRE(id_a != kInvalidWatchId);
    REQUIRE(id_b != kInvalidWatchId);
    watcher.poll(); // baselines
    a = 2;
    b = 2;
    watcher.poll(); // a fires -> removes a and b (b skipped this pass), adds new watch
    REQUIRE(a_hits == 1);
    REQUIRE(b_hits == 0);
    REQUIRE(added != kInvalidWatchId);
    REQUIRE(watcher.size() == 1);
    watcher.poll(); // new watch baseline
    b = 3;
    watcher.poll();
    REQUIRE(b_hits == 1);
}

// ===========================================================================
// Regression tests for code-review findings
// ===========================================================================

namespace {

// Scriptable accessor: qword memory map + switchable module base + throw mode.
class FakeAccessor final : public IMemoryAccessor {
public:
    std::vector<std::pair<Address, Address>> qwords;
    Address module_base{0x10000000};
    mutable int module_lookups{0};
    bool throw_on_read{false};

    Result<void> read_bytes(Address addr, std::span<std::byte> out) const override {
        if (throw_on_read) {
            throw std::runtime_error("fake accessor failure");
        }
        for (const auto& [a, v] : qwords) {
            if (a == addr && out.size() == sizeof(Address)) {
                std::memcpy(out.data(), &v, sizeof(v));
                return {};
            }
        }
        return make_error(ErrorCode::AccessDenied, "unmapped");
    }
    Result<void> write_bytes(Address, std::span<const std::byte>) override {
        return make_error(ErrorCode::AccessDenied, "read-only");
    }
    Result<Address> get_module_base(std::string_view) const override {
        ++module_lookups;
        return module_base;
    }
    Result<MemoryRegion> get_module_region(std::string_view) const override {
        return MemoryRegion{module_base, 0x1000, 1, false};
    }
    Result<std::vector<MemoryRegion>> enumerate_regions(const RegionFilter&) const override {
        return std::vector<MemoryRegion>{};
    }
};

std::string exe_stem_ascii() {
    wchar_t path[MAX_PATH];
    ::GetModuleFileNameW(nullptr, path, MAX_PATH);
    std::string out;
    for (wchar_t c : std::filesystem::path(path).stem().wstring()) {
        out.push_back(static_cast<char>(c)); // test executable names are ASCII
    }
    return out;
}

} // namespace

TEST_CASE("PointerChain refreshes a stale cached module base once", "[memory][pointer_chain][regression]") {
    FakeAccessor fake;
    // module 0x10000000: [base+0x100] -> 0x20000000, [0x20000000+0x8] -> 0x30000000
    fake.qwords = {{0x10000100, 0x20000000}, {0x20000008, 0x30000000}};
    PointerChain chain("game.exe", 0x100, {0x8, 0x10});
    REQUIRE(chain.resolve(fake).value() == 0x30000010);
    REQUIRE(fake.module_lookups == 1);
    REQUIRE(chain.resolve(fake).value() == 0x30000010);
    REQUIRE(fake.module_lookups == 1); // cached

    // Module "reloads" at a new base; the old base slot is gone.
    fake.module_base = 0x50000000;
    fake.qwords = {{0x50000100, 0x60000000}, {0x60000008, 0x70000000}};
    REQUIRE(chain.resolve(fake).value() == 0x70000010);
    REQUIRE(fake.module_lookups == 2);
    REQUIRE(chain.resolve(fake).value() == 0x70000010);
    REQUIRE(fake.module_lookups == 2); // new base cached

    // Base slot unreadable at an unchanged base: error, exactly one re-lookup, no loop.
    fake.qwords.clear();
    REQUIRE(chain.resolve(fake).code() == ErrorCode::AccessDenied);
    REQUIRE(fake.module_lookups == 3);
}

TEST_CASE("MemoryWatcher survives throwing accessors/callbacks and rejects oversized watches",
          "[memory][watcher][regression]") {
    FakeAccessor fake;
    fake.qwords = {{0x40000000, 0x1111}};
    MemoryWatcher watcher(fake);
    int hits = 0;
    const auto count = [&](WatchId, std::span<const std::byte>, std::span<const std::byte>) { ++hits; };
    REQUIRE(watcher.add_watch(PointerChain(0x40000000, {}), kMaxWatchBytes + 1, count) == kInvalidWatchId);
    REQUIRE(watcher.add_watch(PointerChain(0x40000000, {}), static_cast<std::size_t>(-1), count) == kInvalidWatchId);
    const WatchId id = watcher.add_watch(PointerChain(0x40000000, {}), sizeof(Address), count);
    REQUIRE(id != kInvalidWatchId);
    watcher.poll(); // baseline 0x1111

    fake.throw_on_read = true;
    REQUIRE_NOTHROW(watcher.poll()); // must neither throw nor wedge the watcher
    fake.throw_on_read = false;

    fake.qwords = {{0x40000000, 0x2222}};
    watcher.poll();
    REQUIRE(hits == 1);

    MemoryWatcher w2(fake);
    int calls = 0;
    REQUIRE(w2.add_watch(PointerChain(0x40000000, {}), sizeof(Address),
                         [&](WatchId, std::span<const std::byte>, std::span<const std::byte>) {
                             ++calls;
                             throw std::runtime_error("callback failure");
                         }) != kInvalidWatchId);
    w2.poll();
    fake.qwords = {{0x40000000, 0x3333}};
    REQUIRE_NOTHROW(w2.poll());
    fake.qwords = {{0x40000000, 0x4444}};
    REQUIRE_NOTHROW(w2.poll());
    REQUIRE(calls == 2);
}

TEST_CASE("Moved-from ExternalMemoryAccessor rejects module queries", "[memory][accessor][external][regression]") {
    auto opened = ExternalMemoryAccessor::open(::GetCurrentProcessId());
    REQUIRE(opened.has_value());
    ExternalMemoryAccessor a = std::move(opened).value();
    ExternalMemoryAccessor b = std::move(a);
    REQUIRE(a.get_module_base("").code() == ErrorCode::InvalidArgument);   // NOLINT(bugprone-use-after-move)
    REQUIRE(a.get_module_region("").code() == ErrorCode::InvalidArgument); // NOLINT(bugprone-use-after-move)
    REQUIRE(a.enumerate_regions(RegionFilter{}).code() == ErrorCode::InvalidArgument);
    REQUIRE(b.get_module_base("").has_value());
}

TEST_CASE("Local and external accessors resolve module names identically", "[memory][accessor][regression]") {
    LocalMemoryAccessor local;
    auto ext = ExternalMemoryAccessor::open(::GetCurrentProcessId(), false);
    REQUIRE(ext.has_value());
    const Address main_base = reinterpret_cast<Address>(::GetModuleHandleW(nullptr));

    const std::string stem = exe_stem_ascii();
    std::string upper = stem;
    for (char& c : upper) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    const std::vector<std::string> exe_names{stem, stem + ".exe", upper, upper + ".EXE"};
    for (const std::string& name : exe_names) {
        INFO("module name: " << name);
        REQUIRE(local.get_module_base(name).value() == main_base);
        REQUIRE(ext.value().get_module_base(name).value() == main_base);
    }
    const std::vector<std::string> dll_names{"ntdll", "NTDLL.DLL", "kernelbase"};
    for (const std::string& name : dll_names) {
        INFO("module name: " << name);
        REQUIRE(local.get_module_base(name).value() == ext.value().get_module_base(name).value());
    }
    const std::string prefix = stem.substr(0, stem.size() - 2); // no prefix matching
    REQUIRE(local.get_module_base(prefix).code() == ErrorCode::NotFound);
    REQUIRE(ext.value().get_module_base(prefix).code() == ErrorCode::NotFound);
}

TEST_CASE("resolve_rip_relative rejects wrapping displacement offsets", "[memory][scanner][regression]") {
    LocalMemoryAccessor local;
    PatternScanner scanner(local);
    int dummy = 0;
    const Address insn = reinterpret_cast<Address>(&dummy);
    REQUIRE(scanner.resolve_rip_relative(insn, static_cast<std::size_t>(-1) - 3, 7).code() == ErrorCode::InvalidArgument);
    REQUIRE(scanner.resolve_rip_relative(insn, static_cast<std::size_t>(-1), 7).code() == ErrorCode::InvalidArgument);
    REQUIRE(scanner.resolve_rip_relative(insn, 8, 7).code() == ErrorCode::InvalidArgument);
}

TEST_CASE("scan_region keeps matches around an unreadable page inside one chunk", "[memory][scanner][regression]") {
    const std::size_t pg = page_size();
    VirtualBlock block(8 * pg, PAGE_READWRITE);
    std::memset(block.base, 0x00, 8 * pg);
    const std::array<uint8_t, 6> sig{0x4C, 0x8D, 0x05, 0xAB, 0xCD, 0xEF};
    const std::array<std::size_t, 4> plants{16, 2 * pg + 100, 5 * pg + 7, 8 * pg - sig.size()};
    for (auto off : plants) std::memcpy(block.bytes() + off, sig.data(), sig.size());
    DWORD old = 0;
    REQUIRE(::VirtualProtect(block.bytes() + 3 * pg, pg, PAGE_NOACCESS, &old)); // page 3 unreadable

    auto pat = Pattern::compile("4C 8D 05 ? ? EF");
    REQUIRE(pat.has_value());
    const MemoryRegion region{block.addr(), 8 * pg, 3, true};
    LocalMemoryAccessor local;
    auto hits = PatternScanner(local).scan_region(region, pat.value(), 0);
    REQUIRE(hits.has_value());
    REQUIRE(hits.value().size() == plants.size());
    for (std::size_t i = 0; i < plants.size(); ++i) REQUIRE(hits.value()[i] == block.addr(plants[i]));

    auto ext = ExternalMemoryAccessor::open(::GetCurrentProcessId(), false);
    REQUIRE(ext.has_value());
    auto ext_hits = PatternScanner(ext.value()).scan_region(region, pat.value(), 0);
    REQUIRE(ext_hits.has_value());
    REQUIRE(ext_hits.value() == hits.value());

    auto limited = PatternScanner(local).scan_region(region, pat.value(), 3);
    REQUIRE(limited.has_value());
    REQUIRE(limited.value().size() == 3);
    REQUIRE(limited.value()[2] == block.addr(plants[2]));
}

TEST_CASE("SpscQueue and Logger bound absurd sizes safely", "[core][regression]") {
    STATIC_REQUIRE(std::has_single_bit(SpscQueue<uint64_t>::kMaxCapacity));
    STATIC_REQUIRE(SpscQueue<uint64_t>::kMaxCapacity <= std::numeric_limits<std::size_t>::max() / sizeof(uint64_t));
    // Clamped request: fails as an ordinary allocation failure, never overflow / UB.
    REQUIRE_THROWS_AS(SpscQueue<uint64_t>(std::numeric_limits<std::size_t>::max()), std::bad_alloc);

    LogConfig cfg;
    cfg.async = true;
    cfg.async_queue_size = 0;
    REQUIRE(Logger::create(cfg).code() == ErrorCode::InvalidArgument);
    cfg.async_queue_size = std::numeric_limits<std::size_t>::max();
    REQUIRE(Logger::create(cfg).code() == ErrorCode::InvalidArgument);
    cfg.async_queue_size = 16;
    REQUIRE(Logger::create(cfg).has_value());
}

TEST_CASE("Auto backend actually runs the AVX2 kernel on AVX2 CPUs", "[memory][scanner][simd]") {
    if (!PatternScanner::cpu_supports_avx2()) {
        SKIP("CPU/OS lacks AVX2: the AVX2 kernel cannot be exercised on this machine");
    }
    REQUIRE(PatternScanner::resolve_backend(ScanBackend::Auto) == ScanBackend::Avx2);
    REQUIRE(PatternScanner::resolve_backend(ScanBackend::Avx2) == ScanBackend::Avx2);
    REQUIRE(PatternScanner::resolve_backend(ScanBackend::Sse2) == ScanBackend::Sse2);
}

// ---- M7: negative cache + probe circuit breaker -----------------------------
namespace {

double tsc_ns_per_tick() {
    LARGE_INTEGER f{}, q0{}, q1{};
    ::QueryPerformanceFrequency(&f);
    ::QueryPerformanceCounter(&q0);
    const uint64_t t0 = __rdtsc();
    ::Sleep(20);
    ::QueryPerformanceCounter(&q1);
    const uint64_t t1 = __rdtsc();
    const double ns = static_cast<double>(q1.QuadPart - q0.QuadPart) * 1e9 / static_cast<double>(f.QuadPart);
    return t1 > t0 ? ns / static_cast<double>(t1 - t0) : 1.0;
}

double quantile(std::vector<double> v, double q) {
    if (v.empty()) return 0.0;
    std::sort(v.begin(), v.end());
    return v[static_cast<std::size_t>(q * static_cast<double>(v.size() - 1))];
}

// A 64 KiB block read 300 times, decommitted (VirtualFree MEM_DECOMMIT: the
// range stays reserved so nothing else can be mapped there), then read 800 more
// times. Returns the counters observed after the free and the failed-read latency.
struct FreedBlockRun {
    uint64_t failures{0};
    uint64_t miss_vq{0};
    uint64_t hit_negative{0};
    double fail_p50_ns{0.0};
    double fail_p99_ns{0.0};
    double elapsed_ms{0.0};
};

FreedBlockRun run_freed_block(uint32_t ttl_ms, double ns_per_tick) {
    constexpr std::size_t kBytes = 64 * 1024;
    LocalMemoryAccessor acc;
    acc.set_negative_cache_ttl_ms(ttl_ms);
    void* p = ::VirtualAlloc(nullptr, kBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    REQUIRE(p != nullptr);
    const auto a = reinterpret_cast<Address>(p);
    for (int i = 0; i < 300; ++i) REQUIRE(acc.read<uint64_t>(a + static_cast<Address>(i % 8) * 8).has_value());
    REQUIRE(::VirtualFree(p, kBytes, MEM_DECOMMIT));
    const uint64_t vq0 = acc.read_cache_misses();
    const uint64_t neg0 = acc.read_cache_negative_hits();
    FreedBlockRun run;
    std::vector<double> lat;
    lat.reserve(800);
    const ULONGLONG t_begin = ::GetTickCount64();
    for (int i = 0; i < 800; ++i) {
        const uint64_t t0 = __rdtsc();
        auto v = acc.read<uint64_t>(a + static_cast<Address>(i % 8) * 8);
        const uint64_t t1 = __rdtsc();
        if (!v) {
            ++run.failures;
            lat.push_back(static_cast<double>(t1 - t0) * ns_per_tick);
        }
    }
    run.elapsed_ms = static_cast<double>(::GetTickCount64() - t_begin);
    run.miss_vq = acc.read_cache_misses() - vq0;
    run.hit_negative = acc.read_cache_negative_hits() - neg0;
    run.fail_p50_ns = quantile(lat, 0.50);
    run.fail_p99_ns = quantile(lat, 0.99);
    ::VirtualFree(p, 0, MEM_RELEASE);
    return run;
}

} // namespace

TEST_CASE("Negative cache: a freed heap block stops paying VirtualQuery per read", "[memory][accessor][cache][negative]") {
    const double ns_per_tick = tsc_ns_per_tick();
    const FreedBlockRun off = run_freed_block(0, ns_per_tick);
    const FreedBlockRun on = run_freed_block(LocalMemoryAccessor::kDefaultNegativeCacheTtlMs, ns_per_tick);
    std::printf("[negative-cache ablation] 300 ok reads, free, 800 reads\n"
                "  ttl=0   : failures=%llu miss_vq=%llu hit_negative=%llu fail p50=%.1f ns p99=%.1f ns (%.0f ms)\n"
                "  ttl=100 : failures=%llu miss_vq=%llu hit_negative=%llu fail p50=%.1f ns p99=%.1f ns (%.0f ms)\n",
                static_cast<unsigned long long>(off.failures), static_cast<unsigned long long>(off.miss_vq),
                static_cast<unsigned long long>(off.hit_negative), off.fail_p50_ns, off.fail_p99_ns, off.elapsed_ms,
                static_cast<unsigned long long>(on.failures), static_cast<unsigned long long>(on.miss_vq),
                static_cast<unsigned long long>(on.hit_negative), on.fail_p50_ns, on.fail_p99_ns, on.elapsed_ms);

    // Every read after the free fails safely in both modes (the first one via
    // the stale Valid span + SEH, the rest via VirtualQuery or the Invalid span).
    REQUIRE(off.failures == 800);
    REQUIRE(on.failures == 800);
    // TTL 0 = old baseline: every later failure is a VirtualQuery.
    CHECK(off.miss_vq == 799);
    CHECK(off.hit_negative == 0);
    // TTL 100 ms: one VirtualQuery per expired TTL window.
    const auto windows = static_cast<uint64_t>(on.elapsed_ms / LocalMemoryAccessor::kDefaultNegativeCacheTtlMs) + 1;
    CHECK(on.miss_vq >= 1);
    CHECK(on.miss_vq <= windows + 1);
    CHECK(on.miss_vq + on.hit_negative == 799);
    CHECK(on.fail_p50_ns <= off.fail_p50_ns);
}

TEST_CASE("Negative cache expires, re-validates and never hides a remapped page for longer than the TTL",
          "[memory][accessor][cache][negative]") {
    const std::size_t pg = page_size();
    LocalMemoryAccessor acc;
    acc.set_negative_cache_ttl_ms(60);
    void* p = ::VirtualAlloc(nullptr, pg, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    REQUIRE(p != nullptr);
    const auto a = reinterpret_cast<Address>(p);
    REQUIRE(acc.read<int>(a).has_value());
    REQUIRE(::VirtualFree(p, pg, MEM_DECOMMIT)); // -> MEM_RESERVE
    REQUIRE(acc.read<int>(a).code() == ErrorCode::AccessDenied); // stale Valid span, SEH
    REQUIRE(acc.read<int>(a).code() == ErrorCode::AccessDenied); // VirtualQuery: MEM_RESERVE -> Invalid slot
    const uint64_t vq = acc.read_cache_misses();
    REQUIRE(acc.read<int>(a).code() == ErrorCode::AccessDenied); // negative hit
    CHECK(acc.read_cache_misses() == vq);
    CHECK(acc.read_cache_negative_hits() >= 1);

    REQUIRE(::VirtualAlloc(p, pg, MEM_COMMIT, PAGE_READWRITE) == p); // recommitted inside the TTL
    *static_cast<int*>(p) = 42;
    ::Sleep(100); // > TTL
    REQUIRE(acc.read<int>(a).value() == 42); // expired -> VirtualQuery -> Valid again
    CHECK(acc.read_cache_misses() == vq + 1);

    SECTION("PAGE_NOACCESS and PAGE_GUARD are negative-cached without touching the page") {
        DWORD old = 0;
        REQUIRE(::VirtualProtect(p, pg, PAGE_READWRITE | PAGE_GUARD, &old));
        acc.clear_read_cache();
        REQUIRE(acc.read<int>(a).code() == ErrorCode::AccessDenied); // VirtualQuery refusal
        REQUIRE(acc.read<int>(a).code() == ErrorCode::AccessDenied); // negative hit
        MEMORY_BASIC_INFORMATION mbi{};
        REQUIRE(::VirtualQuery(p, &mbi, sizeof(mbi)) != 0);
        CHECK((mbi.Protect & PAGE_GUARD) != 0); // guard never consumed
        REQUIRE(::VirtualProtect(p, pg, PAGE_NOACCESS, &old));
        acc.clear_read_cache();
        REQUIRE(acc.read<int>(a).code() == ErrorCode::AccessDenied);
        const uint64_t neg = acc.read_cache_negative_hits();
        REQUIRE(acc.read<int>(a).code() == ErrorCode::AccessDenied);
        CHECK(acc.read_cache_negative_hits() == neg + 1);
    }
    SECTION("TTL 0 disables it") {
        acc.set_negative_cache_ttl_ms(0);
        DWORD old = 0;
        REQUIRE(::VirtualProtect(p, pg, PAGE_NOACCESS, &old));
        acc.clear_read_cache();
        const uint64_t neg = acc.read_cache_negative_hits();
        for (int i = 0; i < 5; ++i) REQUIRE(acc.read<int>(a).code() == ErrorCode::AccessDenied);
        CHECK(acc.read_cache_negative_hits() == neg);
    }
    ::VirtualFree(p, 0, MEM_RELEASE);
}

TEST_CASE("AddressProbeSet circuit breaker retires a freed heap address after N consecutive failures",
          "[memory][probe_set][negative]") {
    constexpr std::size_t kBlocks = 8, kReads = 16, kDead = 3;
    std::vector<std::unique_ptr<VirtualBlock>> blocks;
    std::vector<Address> addrs;
    for (std::size_t i = 0; i < kBlocks; ++i) {
        blocks.push_back(std::make_unique<VirtualBlock>(64 * 1024, PAGE_READWRITE));
        *reinterpret_cast<uint64_t*>(blocks.back()->base) = i + 1;
        addrs.push_back(blocks.back()->addr());
    }
    auto run = [&](uint32_t max_failures, uint32_t ttl_ms, LocalMemoryAccessor& acc) {
        acc.set_negative_cache_ttl_ms(ttl_ms);
        AddressProbeSet set(addrs, max_failures);
        for (int r = 0; r < 300; ++r) REQUIRE(set.read_round(acc, kReads).failures == 0);
        REQUIRE(::VirtualFree(blocks[kDead]->base, 64 * 1024, MEM_DECOMMIT));
        uint64_t failures = 0, reads = 0;
        for (int r = 0; r < 800; ++r) {
            const auto round = set.read_round(acc, kReads);
            failures += round.failures;
            reads += round.reads;
        }
        REQUIRE(::VirtualAlloc(blocks[kDead]->base, 64 * 1024, MEM_COMMIT, PAGE_READWRITE) == blocks[kDead]->base);
        CHECK(failures == set.total_failures());
        CHECK(reads == 800 * kReads); // the breaker keeps 16 reads per round over the live addresses
        return set;
    };
    SECTION("max_consecutive_failures = 3: at most 3 failed reads, then retired") {
        LocalMemoryAccessor acc;
        const AddressProbeSet set = run(3, 100, acc);
        std::printf("[breaker max=3 ttl=100] failures=%llu retired=%zu active=%zu/%zu miss_vq=%llu hit_negative=%llu\n",
                    static_cast<unsigned long long>(set.total_failures()), set.retired_count(), set.active_count(),
                    set.size(), static_cast<unsigned long long>(acc.read_cache_misses()),
                    static_cast<unsigned long long>(acc.read_cache_negative_hits()));
        CHECK(set.total_failures() == 3);
        CHECK(set.retired_count() == 1);
        CHECK(set.active_count() == kBlocks - 1);
        CHECK(set.retired(kDead));
    }
    SECTION("max_consecutive_failures = 0: never retires; the negative cache absorbs the misses") {
        LocalMemoryAccessor acc;
        const AddressProbeSet set = run(0, 100, acc);
        std::printf("[breaker off ttl=100] failures=%llu retired=%zu miss_vq=%llu hit_negative=%llu\n",
                    static_cast<unsigned long long>(set.total_failures()), set.retired_count(),
                    static_cast<unsigned long long>(acc.read_cache_misses()),
                    static_cast<unsigned long long>(acc.read_cache_negative_hits()));
        CHECK(set.total_failures() == 800 * kReads / kBlocks);
        CHECK(set.retired_count() == 0);
        CHECK(acc.read_cache_negative_hits() >= set.total_failures() / 2);
    }
    SECTION("both off reproduces the DMC5 Phase 1 baseline (one VirtualQuery per failed read)") {
        LocalMemoryAccessor acc;
        const AddressProbeSet set = run(0, 0, acc);
        std::printf("[breaker off ttl=0] failures=%llu miss_vq=%llu hit_negative=%llu\n",
                    static_cast<unsigned long long>(set.total_failures()),
                    static_cast<unsigned long long>(acc.read_cache_misses()),
                    static_cast<unsigned long long>(acc.read_cache_negative_hits()));
        CHECK(set.total_failures() == 800 * kReads / kBlocks);
        CHECK(acc.read_cache_negative_hits() == 0);
        CHECK(acc.read_cache_misses() >= set.total_failures() - 1);
    }
}

TEST_CASE("LocalMemoryAccessor shared by readers survives concurrent PAGE_GUARD toggling",
          "[memory][accessor][cache][guard][concurrency]") {
    // A host thread arms and disarms a guard page while four readers read it
    // through one shared accessor, with and without the negative cache. The
    // interleaving is nondeterministic; the assertions are not: no crash, no
    // torn or wrong value, and once readers are quiescent the host's guard is
    // never left consumed by a read.
    const std::size_t pg = page_size();
    for (uint32_t ttl : {100u, 0u}) {
        CAPTURE(ttl);
        VirtualBlock block(pg, PAGE_READWRITE);
        auto* words = static_cast<uint32_t*>(block.base);
        for (std::size_t i = 0; i < pg / 4; ++i) words[i] = 0xC0DE0000u + static_cast<uint32_t>(i);
        const Address target = block.addr(64);
        const uint32_t expected = 0xC0DE0000u + 16u;

        LocalMemoryAccessor acc;
        acc.set_negative_cache_ttl_ms(ttl);
        std::atomic<bool> stop{false};
        std::atomic<uint64_t> ok{0}, wrong{0}, refused{0};
        std::vector<std::thread> readers;
        for (int i = 0; i < 4; ++i) {
            readers.emplace_back([&] {
                uint64_t o = 0, w = 0, r = 0;
                while (!stop.load(std::memory_order_relaxed)) {
                    auto v = acc.read<uint32_t>(target);
                    if (!v) {
                        ++r;
                    } else if (v.value() != expected) {
                        ++w;
                    } else {
                        ++o;
                    }
                    // Without this, spinning readers starve the host thread on
                    // machines with few cores: each host yield then costs whole
                    // scheduler quanta (long ones on Windows Server CI runners).
                    std::this_thread::yield();
                }
                ok += o;
                wrong += w;
                refused += r;
            });
        }
        // Bounded by time as well as count, so a loaded machine runs fewer
        // cycles instead of hitting the ctest timeout.
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
        int cycles = 0;
        for (; cycles < 3000 && std::chrono::steady_clock::now() < deadline; ++cycles) {
            DWORD old = 0;
            REQUIRE(::VirtualProtect(block.base, pg, PAGE_READWRITE | PAGE_GUARD, &old));
            std::this_thread::yield();
            REQUIRE(::VirtualProtect(block.base, pg, PAGE_READWRITE, &old));
            std::this_thread::yield();
        }
        stop = true;
        for (auto& t : readers) t.join();

        CAPTURE(cycles);
        CHECK(cycles >= 100); // enough interleavings to mean something
        CHECK(wrong.load() == 0);
        CHECK(ok.load() + refused.load() > 0);

        // Quiescent: arm once more; a read must refuse and leave the guard armed,
        // whether it hits a stale Valid span (fault + re-arm) or VirtualQuery.
        DWORD old = 0;
        REQUIRE(::VirtualProtect(block.base, pg, PAGE_READWRITE | PAGE_GUARD, &old));
        for (int i = 0; i < 3; ++i) {
            CHECK(acc.read<uint32_t>(target).code() == ErrorCode::AccessDenied);
            MEMORY_BASIC_INFORMATION mbi{};
            REQUIRE(::VirtualQuery(block.base, &mbi, sizeof(mbi)) != 0);
            CHECK((mbi.Protect & PAGE_GUARD) != 0);
        }
        REQUIRE(::VirtualProtect(block.base, pg, PAGE_READWRITE, &old));
    }
}

TEST_CASE("Guard sentinel: a region that showed PAGE_GUARD is never consumed again and stays readable when disarmed",
          "[memory][accessor][cache][sentinel]") {
    const std::size_t pg = page_size();
    VirtualBlock block(pg, PAGE_READWRITE);
    *reinterpret_cast<int*>(block.base) = 77;
    const auto guarded = [&] {
        MEMORY_BASIC_INFORMATION mbi{};
        REQUIRE(::VirtualQuery(block.base, &mbi, sizeof(mbi)) != 0);
        return (mbi.Protect & PAGE_GUARD) != 0;
    };
    DWORD old = 0;

    SECTION("sentinels on (default)") {
        LocalMemoryAccessor acc;
        REQUIRE(acc.guard_sentinels_enabled());
        REQUIRE(acc.read<int>(block.addr()).value() == 77); // cached as Valid
        REQUIRE(::VirtualProtect(block.base, pg, PAGE_READWRITE | PAGE_GUARD, &old));
        REQUIRE(acc.read<int>(block.addr()).code() == ErrorCode::AccessDenied); // stale hit consumes once, re-armed
        REQUIRE(guarded());
        for (int cycle = 0; cycle < 5; ++cycle) {
            // While armed: refused per read without touching the page.
            for (int i = 0; i < 3; ++i) REQUIRE(acc.read<int>(block.addr()).code() == ErrorCode::AccessDenied);
            REQUIRE(guarded());
            // Disarmed: readable at once (no negative-cache TTL for sentinel regions).
            REQUIRE(::VirtualProtect(block.base, pg, PAGE_READWRITE, &old));
            REQUIRE(acc.read<int>(block.addr()).value() == 77);
            REQUIRE(acc.read<int>(block.addr()).value() == 77); // resident now: page query alone
            // Re-armed by the host: the next read must not consume it.
            REQUIRE(::VirtualProtect(block.base, pg, PAGE_READWRITE | PAGE_GUARD, &old));
            REQUIRE(acc.read<int>(block.addr()).code() == ErrorCode::AccessDenied);
            REQUIRE(guarded());
        }
        CHECK(acc.read_sentinel_reads() >= 5 * 6);
        CHECK(acc.read_cache_negative_hits() == 0);
        acc.clear_read_cache(); // forgets sentinels too
        REQUIRE(::VirtualProtect(block.base, pg, PAGE_READWRITE, &old));
        const uint64_t s = acc.read_sentinel_reads();
        REQUIRE(acc.read<int>(block.addr()).value() == 77);
        CHECK(acc.read_sentinel_reads() == s);
    }
    SECTION("a guard seen by VirtualQuery creates a sentinel without any consumption") {
        LocalMemoryAccessor acc;
        REQUIRE(::VirtualProtect(block.base, pg, PAGE_READWRITE | PAGE_GUARD, &old));
        REQUIRE(acc.read<int>(block.addr()).code() == ErrorCode::AccessDenied); // miss -> VirtualQuery -> sentinel
        REQUIRE(guarded());
        REQUIRE(::VirtualProtect(block.base, pg, PAGE_READWRITE, &old));
        REQUIRE(acc.read<int>(block.addr()).value() == 77);
        REQUIRE(::VirtualProtect(block.base, pg, PAGE_READWRITE | PAGE_GUARD, &old));
        REQUIRE(acc.read<int>(block.addr()).code() == ErrorCode::AccessDenied);
        REQUIRE(guarded()); // never consumed
    }
    SECTION("sentinels off: the plain region cache consumes the guard on every stale hit (ablation)") {
        LocalMemoryAccessor acc;
        acc.set_guard_sentinels(false);
        acc.set_negative_cache_ttl_ms(0);
        int consumed = 0;
        for (int cycle = 0; cycle < 5; ++cycle) {
            REQUIRE(::VirtualProtect(block.base, pg, PAGE_READWRITE, &old));
            REQUIRE(acc.read<int>(block.addr()).value() == 77); // Valid span cached
            REQUIRE(::VirtualProtect(block.base, pg, PAGE_READWRITE | PAGE_GUARD, &old));
            auto r = acc.read<int>(block.addr());
            REQUIRE(r.code() == ErrorCode::AccessDenied);
            if (r.error().message.rfind("access violation", 0) == 0) ++consumed;
        }
        CHECK(consumed == 5);
        CHECK(acc.read_sentinel_reads() == 0);
        REQUIRE(::VirtualProtect(block.base, pg, PAGE_READWRITE, &old));
    }
    REQUIRE(::VirtualProtect(block.base, pg, PAGE_READWRITE, &old));
}

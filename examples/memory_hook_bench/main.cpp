// memory_hook_bench - M5 micro-benchmarks of the M1 probe primitives.
//
//   memory_hook_bench --csv out/bench_m5 [--quick]
//
// Writes <dir>/memory_hook_bench.csv with two row categories:
//   scan     PatternScanner::find_in_buffer over a pseudo-random 16 / 64 MiB
//            buffer holding exactly one planted match near the end, for a
//            short (8-byte, 3 wildcards) and a long (24-byte, 7 wildcards)
//            IDA signature, per kernel (scalar / sse2 / avx2): median wall
//            time of N full scans, throughput (GiB/s) and speedup vs scalar.
//   chain    PointerChain::resolve() on a 4-level heap chain through
//            LocalMemoryAccessor (VirtualQuery-validated, SEH-guarded reads).
//   watch    MemoryWatcher::poll() with 1 / 16 / 64 watches (each a 4-level
//            chain, 4-byte value), "unchanged" (no callback) and "changed"
//            (every watched value changes before every poll -> every
//            callback fires) paths.
// Per-call latency is measured in batches (kBatch calls per steady_clock
// sample, then divided) because single sub-microsecond calls are below the
// QueryPerformanceCounter resolution; p50/p95/p99/mean are over batches.
// The "changed" batches include one int store per watch per poll.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "vespera/memory/accessor.hpp"
#include "vespera/memory/pointer_chain.hpp"
#include "vespera/memory/scanner.hpp"
#include "vespera/memory/watcher.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using namespace vespera;
using Clock = std::chrono::steady_clock;

namespace {

constexpr int kBatch = 64;

struct Row {
    std::string category, name, backend, path;
    double buffer_mib{0};
    int pattern_bytes{0};
    int watches{0};
    int iterations{0};
    double median_ms{0}, gib_s{0}, speedup{0};
    double p50_ns{0}, p95_ns{0}, p99_ns{0}, mean_ns{0};
    bool scan{false};
};

double pct(std::vector<double> v, double p) {
    if (v.empty()) return 0.0;
    std::sort(v.begin(), v.end());
    std::size_t rank = static_cast<std::size_t>(std::ceil(p / 100.0 * static_cast<double>(v.size())));
    rank = std::clamp<std::size_t>(rank, 1, v.size());
    return v[rank - 1];
}

double mean(const std::vector<double>& v) {
    double s = 0;
    for (double x : v) s += x;
    return v.empty() ? 0.0 : s / static_cast<double>(v.size());
}

void fill_random(std::vector<uint8_t>& buf, uint64_t seed) {
    uint64_t x = seed;
    for (std::size_t i = 0; i < buf.size(); i += 8) {
        x ^= x << 13;
        x ^= x >> 7;
        x ^= x << 17;
        std::memcpy(&buf[i], &x, std::min<std::size_t>(8, buf.size() - i));
    }
}

const char* backend_name(memory::ScanBackend b) {
    switch (b) {
    case memory::ScanBackend::Scalar: return "scalar";
    case memory::ScanBackend::Sse2: return "sse2";
    case memory::ScanBackend::Avx2: return "avx2";
    case memory::ScanBackend::Auto: break;
    }
    return "auto";
}

// ---- pointer chain fixture -------------------------------------------------
// base (static-like root) -> L1 -> L2 -> L3 -> L4 (value at +0x18).
struct Node {
    uint64_t pad[2];
    void* next;    // +0x10
    int32_t value; // +0x18
};
constexpr std::ptrdiff_t kNext = 0x10;
constexpr std::ptrdiff_t kValue = 0x18;

struct ChainFixture {
    std::unique_ptr<Node> nodes[4];
    void* root{nullptr};
    ChainFixture() {
        for (auto& n : nodes) n = std::make_unique<Node>();
        for (int i = 0; i < 3; ++i) nodes[i]->next = nodes[i + 1].get();
        root = nodes[0].get();
    }
    // [[[[&root] + 0x10] + 0x10] + 0x10] + 0x18 : 4 dereferences.
    memory::PointerChain chain() const {
        return memory::PointerChain(reinterpret_cast<memory::Address>(&root), {kNext, kNext, kNext, kValue});
    }
    int32_t& value() { return nodes[3]->value; }
};

} // namespace

int main(int argc, char** argv) {
    fs::path out_dir = "out/bench_m5";
    bool quick = false;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--csv" && i + 1 < argc) out_dir = argv[++i];
        else if (a == "--quick") quick = true;
        else {
            std::fprintf(stderr, "usage: memory_hook_bench --csv <dir> [--quick]\n");
            return 2;
        }
    }
    ::SetThreadPriority(::GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    ::SetThreadAffinityMask(::GetCurrentThread(), 1ull << 2);

    std::vector<Row> rows;
    const bool has_avx2 = memory::PatternScanner::cpu_supports_avx2();
    std::printf("memory_hook_bench: AVX2 %s\n", has_avx2 ? "available" : "NOT available (avx2 rows fall back to sse2)");

    // ===================== pattern scan throughput ========================
    struct Sig {
        const char* name;
        const char* text;
    };
    const Sig sigs[] = {
        {"short_8B", "48 8B ?? ?? 89 5C 24 ??"},
        {"long_24B", "48 89 5C 24 ?? 57 48 83 EC ?? 48 8B ?? ?? ?? ?? ?? 48 33 C4 48 89 44 24"},
    };
    const memory::ScanBackend backends[] = {memory::ScanBackend::Scalar, memory::ScanBackend::Sse2,
                                            memory::ScanBackend::Avx2};
    for (const std::size_t mib : {std::size_t{16}, std::size_t{64}}) {
        std::vector<uint8_t> buf(mib << 20);
        fill_random(buf, 0x9E3779B97F4A7C15ull ^ mib);
        for (const Sig& sig : sigs) {
            auto pattern = memory::Pattern::compile(sig.text);
            if (!pattern) {
                std::fprintf(stderr, "pattern compile failed: %s\n", pattern.error().message.c_str());
                return 1;
            }
            // Plant one full match 4 KiB before the end (wildcards keep random bytes).
            std::vector<uint8_t> planted(buf.begin(), buf.end());
            const std::size_t at = buf.size() - 4096;
            for (std::size_t k = 0; k < pattern->size(); ++k) {
                if (pattern->mask()[k] == 0xFF) planted[at + k] = pattern->bytes()[k];
            }
            const int reps = quick ? 3 : (mib == 16 ? 21 : 11);
            double scalar_ms = 0.0;
            std::size_t expected_hits = SIZE_MAX;
            for (const memory::ScanBackend b : backends) {
                std::vector<std::size_t> hits;
                hits.reserve(16);
                std::vector<double> ms;
                memory::PatternScanner::find_in_buffer(planted, *pattern, 0, b, hits); // warm-up
                for (int r = 0; r < reps; ++r) {
                    hits.clear();
                    const auto t0 = Clock::now();
                    memory::PatternScanner::find_in_buffer(planted, *pattern, 0, b, hits);
                    ms.push_back(std::chrono::duration<double, std::milli>(Clock::now() - t0).count());
                }
                if (expected_hits == SIZE_MAX) expected_hits = hits.size();
                if (hits.size() != expected_hits || hits.empty() || hits.back() != at) {
                    std::fprintf(stderr, "kernel %s disagrees: %zu hits\n", backend_name(b), hits.size());
                    return 1;
                }
                Row row;
                row.scan = true;
                row.category = "scan";
                row.name = sig.name;
                row.backend = backend_name(b);
                row.buffer_mib = static_cast<double>(mib);
                row.pattern_bytes = static_cast<int>(pattern->size());
                row.iterations = reps;
                row.median_ms = pct(ms, 50);
                row.gib_s = (static_cast<double>(buf.size()) / (1024.0 * 1024.0 * 1024.0)) / (row.median_ms / 1000.0);
                if (b == memory::ScanBackend::Scalar) scalar_ms = row.median_ms;
                row.speedup = scalar_ms / row.median_ms;
                std::printf("scan %2zu MiB %-8s %-6s median %8.3f ms  %6.2f GiB/s  x%.2f\n", mib, sig.name,
                            row.backend.c_str(), row.median_ms, row.gib_s, row.speedup);
                rows.push_back(row);
            }
        }
    }

    // ===================== PointerChain::resolve ==========================
    memory::LocalMemoryAccessor mem;
    const int batches = quick ? 500 : 5000;
    {
        ChainFixture fx;
        const memory::PointerChain chain = fx.chain();
        auto check = chain.resolve(mem);
        if (!check || *check != reinterpret_cast<memory::Address>(&fx.value())) {
            std::fprintf(stderr, "chain fixture resolves incorrectly\n");
            return 1;
        }
        std::vector<double> ns;
        ns.reserve(batches);
        memory::Address sink = 0;
        for (int w = 0; w < 1000; ++w) sink ^= chain.resolve(mem).value_or(0);
        for (int b = 0; b < batches; ++b) {
            const auto t0 = Clock::now();
            for (int k = 0; k < kBatch; ++k) sink ^= chain.resolve(mem).value_or(0);
            ns.push_back(std::chrono::duration<double, std::nano>(Clock::now() - t0).count() / kBatch);
        }
        Row row;
        row.category = "chain";
        row.name = "pointer_chain_resolve_4lvl";
        row.iterations = batches * kBatch;
        row.p50_ns = pct(ns, 50);
        row.p95_ns = pct(ns, 95);
        row.p99_ns = pct(ns, 99);
        row.mean_ns = mean(ns);
        std::printf("chain resolve 4-level: p50 %.1f ns p95 %.1f ns p99 %.1f ns mean %.1f ns (sink %llx)\n",
                    row.p50_ns, row.p95_ns, row.p99_ns, row.mean_ns, static_cast<unsigned long long>(sink & 1));
        rows.push_back(row);
    }

    // ===================== MemoryWatcher::poll ============================
    for (const int n : {1, 16, 64}) {
        std::vector<std::unique_ptr<ChainFixture>> fixtures;
        memory::MemoryWatcher watcher(mem);
        uint64_t fired = 0;
        for (int i = 0; i < n; ++i) {
            fixtures.push_back(std::make_unique<ChainFixture>());
            const memory::WatchId id = watcher.add_watch(
                fixtures.back()->chain(), sizeof(int32_t),
                [&fired](memory::WatchId, std::span<const std::byte>, std::span<const std::byte>) { ++fired; });
            if (id == memory::kInvalidWatchId) return 1;
        }
        watcher.poll(); // baseline
        for (const bool changed : {false, true}) {
            const int poll_batches = quick ? 200 : (n == 64 ? 1500 : 4000);
            const int per = n == 64 ? 8 : kBatch;
            std::vector<double> ns;
            ns.reserve(poll_batches);
            fired = 0;
            for (int b = 0; b < poll_batches; ++b) {
                const auto t0 = Clock::now();
                for (int k = 0; k < per; ++k) {
                    if (changed) {
                        for (auto& f : fixtures) ++f->value();
                    }
                    watcher.poll();
                }
                ns.push_back(std::chrono::duration<double, std::nano>(Clock::now() - t0).count() / per);
            }
            const uint64_t expected = changed ? static_cast<uint64_t>(poll_batches) * per * n : 0;
            if (fired != expected) {
                std::fprintf(stderr, "watcher fired %llu callbacks, expected %llu\n",
                             static_cast<unsigned long long>(fired), static_cast<unsigned long long>(expected));
                return 1;
            }
            Row row;
            row.category = "watch";
            row.name = "memory_watcher_poll";
            row.watches = n;
            row.path = changed ? "changed" : "unchanged";
            row.iterations = poll_batches * per;
            row.p50_ns = pct(ns, 50);
            row.p95_ns = pct(ns, 95);
            row.p99_ns = pct(ns, 99);
            row.mean_ns = mean(ns);
            std::printf("watcher poll %2d watches %-9s: p50 %8.1f ns p95 %8.1f ns p99 %8.1f ns mean %8.1f ns\n", n,
                        row.path.c_str(), row.p50_ns, row.p95_ns, row.p99_ns, row.mean_ns);
            rows.push_back(row);
        }
    }

    // ===================== CSV ============================================
    std::error_code ec;
    fs::create_directories(out_dir, ec);
    const fs::path csv_path = out_dir / "memory_hook_bench.csv";
    std::ofstream csv(csv_path, std::ios::trunc);
    if (!csv) {
        std::fprintf(stderr, "cannot write %s\n", csv_path.string().c_str());
        return 1;
    }
    csv << "category,case,backend,buffer_mib,pattern_bytes,watches,path,iterations,median_ms,throughput_gib_s,"
           "speedup_vs_scalar,p50_ns,p95_ns,p99_ns,mean_ns\n";
    char line[512];
    for (const Row& r : rows) {
        if (r.scan) {
            std::snprintf(line, sizeof(line), "%s,%s,%s,%.0f,%d,,,%d,%.4f,%.3f,%.3f,,,,\n", r.category.c_str(),
                          r.name.c_str(), r.backend.c_str(), r.buffer_mib, r.pattern_bytes, r.iterations, r.median_ms,
                          r.gib_s, r.speedup);
        } else {
            std::snprintf(line, sizeof(line), "%s,%s,,,,%s,%s,%d,,,,%.2f,%.2f,%.2f,%.2f\n", r.category.c_str(),
                          r.name.c_str(), r.watches ? std::to_string(r.watches).c_str() : "", r.path.c_str(),
                          r.iterations, r.p50_ns, r.p95_ns, r.p99_ns, r.mean_ns);
        }
        csv << line;
    }
    std::printf("wrote %s (%zu rows)\n", csv_path.string().c_str(), rows.size());
    return 0;
}

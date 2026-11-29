// ue5_probe.dll - read-only real-engine probe for an unmodified UE5 game on
// DX11 or DX12, e.g. Jusant's ASC-Win64-Shipping.exe (M6; the packaged game
// ships only the D3D12 RHI). Frames come from hook_mode = dx11: the hooked
// IDXGISwapChain::Present lives in dxgi.dll and is shared by D3D11 and D3D12
// swap chains, so it also sees DX12 frames (then native_device is nullptr,
// because a D3D12 swap chain has no ID3D11Device).
//
// Engine-agnostic: the main module comes from GetModuleHandleW(nullptr), so the
// same DLL also probes other DXGI games, e.g. Devil May Cry 5's DevilMayCry5.exe
// (Capcom RE Engine, M7). The CSV also records where dinput8.dll / dxgi.dll /
// d3d12.dll / d3d11.dll were mapped from (a non-system dinput8.dll is typically
// a third-party loader such as REFramework; it is only reported, never touched).
//
// Never writes target memory and registers nothing on the StateSyncBus.
//
// on_attach() (bootstrap thread, no render-thread work):
//   * VAD profile: LocalMemoryAccessor::enumerate_regions() over committed
//     readable memory (image + private + mapped) -> region count, committed
//     MiB, main-module image MiB;
//   * picks 8 probe addresses in distinct VAD regions (2 in the main image,
//     6 in private read/write heap regions) and calibrates the TSC;
//   * starts one worker thread for the heavy one-shot measurements, so the
//     render thread is never blocked:
//       - SIMD signature scan of the main module's executable sections with
//         the generic x64 prologue "48 89 5C 24 ? 57 48 83 EC ?"
//         (scalar / sse2 / avx2: median ms, GiB/s, speedup, hit count; the
//         three hit counts must agree; when it matches fewer than
//         kMinPrologueHits times, the image is also scanned with the fallback
//         prologue "40 53 48 83 EC ?" (push rbx; sub rsp, imm8));
//       - read-cache ablation on the probe set: 2,000 read<uint64_t> with
//         clear_read_cache() before every read (VirtualQuery path) vs 2,000
//         cached reads (16-slot VAD region cache) -> p50/p95/p99/mean ns.
// on_game_tick(): counts frames with native_device != nullptr, records the
//   frame interval and runs a light read-only probe (16 cached reads over the
//   probe set, i.e. a simulated multi-level pointer monitor), timing it.
//   The probe set is a memory::AddressProbeSet: an address that fails
//   ctx.max_consecutive_failures times in a row (0 = never) is retired, and
//   the plugin's accessors use ctx.negative_cache_ttl_ms (0 = off), so a heap
//   block the game frees stops costing a VirtualQuery per frame.
// on_detach(): stops and joins the worker, writes the CSV, logs a summary.
//
// CSV output: %VESPERA_UE5_PROBE_CSV% if the probe process has it, otherwise
// <directory of vespera_runtime.dll>\ue5_probe_<pid>.csv (an already running
// game never sees environment variables set by the caller), otherwise %TEMP%.
// The CSV is written once when the worker finishes and again at detach.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <intrin.h>

#include "vespera/memory/accessor.hpp"
#include "vespera/memory/probe_set.hpp"
#include "vespera/memory/scanner.hpp"
#include "vespera/script/game_adapter.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <vector>

namespace {

using namespace vespera;
namespace fs = std::filesystem;

constexpr const char* kProloguePattern = "48 89 5C 24 ? 57 48 83 EC ?";
constexpr const char* kFallbackPattern = "40 53 48 83 EC ?";
constexpr std::size_t kMinPrologueHits = 1000;
constexpr std::size_t kProbeAddresses = 8;     // 2 image + 6 heap regions
constexpr std::size_t kAblationReads = 2000;
constexpr std::size_t kScanIterations = 5;
constexpr std::size_t kFrameReads = 16;
constexpr std::size_t kMaxFrameSamples = 1u << 16;
constexpr std::size_t kReadChunk = 4u << 20;

double percentile(std::vector<double> v, double p) {
    if (v.empty()) return 0.0;
    std::sort(v.begin(), v.end());
    const double rank = p / 100.0 * static_cast<double>(v.size() - 1);
    const auto lo = static_cast<std::size_t>(rank);
    const std::size_t hi = std::min(lo + 1, v.size() - 1);
    return v[lo] + (v[hi] - v[lo]) * (rank - static_cast<double>(lo));
}
double mean(const std::vector<double>& v) {
    if (v.empty()) return 0.0;
    double s = 0.0;
    for (double x : v) s += x;
    return s / static_cast<double>(v.size());
}

std::string utf8(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = ::WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<std::size_t>(n), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

fs::path module_path(HMODULE module) {
    std::wstring buf(MAX_PATH, L'\0');
    for (;;) {
        const DWORD n = ::GetModuleFileNameW(module, buf.data(), static_cast<DWORD>(buf.size()));
        if (n == 0) return {};
        if (n < buf.size()) {
            buf.resize(n);
            return fs::path(buf);
        }
        buf.resize(buf.size() * 2);
    }
}

fs::path csv_output_path() {
    wchar_t env[4096];
    const DWORD n = ::GetEnvironmentVariableW(L"VESPERA_UE5_PROBE_CSV", env, static_cast<DWORD>(std::size(env)));
    if (n > 0 && n < std::size(env)) return fs::path(std::wstring(env, n));
    const std::wstring name = L"ue5_probe_" + std::to_wstring(::GetCurrentProcessId()) + L".csv";
    if (HMODULE rt = ::GetModuleHandleW(L"vespera_runtime.dll"); rt != nullptr) {
        const fs::path p = module_path(rt);
        if (!p.empty()) return p.parent_path() / name;
    }
    std::error_code ec;
    return fs::temp_directory_path(ec) / name;
}

// Where a well-known module was mapped from; system = inside GetSystemDirectoryW().
struct ModuleOrigin {
    const char* key{""};
    bool loaded{false};
    bool system{false};
    std::string path;
};

ModuleOrigin module_origin(const wchar_t* file, const char* key) {
    ModuleOrigin o;
    o.key = key;
    HMODULE m = ::GetModuleHandleW(file);
    if (m == nullptr) return o;
    o.loaded = true;
    const fs::path p = module_path(m);
    o.path = utf8(p.wstring());
    std::replace(o.path.begin(), o.path.end(), ',', ';'); // keep the CSV note a single field
    wchar_t sys[MAX_PATH];
    const UINT n = ::GetSystemDirectoryW(sys, MAX_PATH);
    if (n > 0 && n < MAX_PATH) {
        const std::wstring dir = p.parent_path().wstring();
        o.system = ::CompareStringOrdinal(dir.c_str(), -1, std::wstring(sys, n).c_str(), -1, TRUE) == CSTR_EQUAL;
    }
    return o;
}

struct ScanRow {
    memory::ScanBackend requested{memory::ScanBackend::Scalar};
    memory::ScanBackend actual{memory::ScanBackend::Scalar};
    double median_ms{0.0};
    double gib_s{0.0};
    std::size_t hits{0};
};
struct LatencyRow {
    double p50{0.0}, p95{0.0}, p99{0.0}, mean{0.0};
    std::size_t ok{0}, failed{0};
};

const char* backend_name(memory::ScanBackend b) {
    switch (b) {
        case memory::ScanBackend::Scalar: return "scalar";
        case memory::ScanBackend::Sse2: return "sse2";
        case memory::ScanBackend::Avx2: return "avx2";
        default: return "auto";
    }
}

class Ue5ProbeAdapter final : public script::IGameAdapter {
public:
    std::string_view name() const noexcept override { return "ue5_probe (C++, read-only)"; }

    Result<void> on_attach(script::AdapterContext& ctx) override {
        try {
            ctx_ = &ctx;
            csv_path_ = csv_output_path();
            HMODULE main_module = ::GetModuleHandleW(nullptr);
            module_name_ = utf8(module_path(main_module).filename().wstring());
            d3d12_loaded_ = ::GetModuleHandleW(L"d3d12.dll") != nullptr;
            d3d11_loaded_ = ::GetModuleHandleW(L"d3d11.dll") != nullptr;
            origins_ = {module_origin(L"dinput8.dll", "dinput8"), module_origin(L"dxgi.dll", "dxgi"),
                        module_origin(L"d3d12.dll", "d3d12"), module_origin(L"d3d11.dll", "d3d11")};

            negative_ttl_ms_ = ctx.negative_cache_ttl_ms;
            max_failures_ = ctx.max_consecutive_failures;
            probe_mem_.set_negative_cache_ttl_ms(negative_ttl_ms_);
            frame_mem_.set_negative_cache_ttl_ms(negative_ttl_ms_);

            auto image = probe_mem_.get_module_region("");
            if (!image) return make_error(image.code(), "main module region: " + image.error().message);
            image_ = *image;
            profile_vad();
            pick_probe_addresses();
            if (probe_set_.empty()) return make_error(ErrorCode::NotFound, "no readable probe addresses found");
            calibrate_tsc();
            frame_set_ = memory::AddressProbeSet(probe_set_, max_failures_);

            frame_interval_ms_.reserve(kMaxFrameSamples);
            frame_probe_ns_.reserve(kMaxFrameSamples);
            frame_callback_ns_.reserve(kMaxFrameSamples);
            for (std::size_t i = 0; i < kFrameReads; ++i) {
                (void)frame_mem_.read<uint64_t>(probe_set_[i % probe_set_.size()]); // warm the frame cache
            }

            log("ue5_probe attached: module={} image={:.1f} MiB vad_regions={} committed={:.1f} MiB probes={} heap_candidates={} "
                "csv='{}'",
                module_name_, mib(image_.size), vad_regions_, committed_mib_, probe_set_.size(), heap_candidates_,
                utf8(csv_path_.wstring()));
            log("ue5_probe memory: negative_cache_ttl_ms={} max_consecutive_failures={}", negative_ttl_ms_, max_failures_);
            for (const ModuleOrigin& o : origins_) {
                log("ue5_probe module {}: loaded={} system={} path='{}'", o.key, o.loaded ? 1 : 0, o.system ? 1 : 0, o.path);
            }
            worker_ = std::thread([this] { run_measurements(); });
            return ok();
        } catch (...) {
            ctx_ = nullptr;
            return make_error(ErrorCode::InternalError, "ue5_probe on_attach failed");
        }
    }

    void on_game_tick(const hook::FrameContext& frame) override {
        const uint64_t t0 = __rdtsc();
        frames_.fetch_add(1, std::memory_order_relaxed);
        if (frame.native_device != nullptr) device_frames_.fetch_add(1, std::memory_order_relaxed);
        const bool record = frame_probe_ns_.size() < kMaxFrameSamples;
        if (record && frame.frame_index > 0 && frame.delta_seconds > 0.0) {
            frame_interval_ms_.push_back(frame.delta_seconds * 1000.0);
        }
        // Simulated multi-level pointer monitor: 16 cached read-only loads over
        // the active probe addresses (circuit breaker retires dead ones).
        const uint64_t p0 = __rdtsc();
        const memory::AddressProbeSet::Round round = frame_set_.read_round(frame_mem_, kFrameReads);
        const uint64_t p1 = __rdtsc();
        sink_ ^= round.checksum;
        if (round.failures != 0) frame_read_failures_.fetch_add(round.failures, std::memory_order_relaxed);
        if (round.retired_now != 0) {
            log("ue5_probe breaker: retired {} probe address(es) after {} consecutive failures (frame {}, active {}/{})",
                round.retired_now, max_failures_, frames_.load(std::memory_order_relaxed), frame_set_.active_count(),
                frame_set_.size());
        }
        if (record) {
            frame_probe_ns_.push_back(static_cast<double>(p1 - p0) * ns_per_tick_);
            frame_callback_ns_.push_back(static_cast<double>(__rdtsc() - t0) * ns_per_tick_);
        }
    }

    void on_detach() override {
        if (ctx_ == nullptr) return;
        stop_.store(true, std::memory_order_release);
        if (worker_.joinable()) worker_.join();
        write_csv(true);
        const uint64_t frames = frames_.load();
        log("ue5_probe detached: frames={} device_frames={} fps={:.1f} mspf={:.3f} probe_p50={:.0f} ns "
            "callback_p50={:.0f} ns measurements={} csv='{}'",
            frames, device_frames_.load(), fps(), percentile(frame_interval_ms_, 50.0),
            percentile(frame_probe_ns_, 50.0), percentile(frame_callback_ns_, 50.0),
            measured_.load() ? "complete" : "incomplete", utf8(csv_path_.wstring()));
        ctx_ = nullptr;
    }

    ~Ue5ProbeAdapter() override {
        stop_.store(true, std::memory_order_release);
        if (worker_.joinable()) worker_.join();
    }

private:
    template <typename... Args>
    void log(spdlog::format_string_t<Args...> fmt, Args&&... args) {
        if (ctx_ && ctx_->logger) ctx_->logger->info(fmt, std::forward<Args>(args)...);
    }
    static double mib(std::size_t bytes) { return static_cast<double>(bytes) / (1024.0 * 1024.0); }
    bool stopping() const noexcept { return stop_.load(std::memory_order_acquire); }

    double fps() const {
        const double m = mean(frame_interval_ms_);
        return m > 0.0 ? 1000.0 / m : 0.0;
    }

    void profile_vad() {
        memory::RegionFilter filter;
        filter.include_mapped = true;
        if (auto regions = probe_mem_.enumerate_regions(filter)) {
            vad_regions_ = regions->size();
            std::size_t total = 0;
            for (const auto& r : *regions) total += r.size;
            committed_mib_ = mib(total);
        }
    }

    void pick_probe_addresses() {
        // Image: the PE header page + the middle of one non-executable data section.
        probe_set_.push_back(image_.base);
        memory::RegionFilter in_image;
        in_image.include_private = false;
        in_image.range_begin = image_.base;
        in_image.range_end = image_.end();
        if (auto regions = probe_mem_.enumerate_regions(in_image)) {
            for (const auto& r : *regions) {
                if (!memory::has_protect(r.protect_mask, memory::MemoryProtect::Execute) && r.base != image_.base &&
                    r.size >= 0x1000) {
                    probe_set_.push_back(r.base + ((r.size / 2) & ~static_cast<std::size_t>(7)));
                    break;
                }
            }
        }
        // Heaps: 6 private read/write regions spread over the address space.
        memory::RegionFilter heap;
        heap.required_protect = memory::MemoryProtect::Read | memory::MemoryProtect::Write;
        heap.include_image = false;
        heap.min_size = 16 * 1024;
        if (auto regions = probe_mem_.enumerate_regions(heap); regions && !regions->empty()) {
            heap_candidates_ = regions->size();
            const std::size_t want = kProbeAddresses - probe_set_.size();
            const std::size_t n = regions->size();
            for (std::size_t i = 0; i < want && i < n; ++i) {
                const auto& r = (*regions)[std::min(n - 1, ((2 * i + 1) * n) / (2 * want))]; // bucket midpoints
                const memory::Address a = r.base + ((r.size / 2) & ~static_cast<std::size_t>(7));
                if (std::find(probe_set_.begin(), probe_set_.end(), a) == probe_set_.end()) probe_set_.push_back(a);
            }
        }
        // Keep only addresses that are readable right now.
        std::vector<memory::Address> readable;
        for (memory::Address a : probe_set_) {
            if (probe_mem_.read<uint64_t>(a)) readable.push_back(a);
        }
        probe_set_ = std::move(readable);
        image_probes_ = static_cast<std::size_t>(
            std::count_if(probe_set_.begin(), probe_set_.end(), [this](memory::Address a) { return image_.contains(a); }));
    }

    void calibrate_tsc() {
        LARGE_INTEGER f{}, q0{}, q1{};
        ::QueryPerformanceFrequency(&f);
        ::QueryPerformanceCounter(&q0);
        const uint64_t t0 = __rdtsc();
        ::Sleep(25);
        ::QueryPerformanceCounter(&q1);
        const uint64_t t1 = __rdtsc();
        const double ns = static_cast<double>(q1.QuadPart - q0.QuadPart) * 1e9 / static_cast<double>(f.QuadPart);
        ns_per_tick_ = t1 > t0 ? ns / static_cast<double>(t1 - t0) : 1.0;
    }

    // ---- worker thread ------------------------------------------------------
    void run_measurements() noexcept {
        try {
            if (!measure_scan()) return;
            if (!measure_read_cache()) return;
            measured_.store(true, std::memory_order_release);
            log("ue5_probe measurements complete: exec={:.1f} MiB scan scalar={:.2f} sse2={:.2f} avx2={:.2f} GiB/s "
                "hits={}/{}/{} (consistent={}); read uncached p50={:.0f} ns cached p50={:.0f} ns speedup={:.1f}x",
                mib(exec_bytes_), scan_[0].gib_s, scan_[1].gib_s, scan_[2].gib_s, scan_[0].hits, scan_[1].hits,
                scan_[2].hits, hits_consistent() ? "yes" : "NO", uncached_.p50, cached_.p50,
                cached_.p50 > 0.0 ? uncached_.p50 / cached_.p50 : 0.0);
            if (has_alt_scan_) {
                log("ue5_probe fallback prologue '{}' (primary hits < {}): scalar={:.2f} sse2={:.2f} avx2={:.2f} GiB/s "
                    "hits={}/{}/{}",
                    kFallbackPattern, kMinPrologueHits, scan_alt_[0].gib_s, scan_alt_[1].gib_s, scan_alt_[2].gib_s,
                    scan_alt_[0].hits, scan_alt_[1].hits, scan_alt_[2].hits);
            }
            write_csv(false);
        } catch (...) {
            log("ue5_probe: measurement worker failed");
        }
    }

    static bool consistent(const std::array<ScanRow, 3>& s) { return s[0].hits == s[1].hits && s[1].hits == s[2].hits; }
    bool hits_consistent() const { return consistent(scan_) && (!has_alt_scan_ || consistent(scan_alt_)); }

    bool measure_scan() {
        memory::RegionFilter exec;
        exec.required_protect = memory::MemoryProtect::Read | memory::MemoryProtect::Execute;
        exec.include_private = false;
        exec.range_begin = image_.base;
        exec.range_end = image_.end();
        auto regions = probe_mem_.enumerate_regions(exec);
        if (!regions) return false;
        std::vector<std::vector<uint8_t>> buffers;
        for (const auto& r : *regions) {
            std::vector<uint8_t> buf(r.size, 0);
            for (std::size_t off = 0; off < r.size; off += kReadChunk) {
                if (stopping()) return false;
                const std::size_t len = std::min(kReadChunk, r.size - off);
                auto span = std::as_writable_bytes(std::span<uint8_t>(buf.data() + off, len));
                if (!probe_mem_.read_bytes(r.base + off, span)) ++unreadable_chunks_;
            }
            exec_bytes_ += r.size;
            buffers.push_back(std::move(buf));
        }
        if (!scan_pattern(kProloguePattern, buffers, scan_)) return false;
        if (scan_[0].hits < kMinPrologueHits) {
            if (!scan_pattern(kFallbackPattern, buffers, scan_alt_)) return false;
            has_alt_scan_ = true;
        }
        return true;
    }

    bool scan_pattern(const char* text, const std::vector<std::vector<uint8_t>>& buffers, std::array<ScanRow, 3>& rows) {
        auto pattern = memory::Pattern::compile(text);
        if (!pattern) return false;
        std::vector<std::size_t> out;
        out.reserve(1u << 20);
        const std::array<memory::ScanBackend, 3> backends{memory::ScanBackend::Scalar, memory::ScanBackend::Sse2,
                                                          memory::ScanBackend::Avx2};
        for (std::size_t b = 0; b < backends.size(); ++b) {
            std::vector<double> ms;
            for (std::size_t it = 0; it < kScanIterations; ++it) {
                if (stopping()) return false;
                std::size_t hits = 0;
                const auto t0 = std::chrono::steady_clock::now();
                for (const auto& buf : buffers) {
                    out.clear();
                    hits += memory::PatternScanner::find_in_buffer(buf, *pattern, 0, backends[b], out);
                }
                ms.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
                rows[b].hits = hits;
            }
            rows[b].requested = backends[b];
            rows[b].actual = memory::PatternScanner::resolve_backend(backends[b]);
            rows[b].median_ms = percentile(ms, 50.0);
            rows[b].gib_s = rows[b].median_ms > 0.0
                                ? static_cast<double>(exec_bytes_) / (1024.0 * 1024.0 * 1024.0) / (rows[b].median_ms / 1000.0)
                                : 0.0;
        }
        return true;
    }

    bool measure_read_cache() {
        memory::LocalMemoryAccessor acc; // private cache: never disturbs the frame probe
        std::vector<double> uncached, cached;
        uncached.reserve(kAblationReads);
        cached.reserve(kAblationReads);
        auto one = [&](memory::Address a, std::vector<double>& out, LatencyRow& row) {
            const uint64_t t0 = __rdtsc();
            auto v = acc.read<uint64_t>(a);
            const uint64_t t1 = __rdtsc();
            out.push_back(static_cast<double>(t1 - t0) * ns_per_tick_);
            if (v) { ++row.ok; sink_ ^= *v; } else { ++row.failed; }
        };
        for (std::size_t i = 0; i < kAblationReads; ++i) {
            if ((i & 63u) == 0 && stopping()) return false;
            acc.clear_read_cache();
            one(probe_set_[i % probe_set_.size()], uncached, uncached_);
        }
        acc.clear_read_cache();
        for (memory::Address a : probe_set_) (void)acc.read<uint64_t>(a); // warm all slots
        const uint64_t hits_before = acc.read_cache_hits();
        for (std::size_t i = 0; i < kAblationReads; ++i) {
            if ((i & 63u) == 0 && stopping()) return false;
            one(probe_set_[i % probe_set_.size()], cached, cached_);
        }
        cached_hits_ = acc.read_cache_hits() - hits_before;
        auto fill = [](LatencyRow& r, const std::vector<double>& v) {
            r.p50 = percentile(v, 50.0);
            r.p95 = percentile(v, 95.0);
            r.p99 = percentile(v, 99.0);
            r.mean = mean(v);
        };
        fill(uncached_, uncached);
        fill(cached_, cached);
        return true;
    }

    // ---- CSV -----------------------------------------------------------------
    void write_csv(bool final_write) {
        std::lock_guard lock(csv_mutex_);
        try {
            std::ofstream f(csv_path_, std::ios::trunc);
            if (!f) {
                log("ue5_probe: cannot write '{}'", utf8(csv_path_.wstring()));
                return;
            }
            char line[1024];
            f << "record,case,backend,iterations,median_ms,throughput_gib_s,speedup_vs_scalar,hits,p50_ns,p95_ns,"
                 "p99_ns,mean_ns,value,unit,note\n";
            auto row = [&](const char* fmt, auto... args) {
                std::snprintf(line, sizeof(line), fmt, args...);
                f << line << '\n';
            };
            const unsigned pid = ::GetCurrentProcessId();
            row("config,negative_cache_ttl_ms,,,,,,,,,,,%u,ms,0 = negative cache off", negative_ttl_ms_);
            row("config,max_consecutive_failures,,,,,,,,,,,%u,failures,0 = probe circuit breaker off", max_failures_);
            row("process,vad_region_count,,,,,,,,,,,%zu,regions,pid=%u module=%s", vad_regions_, pid, module_name_.c_str());
            row("process,committed_mib,,,,,,,,,,,%.3f,MiB,committed readable image+private+mapped", committed_mib_);
            row("process,image_mib,,,,,,,,,,,%.3f,MiB,base=0x%llx", mib(image_.size),
                static_cast<unsigned long long>(image_.base));
            row("process,graphics_api,,,,,,,,,,,%d,d3d_version,d3d12_loaded=%d d3d11_loaded=%d (12 when d3d12.dll is mapped)",
                d3d12_loaded_ ? 12 : 11, d3d12_loaded_ ? 1 : 0, d3d11_loaded_ ? 1 : 0);
            for (const ModuleOrigin& o : origins_) {
                // Observed at on_attach, i.e. after injection: vespera_runtime.dll itself imports d3d11.dll.
                const bool own_import = std::string_view(o.key) == "d3d11";
                row("process,module_%s,,,,,,,,,,,%d,loaded,system=%d third_party=%d path=%s%s", o.key, o.loaded ? 1 : 0,
                    o.system ? 1 : 0, (o.loaded && !o.system) ? 1 : 0, o.loaded ? o.path.c_str() : "-",
                    own_import ? " (after injection; vespera_runtime.dll imports d3d11.dll)" : "");
            }
            const bool done = measured_.load(std::memory_order_acquire);
            if (done) {
                row("process,exec_mib,,,,,,,,,,,%.3f,MiB,executable image sections scanned unreadable_chunks=%zu",
                    mib(exec_bytes_), unreadable_chunks_);
                auto scan_rows = [&](const char* name, const char* pat, const std::array<ScanRow, 3>& rows) {
                    for (const ScanRow& s : rows) {
                        row("scan,%s,%s,%zu,%.4f,%.4f,%.3f,%zu,,,,,,,pattern=\"%s\" actual=%s consistent=%d", name,
                            backend_name(s.requested), kScanIterations, s.median_ms, s.gib_s,
                            s.median_ms > 0.0 ? rows[0].median_ms / s.median_ms : 0.0, s.hits, pat,
                            backend_name(s.actual), consistent(rows) ? 1 : 0);
                    }
                };
                scan_rows("x64_prologue", kProloguePattern, scan_);
                if (has_alt_scan_) scan_rows("x64_prologue_fallback", kFallbackPattern, scan_alt_);
                const double speedup = cached_.p50 > 0.0 ? uncached_.p50 / cached_.p50 : 0.0;
                row("read_cache,uncached_virtualquery,,%zu,,,,,%.1f,%.1f,%.1f,%.1f,%zu,reads_ok,failed=%zu probes=%zu "
                    "(image=%zu heap=%zu)",
                    kAblationReads, uncached_.p50, uncached_.p95, uncached_.p99, uncached_.mean, uncached_.ok,
                    uncached_.failed, probe_set_.size(), image_probes_, probe_set_.size() - image_probes_);
                row("read_cache,cached_16slot,,%zu,,,,,%.1f,%.1f,%.1f,%.1f,%zu,reads_ok,failed=%zu cache_hits=%llu",
                    kAblationReads, cached_.p50, cached_.p95, cached_.p99, cached_.mean, cached_.ok, cached_.failed,
                    static_cast<unsigned long long>(cached_hits_));
                row("read_cache,speedup_p50,,,,,,,,,,,%.3f,x,uncached_p50/cached_p50 (mean ratio %.3f)", speedup,
                    cached_.mean > 0.0 ? uncached_.mean / cached_.mean : 0.0);
            }
            if (final_write) {
                const uint64_t frames = frames_.load();
                const uint64_t dev = device_frames_.load();
                row("frame,frames,,,,,,,,,,,%llu,frames,", static_cast<unsigned long long>(frames));
                row("frame,native_device_pct,,,,,,,,,,,%.3f,%%,device_frames=%llu (ID3D11Device per Present; 0 is expected on DX12)",
                    frames > 0 ? 100.0 * static_cast<double>(dev) / static_cast<double>(frames) : 0.0,
                    static_cast<unsigned long long>(dev));
                row("frame,fps,,,,,,,,,,,%.3f,fps,from Present delta_seconds", fps());
                row("frame,mspf,,%zu,,,,,%.1f,%.1f,%.1f,%.1f,%.4f,ms,frame interval quantiles in ns; value = p50 ms",
                    frame_interval_ms_.size(), percentile(frame_interval_ms_, 50.0) * 1e6,
                    percentile(frame_interval_ms_, 95.0) * 1e6, percentile(frame_interval_ms_, 99.0) * 1e6,
                    mean(frame_interval_ms_) * 1e6, percentile(frame_interval_ms_, 50.0));
                row("frame,probe_16_reads,,%zu,,,,,%.1f,%.1f,%.1f,%.1f,%llu,read_failures,%zu reads per frame cache_hits=%llu cache_misses=%llu",
                    frame_probe_ns_.size(), percentile(frame_probe_ns_, 50.0), percentile(frame_probe_ns_, 95.0),
                    percentile(frame_probe_ns_, 99.0), mean(frame_probe_ns_),
                    static_cast<unsigned long long>(frame_read_failures_.load()), kFrameReads,
                    static_cast<unsigned long long>(frame_mem_.read_cache_hits()),
                    static_cast<unsigned long long>(frame_mem_.read_cache_misses()));
                row("frame,cache_hit_valid,,,,,,,,,,,%llu,reads,served by a Valid 16-slot span",
                    static_cast<unsigned long long>(frame_mem_.read_cache_hits()));
                row("frame,cache_hit_negative,,,,,,,,,,,%llu,reads,refused by an unexpired Invalid span (no VirtualQuery)",
                    static_cast<unsigned long long>(frame_mem_.read_cache_negative_hits()));
                row("frame,cache_miss_vq,,,,,,,,,,,%llu,reads,validated with VirtualQuery",
                    static_cast<unsigned long long>(frame_mem_.read_cache_misses()));
                std::string retired;
                for (std::size_t i = 0; i < frame_set_.size(); ++i) {
                    if (!frame_set_.retired(i)) continue;
                    char a[32];
                    std::snprintf(a, sizeof(a), "%s0x%llx", retired.empty() ? "" : " ",
                                  static_cast<unsigned long long>(frame_set_.address(i)));
                    retired += a;
                }
                row("frame,retired_addrs,,,,,,,,,,,%zu,addresses,active=%zu/%zu max_consecutive_failures=%u retired=%s",
                    frame_set_.retired_count(), frame_set_.active_count(), frame_set_.size(), max_failures_,
                    retired.empty() ? "-" : retired.c_str());
                row("frame,adapter_callback,,%zu,,,,,%.1f,%.1f,%.1f,%.1f,,ns,ue5_probe on_game_tick cost",
                    frame_callback_ns_.size(), percentile(frame_callback_ns_, 50.0),
                    percentile(frame_callback_ns_, 95.0), percentile(frame_callback_ns_, 99.0),
                    mean(frame_callback_ns_));
                row("frame,measurements,,,,,,,,,,,%d,complete,", done ? 1 : 0);
            }
        } catch (...) {
            // CSV output is best effort; never unwind into the runtime
        }
    }

    script::AdapterContext* ctx_{nullptr};
    memory::LocalMemoryAccessor probe_mem_; // bootstrap + worker thread
    memory::LocalMemoryAccessor frame_mem_; // render thread only
    uint32_t negative_ttl_ms_{memory::LocalMemoryAccessor::kDefaultNegativeCacheTtlMs};
    uint32_t max_failures_{0};
    fs::path csv_path_;
    std::string module_name_;
    bool d3d12_loaded_{false};
    bool d3d11_loaded_{false};
    std::array<ModuleOrigin, 4> origins_{};
    memory::MemoryRegion image_{};
    std::size_t vad_regions_{0};
    double committed_mib_{0.0};
    std::vector<memory::Address> probe_set_;
    std::size_t image_probes_{0};
    std::size_t heap_candidates_{0};
    double ns_per_tick_{1.0};

    std::thread worker_;
    std::atomic<bool> stop_{false};
    std::atomic<bool> measured_{false};
    std::mutex csv_mutex_;
    std::size_t exec_bytes_{0};
    std::size_t unreadable_chunks_{0};
    std::array<ScanRow, 3> scan_{};
    std::array<ScanRow, 3> scan_alt_{};
    bool has_alt_scan_{false};
    LatencyRow uncached_{}, cached_{};
    uint64_t cached_hits_{0};
    std::atomic<uint64_t> sink_{0};

    // render thread
    std::atomic<uint64_t> frames_{0};
    std::atomic<uint64_t> device_frames_{0};
    std::atomic<uint64_t> frame_read_failures_{0};
    memory::AddressProbeSet frame_set_;
    std::vector<double> frame_interval_ms_;
    std::vector<double> frame_probe_ns_;
    std::vector<double> frame_callback_ns_;
};

} // namespace

VESPERA_EXPORT_ADAPTER(Ue5ProbeAdapter)

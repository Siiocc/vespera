// safe_read_stress - two controlled, game-free experiments on the safe-read path.
//
//   safe_read_stress --mode guard --csv <dir> [--quick]   -> guard_race_stress.csv
//   safe_read_stress --mode period --csv <dir> [--quick]  -> guard_period_sweep.csv
//   safe_read_stress --mode vq    --csv <dir> [--quick]   -> virtualquery_cost_sweep.csv
//
// guard: a host thread repeatedly arms a PAGE_GUARD tripwire on a page and
// then touches it itself, exactly as an engine or runtime would use a guard
// page (stack probes, write watches). Reader threads concurrently read the
// same page through one of several safe-read implementations. Two failure
// modes are counted per host cycle:
//   * missed tripwire : the host touched its armed page and saw no guard fault
//                       (a reader consumed the one-shot guard and had not yet
//                       re-armed it);
//   * spurious fault  : the host disarmed the page, touched it, and still saw
//                       a guard fault (a reader re-armed a guard the host had
//                       already removed).
// Every successful reader value is also checked against the page contents.
// Readers either hammer the page without pause, or read in 16-read bursts at
// a 300 FPS frame cadence (the shape of a real per-frame probe).
//
// vq: what makes VirtualQuery expensive? Two factors are varied independently
// of any engine:
//   * vad_count  : the process is grown to N reserved allocations (one VAD
//                  each, 4 KiB committed), optionally with background threads
//                  churning VirtualAlloc/VirtualFree;
//   * run_length : each target address sits at the start of a committed,
//                  touched region of L bytes. VirtualQuery reports RegionSize,
//                  so it walks the page tables forward over the whole run of
//                  identically-protected resident pages.
// A reader performs W reads per sample over W fixed addresses, either with a
// VirtualQuery check before every read or through LocalMemoryAccessor's
// 16-slot region cache; W=64 exceeds the cache capacity.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <psapi.h>

#include "seh_probe.h"
#include "vespera/memory/accessor.hpp"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;
using namespace vespera;

namespace {

// ---------------------------------------------------------------- utilities

double qpc_freq() {
    LARGE_INTEGER f{};
    ::QueryPerformanceFrequency(&f);
    return static_cast<double>(f.QuadPart);
}

int64_t qpc_now() {
    LARGE_INTEGER t{};
    ::QueryPerformanceCounter(&t);
    return t.QuadPart;
}

struct XorShift {
    uint64_t s;
    uint64_t next() {
        s ^= s << 13;
        s ^= s >> 7;
        s ^= s << 17;
        return s;
    }
};

void spin_for_ticks(int64_t ticks) {
    const int64_t end = qpc_now() + ticks;
    while (qpc_now() < end) {
        YieldProcessor();
    }
}

double pct(std::vector<double>& v, double p) {
    if (v.empty()) return 0.0;
    std::sort(v.begin(), v.end());
    const double rank = p / 100.0 * static_cast<double>(v.size() - 1);
    const auto lo = static_cast<std::size_t>(rank);
    const std::size_t hi = std::min(lo + 1, v.size() - 1);
    return v[lo] + (v[hi] - v[lo]) * (rank - static_cast<double>(lo));
}

double mean_of(const std::vector<double>& v) {
    if (v.empty()) return 0.0;
    double s = 0;
    for (double x : v) s += x;
    return s / static_cast<double>(v.size());
}

bool mbi_readable(const MEMORY_BASIC_INFORMATION& mbi) {
    if (mbi.State != MEM_COMMIT) return false;
    if ((mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0) return false;
    const DWORD base = mbi.Protect & 0xFFu;
    return base == PAGE_READONLY || base == PAGE_READWRITE || base == PAGE_WRITECOPY ||
           base == PAGE_EXECUTE_READ || base == PAGE_EXECUTE_READWRITE || base == PAGE_EXECUTE_WRITECOPY;
}

// Same re-arm rule as LocalMemoryAccessor (used by the uncached baseline).
void rearm_guard(const void* addr) {
    MEMORY_BASIC_INFORMATION mbi{};
    if (::VirtualQuery(addr, &mbi, sizeof(mbi)) == 0 || mbi.State != MEM_COMMIT ||
        (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0) {
        return;
    }
    DWORD old = 0;
    ::VirtualProtect(const_cast<void*>(addr), 1, mbi.Protect | PAGE_GUARD, &old);
}

// ----------------------------------------------------------- guard experiment

enum class Reader { None, SehOnly, VqPerRead, Vespera, VesperaTtl0, VesperaTtl1, VesperaTtl10, Sentinel };

const char* reader_name(Reader r) {
    switch (r) {
    case Reader::None: return "no_reader";
    case Reader::SehOnly: return "seh_only";
    case Reader::VqPerRead: return "vq_per_read_rearm";
    case Reader::Vespera: return "vespera_cache_ttl100";
    case Reader::VesperaTtl0: return "vespera_cache_ttl0";
    case Reader::VesperaTtl1: return "vespera_cache_ttl1";
    case Reader::VesperaTtl10: return "vespera_cache_ttl10";
    case Reader::Sentinel: return "vespera_sentinel";
    }
    return "?";
}

enum class Pacing { Hammer, Frame300 };

const char* pacing_name(Pacing p) { return p == Pacing::Hammer ? "hammer" : "frame300"; }

struct ReaderStats {
    uint64_t reads{0}, ok{0}, guard_faults{0}, refusals{0}, wrong_values{0};
};

struct GuardRow {
    Reader reader{};
    Pacing pacing{};
    int readers{0}, trial{0}, cycles{0};
    uint64_t armed_hits{0}, missed{0}, spurious{0}, other_faults{0};
    ReaderStats rs{};
    double elapsed_s{0};
};

constexpr uint32_t kPattern = 0x5EC0A000u;
constexpr std::size_t kReadOffset = 64;

void reader_loop(Reader kind, Pacing pacing, const memory::LocalMemoryAccessor* acc, uint8_t* page,
                 const std::atomic<bool>* stop, ReaderStats* out) {
    ReaderStats s;
    const int64_t frame_ticks = static_cast<int64_t>(qpc_freq() / 300.0);
    int64_t next_frame = qpc_now();
    int in_burst = 0;
    const auto* target = reinterpret_cast<const volatile unsigned int*>(page + kReadOffset);
    const uint32_t expected = kPattern + static_cast<uint32_t>(kReadOffset / 4);
    while (!stop->load(std::memory_order_relaxed)) {
        if (pacing == Pacing::Frame300 && in_burst == 16) {
            next_frame += frame_ticks;
            while (qpc_now() < next_frame && !stop->load(std::memory_order_relaxed)) std::this_thread::yield();
            in_burst = 0;
            continue;
        }
        ++in_burst;
        ++s.reads;
        uint32_t v = 0;
        bool ok = false;
        switch (kind) {
        case Reader::None: break;
        case Reader::SehOnly: {
            unsigned long code = 0;
            unsigned int tmp = 0;
            ok = srs_seh_read_u32(target, &tmp, &code) != 0;
            v = tmp;
            if (!ok && code == STATUS_GUARD_PAGE_VIOLATION) ++s.guard_faults;
            break;
        }
        case Reader::VqPerRead: {
            MEMORY_BASIC_INFORMATION mbi{};
            if (::VirtualQuery(const_cast<const unsigned int*>(target), &mbi, sizeof(mbi)) == 0 || !mbi_readable(mbi)) {
                break;
            }
            unsigned long code = 0;
            unsigned int tmp = 0;
            ok = srs_seh_read_u32(target, &tmp, &code) != 0;
            v = tmp;
            if (!ok && code == STATUS_GUARD_PAGE_VIOLATION) {
                ++s.guard_faults;
                rearm_guard(const_cast<const unsigned int*>(target));
            }
            break;
        }
        case Reader::Vespera:
        case Reader::VesperaTtl0:
        case Reader::VesperaTtl1:
        case Reader::VesperaTtl10:
        case Reader::Sentinel: {
            auto r = acc->read<uint32_t>(reinterpret_cast<memory::Address>(target));
            if (r) {
                ok = true;
                v = r.value();
            } else if (r.error().message.rfind("access violation", 0) == 0) {
                ++s.guard_faults; // the accessor consumed a guard and re-armed it
            }
            break;
        }
        }
        if (ok) {
            ++s.ok;
            if (v != expected) ++s.wrong_values;
        } else if (kind != Reader::None) {
            ++s.refusals;
        }
        if (kind == Reader::None) std::this_thread::yield();
    }
    // Refusals counted above include guard faults; keep them disjoint.
    s.refusals -= std::min(s.refusals, s.guard_faults);
    *out = s;
}

GuardRow run_guard_trial(Reader kind, Pacing pacing, int readers, int trial, int cycles, int64_t max_hold_ticks,
                         int64_t period_ticks = 0) {
    GuardRow row;
    row.reader = kind;
    row.pacing = pacing;
    row.readers = readers;
    row.trial = trial;
    row.cycles = cycles;

    auto* page = static_cast<uint8_t*>(::VirtualAlloc(nullptr, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    if (page == nullptr) {
        std::fprintf(stderr, "VirtualAlloc failed\n");
        std::exit(2);
    }
    auto* words = reinterpret_cast<uint32_t*>(page);
    for (uint32_t i = 0; i < 1024; ++i) words[i] = kPattern + i;

    auto acc = std::make_unique<memory::LocalMemoryAccessor>();
    // Negative-cache TTL knob (millisecond resolution, QPC-based expiry). The
    // vespera_cache_* readers are the plain region cache (guard sentinels off,
    // the ablation baseline); vespera_sentinel is the shipped default.
    acc->set_guard_sentinels(kind == Reader::Sentinel);
    if (kind == Reader::VesperaTtl0) acc->set_negative_cache_ttl_ms(0);
    if (kind == Reader::VesperaTtl1) acc->set_negative_cache_ttl_ms(1);
    if (kind == Reader::VesperaTtl10) acc->set_negative_cache_ttl_ms(10);

    std::atomic<bool> stop{false};
    std::vector<ReaderStats> stats(static_cast<std::size_t>(readers));
    std::vector<std::thread> threads;
    if (kind != Reader::None) {
        for (int i = 0; i < readers; ++i) {
            threads.emplace_back(reader_loop, kind, pacing, acc.get(), page, &stop, &stats[static_cast<std::size_t>(i)]);
        }
    }

    XorShift rng{0x9E3779B97F4A7C15ull ^ (static_cast<uint64_t>(trial) << 32) ^ static_cast<uint64_t>(readers) ^
                 (pacing == Pacing::Frame300 ? 0xF00Dull : 0ull)};
    const auto* probe = reinterpret_cast<const volatile unsigned char*>(page + kReadOffset);
    const int64_t t0 = qpc_now();
    int64_t next_cycle = t0;
    for (int c = 0; c < cycles; ++c) {
        if (period_ticks > 0) { // host toggles once per period and leaves the page untouched in between
            next_cycle += period_ticks;
            const int64_t ms_ticks = static_cast<int64_t>(qpc_freq() / 1000.0);
            while (next_cycle - qpc_now() > 2 * ms_ticks) ::Sleep(1);
            while (qpc_now() < next_cycle) YieldProcessor();
        }
        DWORD old = 0;
        ::VirtualProtect(page, 4096, PAGE_READWRITE | PAGE_GUARD, &old); // arm
        spin_for_ticks(static_cast<int64_t>(rng.next() % static_cast<uint64_t>(max_hold_ticks + 1)));
        const unsigned long armed = srs_host_probe(probe); // host expects exactly one guard fault
        if (armed == STATUS_GUARD_PAGE_VIOLATION) {
            ++row.armed_hits;
        } else if (armed == 0) {
            ++row.missed;
        } else {
            ++row.other_faults;
        }
        ::VirtualProtect(page, 4096, PAGE_READWRITE, &old); // disarm
        spin_for_ticks(static_cast<int64_t>(rng.next() % static_cast<uint64_t>(max_hold_ticks + 1)));
        const unsigned long disarmed = srs_host_probe(probe); // host expects no fault
        if (disarmed == STATUS_GUARD_PAGE_VIOLATION) {
            ++row.spurious;
        } else if (disarmed != 0) {
            ++row.other_faults;
        }
    }
    row.elapsed_s = static_cast<double>(qpc_now() - t0) / qpc_freq();
    stop.store(true);
    for (auto& t : threads) t.join();
    for (const auto& s : stats) {
        row.rs.reads += s.reads;
        row.rs.ok += s.ok;
        row.rs.guard_faults += s.guard_faults;
        row.rs.refusals += s.refusals;
        row.rs.wrong_values += s.wrong_values;
    }
    acc.reset();
    ::VirtualFree(page, 0, MEM_RELEASE);
    return row;
}

int run_guard(const fs::path& dir, bool quick) {
    const int trials = quick ? 2 : 5;
    const int64_t max_hold = static_cast<int64_t>(qpc_freq() * 20e-6); // up to 20 us per phase
    const Reader kinds[] = {Reader::None,         Reader::SehOnly, Reader::VqPerRead,
                            Reader::VesperaTtl0,  Reader::VesperaTtl1, Reader::VesperaTtl10,
                            Reader::Vespera,      Reader::Sentinel};
    const int reader_counts[] = {1, 4};

    std::vector<GuardRow> rows;
    for (Pacing pacing : {Pacing::Hammer, Pacing::Frame300}) {
    // Frame-paced readers touch the page rarely; run more host cycles (~2 s).
    const int cycles = pacing == Pacing::Hammer ? (quick ? 2000 : 20000) : (quick ? 8000 : 80000);
    for (Reader k : kinds) {
        for (int n : reader_counts) {
            if (k == Reader::None && (n != 1 || pacing != Pacing::Hammer)) continue;
            for (int t = 1; t <= trials; ++t) {
                GuardRow r = run_guard_trial(k, pacing, n, t, cycles, max_hold);
                std::printf("guard %-8s %-21s readers=%d trial=%d  missed=%6llu spurious=%6llu other=%llu  reads=%9llu "
                            "faults=%7llu refused=%9llu wrong=%llu  %.2fs\n",
                            pacing_name(pacing), reader_name(k), n, t, static_cast<unsigned long long>(r.missed),
                            static_cast<unsigned long long>(r.spurious), static_cast<unsigned long long>(r.other_faults),
                            static_cast<unsigned long long>(r.rs.reads),
                            static_cast<unsigned long long>(r.rs.guard_faults),
                            static_cast<unsigned long long>(r.rs.refusals),
                            static_cast<unsigned long long>(r.rs.wrong_values), r.elapsed_s);
                rows.push_back(r);
            }
        }
    }
    }

    const fs::path path = dir / "guard_race_stress.csv";
    std::ofstream csv(path, std::ios::trunc);
    if (!csv) {
        std::fprintf(stderr, "cannot write %s\n", path.string().c_str());
        return 1;
    }
    csv << "pacing,reader,readers,trial,cycles,armed_hits,tripwire_missed,spurious_faults,other_faults,miss_rate_ppm,"
           "spurious_rate_ppm,reader_reads,reader_ok,reader_guard_faults,reader_refusals,reader_wrong_values,"
           "reader_ok_ratio,misses_per_reader_fault,elapsed_s\n";
    for (const auto& r : rows) {
        char line[512];
        const double ok_ratio = r.rs.reads ? static_cast<double>(r.rs.ok) / static_cast<double>(r.rs.reads) : 0.0;
        const double miss_per_fault =
            r.rs.guard_faults ? static_cast<double>(r.missed) / static_cast<double>(r.rs.guard_faults) : 0.0;
        std::snprintf(line, sizeof(line),
                      "%s,%s,%d,%d,%d,%llu,%llu,%llu,%llu,%.3f,%.3f,%llu,%llu,%llu,%llu,%llu,%.6f,%.4f,%.4f\n",
                      pacing_name(r.pacing), reader_name(r.reader), r.readers, r.trial, r.cycles,
                      static_cast<unsigned long long>(r.armed_hits), static_cast<unsigned long long>(r.missed),
                      static_cast<unsigned long long>(r.spurious), static_cast<unsigned long long>(r.other_faults),
                      1e6 * static_cast<double>(r.missed) / r.cycles, 1e6 * static_cast<double>(r.spurious) / r.cycles,
                      static_cast<unsigned long long>(r.rs.reads), static_cast<unsigned long long>(r.rs.ok),
                      static_cast<unsigned long long>(r.rs.guard_faults),
                      static_cast<unsigned long long>(r.rs.refusals),
                      static_cast<unsigned long long>(r.rs.wrong_values), ok_ratio, miss_per_fault, r.elapsed_s);
        csv << line;
    }
    std::printf("wrote %s (%zu rows)\n", path.string().c_str(), rows.size());
    return 0;
}

// period: the same host cycle, but issued once per period P instead of
// back to back. Real hosts toggle guard pages rarely (stack guards move only
// when a stack grows; write watches change per GC or per checkpoint), so this
// sweeps P from 0.1 ms to 200 ms with 4 frame-paced readers and measures how
// read availability and missed tripwires depend on the ratio TTL / P.
int run_period(const fs::path& dir, bool quick) {
    const int trials = quick ? 1 : 3;
    const double duration_s = quick ? 0.5 : 4.0;
    const int min_cycles = quick ? 5 : 20;
    const int64_t max_hold = static_cast<int64_t>(qpc_freq() * 20e-6);
    const double periods_ms[] = {0.1, 0.5, 2.0, 10.0, 50.0, 200.0};
    const Reader kinds[] = {Reader::SehOnly,     Reader::VqPerRead,    Reader::VesperaTtl0, Reader::VesperaTtl1,
                            Reader::VesperaTtl10, Reader::Vespera,     Reader::Sentinel};
    struct PeriodRow {
        double period_ms;
        GuardRow g;
    };
    std::vector<PeriodRow> rows;
    for (double pm : periods_ms) {
        const int cycles = std::max(min_cycles, static_cast<int>(duration_s * 1000.0 / pm));
        const auto period_ticks = static_cast<int64_t>(qpc_freq() * pm / 1000.0);
        for (Reader k : kinds) {
            for (int t = 1; t <= trials; ++t) {
                GuardRow r = run_guard_trial(k, Pacing::Frame300, 4, t, cycles, max_hold, period_ticks);
                std::printf("period %7.1fms %-21s trial=%d cycles=%6d missed=%6llu spurious=%llu reads=%8llu ok=%.4f "
                            "wrong=%llu %.2fs\n",
                            pm, reader_name(k), t, cycles, static_cast<unsigned long long>(r.missed),
                            static_cast<unsigned long long>(r.spurious), static_cast<unsigned long long>(r.rs.reads),
                            r.rs.reads ? static_cast<double>(r.rs.ok) / static_cast<double>(r.rs.reads) : 0.0,
                            static_cast<unsigned long long>(r.rs.wrong_values), r.elapsed_s);
                rows.push_back({pm, r});
            }
        }
    }
    const fs::path path = dir / "guard_period_sweep.csv";
    std::ofstream csv(path, std::ios::trunc);
    if (!csv) {
        std::fprintf(stderr, "cannot write %s\n", path.string().c_str());
        return 1;
    }
    csv << "period_ms,reader,readers,trial,cycles,armed_hits,tripwire_missed,spurious_faults,other_faults,reader_reads,"
           "reader_ok,reader_guard_faults,reader_refusals,reader_wrong_values,reader_ok_ratio,elapsed_s\n";
    for (const auto& pr : rows) {
        const GuardRow& r = pr.g;
        char line[512];
        std::snprintf(line, sizeof(line), "%.1f,%s,%d,%d,%d,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%.6f,%.4f\n",
                      pr.period_ms, reader_name(r.reader), r.readers, r.trial, r.cycles,
                      static_cast<unsigned long long>(r.armed_hits), static_cast<unsigned long long>(r.missed),
                      static_cast<unsigned long long>(r.spurious), static_cast<unsigned long long>(r.other_faults),
                      static_cast<unsigned long long>(r.rs.reads), static_cast<unsigned long long>(r.rs.ok),
                      static_cast<unsigned long long>(r.rs.guard_faults),
                      static_cast<unsigned long long>(r.rs.refusals),
                      static_cast<unsigned long long>(r.rs.wrong_values),
                      r.rs.reads ? static_cast<double>(r.rs.ok) / static_cast<double>(r.rs.reads) : 0.0, r.elapsed_s);
        csv << line;
    }
    std::printf("wrote %s (%zu rows)\n", path.string().c_str(), rows.size());
    return 0;
}

// ------------------------------------------------------------- VAD experiment

constexpr std::size_t kReserve = 64 * 1024;

std::size_t count_vads() {
    std::set<const void*> bases;
    SYSTEM_INFO si{};
    ::GetSystemInfo(&si);
    auto cursor = reinterpret_cast<const uint8_t*>(si.lpMinimumApplicationAddress);
    const auto end = reinterpret_cast<const uint8_t*>(si.lpMaximumApplicationAddress);
    while (cursor < end) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (::VirtualQuery(cursor, &mbi, sizeof(mbi)) == 0) break;
        if (mbi.State != MEM_FREE) bases.insert(mbi.AllocationBase);
        const auto next = static_cast<const uint8_t*>(mbi.BaseAddress) + mbi.RegionSize;
        if (next <= cursor) break;
        cursor = next;
    }
    return bases.size();
}

void churn_loop(const std::atomic<bool>* stop, std::atomic<uint64_t>* ops) {
    std::vector<void*> pool(64, nullptr);
    std::size_t i = 0;
    uint64_t local = 0;
    while (!stop->load(std::memory_order_relaxed)) {
        void*& slot = pool[i];
        if (slot != nullptr) {
            ::VirtualFree(slot, 0, MEM_RELEASE);
            slot = nullptr;
        }
        slot = ::VirtualAlloc(nullptr, kReserve, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (slot != nullptr) static_cast<volatile uint8_t*>(slot)[0] = 1;
        i = (i + 1) % pool.size();
        local += 2;
    }
    for (void* p : pool) {
        if (p != nullptr) ::VirtualFree(p, 0, MEM_RELEASE);
    }
    ops->fetch_add(local);
}

struct VqRow {
    std::string factor, path;
    std::size_t target_vads{0}, measured_vads{0}, region_kib{0};
    int churn_threads{0}, working_set{0}, samples{0};
    double p50{0}, p95{0}, p99{0}, mean{0}, max{0};
    double cache_miss_ratio{-1};
    double churn_ops_per_s{0};
};

enum class VqPath { VirtualQueryPerRead, RegionCache, PageQueryPerRead };

// Page-granular check used by the guard sentinels: QueryWorkingSetEx on the
// touched page, VirtualQuery only when the page is not reported resident.
bool page_query_readable(const void* p) {
    PSAPI_WORKING_SET_EX_INFORMATION w{};
    w.VirtualAddress = const_cast<void*>(p);
    if (::K32QueryWorkingSetEx(::GetCurrentProcess(), &w, sizeof(w)) != 0 && w.VirtualAttributes.Valid != 0) {
        const DWORD prot = static_cast<DWORD>(w.VirtualAttributes.Win32Protection);
        if ((prot & (PAGE_GUARD | PAGE_NOACCESS)) == 0 && (prot & 0xEEu) != 0) return true;
    }
    MEMORY_BASIC_INFORMATION mbi{};
    return ::VirtualQuery(p, &mbi, sizeof(mbi)) != 0 && mbi_readable(mbi);
}

VqRow measure_cell(const std::vector<const unsigned int*>& targets, int churn, VqPath path, int samples) {
    const bool cached = path == VqPath::RegionCache;
    VqRow row;
    row.churn_threads = churn;
    row.working_set = static_cast<int>(targets.size());
    row.samples = samples;
    row.path = cached ? "vespera_cache" : (path == VqPath::PageQueryPerRead ? "page_query_per_read" : "vq_per_read");

    std::atomic<bool> stop{false};
    std::atomic<uint64_t> churn_ops{0};
    std::vector<std::thread> churners;
    for (int i = 0; i < churn; ++i) churners.emplace_back(churn_loop, &stop, &churn_ops);

    memory::LocalMemoryAccessor acc;
    const double ns_per_tick = 1e9 / qpc_freq();
    const double w = static_cast<double>(targets.size());
    std::vector<double> per_read_ns;
    per_read_ns.reserve(static_cast<std::size_t>(samples));
    volatile uint64_t sink = 0;
    const int warmup = std::max(50, samples / 20);
    const int64_t t_start = qpc_now();
    for (int s = -warmup; s < samples; ++s) {
        uint64_t acc_sum = 0;
        const int64_t t0 = qpc_now();
        for (const unsigned int* p : targets) {
            if (cached) {
                auto r = acc.read<uint32_t>(reinterpret_cast<memory::Address>(p));
                if (r) acc_sum += r.value();
            } else if (path == VqPath::PageQueryPerRead) {
                if (page_query_readable(p)) {
                    unsigned int v = 0;
                    unsigned long code = 0;
                    if (srs_seh_read_u32(p, &v, &code) != 0) acc_sum += v;
                }
            } else {
                MEMORY_BASIC_INFORMATION mbi{};
                if (::VirtualQuery(p, &mbi, sizeof(mbi)) != 0 && mbi_readable(mbi)) {
                    unsigned int v = 0;
                    unsigned long code = 0;
                    if (srs_seh_read_u32(p, &v, &code) != 0) acc_sum += v;
                }
            }
        }
        const int64_t t1 = qpc_now();
        sink = sink + acc_sum;
        if (s >= 0) per_read_ns.push_back(static_cast<double>(t1 - t0) * ns_per_tick / w);
    }
    const double elapsed = static_cast<double>(qpc_now() - t_start) / qpc_freq();
    stop.store(true);
    for (auto& t : churners) t.join();

    row.mean = mean_of(per_read_ns);
    row.max = per_read_ns.empty() ? 0.0 : *std::max_element(per_read_ns.begin(), per_read_ns.end());
    row.p50 = pct(per_read_ns, 50);
    row.p95 = pct(per_read_ns, 95);
    row.p99 = pct(per_read_ns, 99);
    if (cached) {
        const double h = static_cast<double>(acc.read_cache_hits());
        const double m = static_cast<double>(acc.read_cache_misses());
        row.cache_miss_ratio = (h + m) > 0 ? m / (h + m) : 0.0;
    }
    row.churn_ops_per_s = churn ? static_cast<double>(churn_ops.load()) / elapsed : 0.0;
    return row;
}

void print_row(const VqRow& r) {
    std::printf("vq %-10s vads=%6zu (measured %6zu) region=%7zu KiB churn=%d W=%2d %-13s p50 %11.1f ns  p99 %11.1f ns"
                "  mean %11.1f ns  miss %.3f\n",
                r.factor.c_str(), r.target_vads, r.measured_vads, r.region_kib, r.churn_threads, r.working_set,
                r.path.c_str(), r.p50, r.p99, r.mean, r.cache_miss_ratio);
}

int run_vq(const fs::path& dir, bool quick) {
    std::vector<VqRow> rows;

    // Factor 1: VAD count (small 4 KiB committed regions), allocator churn, working set.
    {
        const std::vector<std::size_t> sizes = quick ? std::vector<std::size_t>{256, 4096}
                                                     : std::vector<std::size_t>{256, 1024, 4096, 16384, 65536};
        const int samples = quick ? 2000 : 20000;
        std::vector<uint8_t*> regions;
        for (std::size_t n : sizes) {
            while (regions.size() < n) {
                auto* base = static_cast<uint8_t*>(::VirtualAlloc(nullptr, kReserve, MEM_RESERVE, PAGE_NOACCESS));
                if (base == nullptr || ::VirtualAlloc(base, 4096, MEM_COMMIT, PAGE_READWRITE) == nullptr) {
                    std::fprintf(stderr, "allocation failed at %zu regions\n", regions.size());
                    return 2;
                }
                reinterpret_cast<uint32_t*>(base + 128)[0] = static_cast<uint32_t>(regions.size());
                regions.push_back(base);
            }
            const std::size_t measured = count_vads();
            for (int churn : {0, 4}) {
                for (int w : {16, 64}) {
                    std::vector<const unsigned int*> targets;
                    const std::size_t count = regions.size();
                    const auto ws = static_cast<std::size_t>(w);
                    for (std::size_t i = 0; i < ws; ++i) {
                        const std::size_t idx = std::min(i * count / ws + count / (2 * ws), count - 1);
                        targets.push_back(reinterpret_cast<const unsigned int*>(regions[idx] + 128));
                    }
                    for (VqPath vp : {VqPath::VirtualQueryPerRead, VqPath::RegionCache}) {
                        VqRow r = measure_cell(targets, churn, vp, samples);
                        r.factor = "vad_count";
                        r.target_vads = n;
                        r.measured_vads = measured;
                        r.region_kib = 4;
                        print_row(r);
                        rows.push_back(r);
                    }
                }
            }
        }
        for (uint8_t* p : regions) ::VirtualFree(p, 0, MEM_RELEASE);
    }

    // Factor 2: resident run length after the queried address (W = 16 regions of L bytes, touched).
    {
        const std::vector<std::size_t> lengths_kib = quick ? std::vector<std::size_t>{4, 1024, 16384}
                                                           : std::vector<std::size_t>{4, 64, 1024, 16384, 65536};
        for (std::size_t kib : lengths_kib) {
            const std::size_t bytes = kib * 1024;
            std::vector<uint8_t*> regions;
            std::vector<const unsigned int*> targets;
            for (int i = 0; i < 16; ++i) {
                auto* base = static_cast<uint8_t*>(::VirtualAlloc(nullptr, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
                if (base == nullptr) {
                    std::fprintf(stderr, "allocation of %zu KiB failed\n", kib);
                    return 2;
                }
                for (std::size_t off = 0; off < bytes; off += 4096) base[off] = 1; // make every page resident
                reinterpret_cast<uint32_t*>(base + 128)[0] = static_cast<uint32_t>(i);
                regions.push_back(base);
                targets.push_back(reinterpret_cast<const unsigned int*>(base + 128)); // start: full forward walk
            }
            const std::size_t measured = count_vads();
            // Cost per VirtualQuery grows with L; keep each cell around a few seconds.
            const int samples = quick ? 500 : (kib >= 16384 ? 1000 : (kib >= 1024 ? 5000 : 20000));
            for (VqPath vp : {VqPath::VirtualQueryPerRead, VqPath::RegionCache, VqPath::PageQueryPerRead}) {
                VqRow r = measure_cell(targets, 0, vp, samples);
                r.factor = "run_length";
                r.target_vads = 16;
                r.measured_vads = measured;
                r.region_kib = kib;
                print_row(r);
                rows.push_back(r);
            }
            for (uint8_t* p : regions) ::VirtualFree(p, 0, MEM_RELEASE);
        }
    }

    const fs::path path = dir / "virtualquery_cost_sweep.csv";
    std::ofstream csv(path, std::ios::trunc);
    if (!csv) {
        std::fprintf(stderr, "cannot write %s\n", path.string().c_str());
        return 1;
    }
    csv << "factor,target_vads,measured_vads,region_kib,churn_threads,working_set,path,samples,p50_ns,p95_ns,p99_ns,"
           "mean_ns,max_ns,cache_miss_ratio,churn_ops_per_s\n";
    for (const auto& r : rows) {
        char line[512];
        std::snprintf(line, sizeof(line), "%s,%zu,%zu,%zu,%d,%d,%s,%d,%.2f,%.2f,%.2f,%.2f,%.2f,%.5f,%.0f\n",
                      r.factor.c_str(), r.target_vads, r.measured_vads, r.region_kib, r.churn_threads, r.working_set,
                      r.path.c_str(), r.samples, r.p50, r.p95, r.p99, r.mean, r.max, r.cache_miss_ratio,
                      r.churn_ops_per_s);
        csv << line;
    }
    std::printf("wrote %s (%zu rows)\n", path.string().c_str(), rows.size());
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    fs::path dir = ".";
    std::string mode;
    bool quick = false;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--csv" && i + 1 < argc) {
            dir = argv[++i];
        } else if (a == "--mode" && i + 1 < argc) {
            mode = argv[++i];
        } else if (a == "--quick") {
            quick = true;
        } else {
            std::fprintf(stderr, "usage: safe_read_stress --mode guard|period|vq --csv <dir> [--quick]\n");
            return 1;
        }
    }
    std::error_code ec;
    fs::create_directories(dir, ec);
    if (mode == "guard") return run_guard(dir, quick);
    if (mode == "period") return run_period(dir, quick);
    if (mode == "vq") return run_vq(dir, quick);
    std::fprintf(stderr, "usage: safe_read_stress --mode guard|period|vq --csv <dir> [--quick]\n");
    return 1;
}

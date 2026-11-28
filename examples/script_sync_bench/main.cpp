// script_sync_bench - Vespera M3 paper benchmarks.
//
//   script_sync_bench --csv out/bench_m3 [--trials 50] [--frames 600] [--reloads 20]
//
// scene_barrier_eval.csv   3-node (host + 2 clients) StateSyncBus barrier on a
//                          simulated-clock LoopbackHub (deterministic, seeded),
//                          with concurrent 60 Hz Unreliable state traffic.
// script_overhead.csv      Per-frame cost of the same workload (4-offset pointer
//                          chain + read + MemoryWatcher poll + publish_local_state)
//                          in a native IGameAdapter DLL vs a Lua/sol2 adapter,
//                          plus consecutive hot-reload latency of each.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "sample_host_block.hpp"

#include "vespera/hook/hook_manager.hpp"
#include "vespera/memory/accessor.hpp"
#include "vespera/memory/watcher.hpp"
#include "vespera/net/loopback_transport.hpp"
#include "vespera/net/net_bridge.hpp"
#include "vespera/net/sync_bus.hpp"
#include "vespera/script/lua_host.hpp"
#include "vespera/script/plugin_loader.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <vector>

using namespace vespera;
using namespace vespera::net;
namespace fs = std::filesystem;

namespace {
SampleHostBlock g_block; // read by the native adapter DLL through the export below
}
extern "C" __declspec(dllexport) SampleHostBlock* vespera_sample_host_block() { return &g_block; }

namespace {

// ===========================================================================
// Simulated 3-node cluster
// ===========================================================================
struct Node {
    std::unique_ptr<NetBridge> bridge;
    std::unique_ptr<StateSyncBus> bus;
    bool frozen{false};
    bool dead{false};
    bool hang{false};
    uint64_t load_delay_us{0};
    std::optional<std::pair<uint64_t, uint32_t>> pending_load;
    int commits{0};
    int aborts{0};
};

class Cluster {
public:
    std::shared_ptr<LoopbackHub> hub = LoopbackHub::create(LoopbackClock::Simulated);
    std::vector<std::unique_ptr<Node>> nodes; // [0] = host
    uint32_t flood_key{fnv1a_32("bench.state")};

    bool build(const LinkProfile& link, uint32_t timeout_ms, uint64_t seed) {
        TransportConfig cfg;
        cfg.port = 0;
        cfg.channel_count = 2;
        uint16_t port = 0;
        for (int i = 0; i < 3; ++i) {
            LinkProfile p = link;
            p.seed = seed * 1000003ull + static_cast<uint64_t>(i) * 7919ull + 1;
            auto t = std::make_unique<LoopbackTransport>(hub, p);
            if (i == 0) {
                if (!t->start_host(cfg)) return false;
                port = t->bound_port();
            } else if (!t->connect(std::to_string(port))) {
                return false;
            }
            auto n = std::make_unique<Node>();
            NetBridgeConfig bcfg;
            bcfg.pump_on_game_thread = true;
            n->bridge = std::make_unique<NetBridge>(std::move(t), bcfg);
            if (!n->bridge->start()) return false;
            StateSyncConfig scfg;
            scfg.transition_timeout_ms = timeout_ms;
            scfg.clock = [h = hub] { return h->now_us(); };
            n->bus = std::make_unique<StateSyncBus>(*n->bridge, scfg);
            Node* raw = n.get();
            LoopbackHub* h = hub.get();
            n->bus->add_scene_listener([raw, h](const SceneChangeEvent& ev) {
                if (ev.kind == SceneChangeEvent::Kind::Begin) {
                    if (raw->hang) return;
                    if (raw->load_delay_us == 0) {
                        (void)raw->bus->mark_local_scene_loaded(ev.scene_id);
                    } else {
                        raw->pending_load = std::make_pair(h->now_us() + raw->load_delay_us, ev.scene_id);
                    }
                } else if (ev.kind == SceneChangeEvent::Kind::Committed) {
                    ++raw->commits;
                } else {
                    ++raw->aborts;
                    raw->pending_load.reset();
                }
            });
            nodes.push_back(std::move(n));
        }
        return run_until([&] {
            return nodes[0]->bus->online_peers() == 2 && nodes[1]->bus->online_peers() == 1 &&
                   nodes[2]->bus->online_peers() == 1;
        }, 2'000'000);
    }

    void step() {
        const uint64_t now = hub->now_us();
        const bool flood = (now / 1000) % 16 == 0; // ~60 Hz
        for (auto& n : nodes) {
            if (n->frozen || n->dead) continue;
            if (n->pending_load && now >= n->pending_load->first) {
                const uint32_t scene = n->pending_load->second;
                n->pending_load.reset();
                (void)n->bus->mark_local_scene_loaded(scene);
            }
            if (flood) {
                std::array<std::byte, 32> state{};
                (void)n->bus->publish_local_state(flood_key, state, SendFlags::Unreliable);
            }
            n->bus->tick_game_thread();
        }
        hub->advance_us(1000);
    }

    template <typename Pred>
    bool run_until(Pred pred, uint64_t max_us) {
        const uint64_t deadline = hub->now_us() + max_us;
        while (hub->now_us() < deadline) {
            if (pred()) return true;
            step();
        }
        return pred();
    }

    bool live_in_world() const {
        for (const auto& n : nodes) {
            if (!n->frozen && !n->dead && n->bus->scene_state() != SceneSyncState::InWorld) return false;
        }
        return true;
    }

    uint64_t stale_total() const {
        uint64_t s = 0;
        for (const auto& n : nodes) s += n->bus->metrics().stale_epoch_dropped;
        return s;
    }
};

enum class Fault { None, Disconnect, TimeoutAbort };

struct Scenario {
    std::string name;
    LinkProfile link;
    uint64_t client_load_us[2];
    bool random_loads;
    Fault fault;
};

struct BarrierRow {
    std::string scenario;
    int trials{0};
    int committed{0};
    int aborted{0};
    int deadlocks{0};
    int recovery_commits{0};
    LatencySummary conv;
    uint64_t stale{0};
};

BarrierRow run_scenario(const Scenario& sc, int trials) {
    BarrierRow row;
    row.scenario = sc.name;
    row.trials = trials;
    std::vector<double> conv;
    constexpr uint64_t kDeadlockUs = 30'000'000;
    const uint32_t timeout_ms = sc.fault == Fault::TimeoutAbort ? 2000 : 10'000;
    for (int t = 0; t < trials; ++t) {
        Cluster c;
        if (!c.build(sc.link, timeout_ms, static_cast<uint64_t>(t) + 1)) {
            ++row.deadlocks;
            continue;
        }
        std::mt19937_64 rng(static_cast<uint64_t>(t) * 31 + 17);
        c.nodes[0]->load_delay_us = 20'000;
        for (int i = 0; i < 2; ++i) {
            c.nodes[1 + i]->load_delay_us =
                sc.random_loads ? std::uniform_int_distribution<uint64_t>{30'000, 150'000}(rng) : sc.client_load_us[i];
        }
        Node& victim = *c.nodes[2];
        if (sc.fault == Fault::Disconnect) victim.hang = true;
        if (sc.fault == Fault::TimeoutAbort) {
            victim.frozen = true;     // hung game thread
            victim.load_delay_us = 0; // ...that loads instantly once it wakes up
        }
        // Let a few frames of state traffic flow before the transition.
        c.run_until([] { return false; }, 50'000);

        const uint32_t scene = static_cast<uint32_t>(t + 1);
        const uint64_t t0 = c.hub->now_us();
        if (!c.nodes[0]->bus->begin_scene_transition(scene)) {
            ++row.deadlocks;
            continue;
        }
        bool killed = false;
        const bool settled = c.run_until([&] {
            const uint64_t elapsed = c.hub->now_us() - t0;
            if (sc.fault == Fault::Disconnect && !killed && elapsed >= 100'000) {
                victim.bridge->transport().shutdown(); // drops out mid-transition
                victim.dead = true;
                killed = true;
            }
            const Node& host = *c.nodes[0];
            return (host.commits + host.aborts) > 0 && c.live_in_world();
        }, kDeadlockUs);
        if (!settled) {
            ++row.deadlocks;
            continue;
        }
        conv.push_back(static_cast<double>(c.hub->now_us() - t0));
        if (c.nodes[0]->commits > 0) ++row.committed; else ++row.aborted;

        if (sc.fault == Fault::TimeoutAbort) {
            // Wake the hung client (it emits a stale SceneReady for the aborted
            // epoch), then retry: the next epoch must commit on all 3 nodes.
            c.run_until([&] { return c.hub->now_us() - t0 >= 3'000'000; }, 3'000'000);
            victim.frozen = false;
            c.run_until([&] { return c.live_in_world() && victim.aborts > 0; }, 1'000'000);
            if (c.nodes[0]->bus->begin_scene_transition(scene + 1000) &&
                c.run_until([&] {
                    return c.nodes[0]->commits == 1 && c.nodes[1]->commits == 1 && c.nodes[2]->commits == 1 &&
                           c.live_in_world();
                }, kDeadlockUs)) {
                ++row.recovery_commits;
            } else {
                ++row.deadlocks;
            }
        }
        row.stale += c.stale_total();
    }
    row.conv = summarize_samples(conv.data(), conv.size());
    return row;
}

// ===========================================================================
// Script overhead: native DLL adapter vs Lua adapter
// ===========================================================================
struct Chain {
    alignas(8) std::array<std::byte, 0x100> l0{}, l1{}, l2{}, l3{};
    alignas(8) std::array<std::byte, 16> slot{};
    static constexpr std::array<int64_t, 4> kOffsets{0x48, 0x10, 0x28, 0x14};
    Chain() {
        std::byte* p0 = l0.data();
        std::byte* p1 = l1.data();
        std::byte* p2 = l2.data();
        std::byte* p3 = l3.data();
        std::memcpy(slot.data(), &p0, 8);
        std::memcpy(l0.data() + 0x48, &p1, 8);
        std::memcpy(l1.data() + 0x10, &p2, 8);
        std::memcpy(l2.data() + 0x28, &p3, 8);
        set(100);
    }
    uint64_t base() const { return reinterpret_cast<uint64_t>(slot.data()); }
    void set(int32_t v) { std::memcpy(l3.data() + 0x14, &v, 4); }
};

constexpr const char* kLuaAdapter = R"(
local chain = vespera.pointer_chain.absolute(CHAIN_BASE, { OFF1, OFF2, OFF3, OFF4 })
local KEY = PUBLISH_KEY
watch_hits = 0
vespera.watch(chain, 4, function(id, old, new) watch_hits = watch_hits + 1 end)
vespera.on_tick(function(frame, dt)
    local addr = chain:resolve()
    if not addr then return end
    last_value = vespera.memory.read_i32(addr)
    vespera.watch.poll()
    vespera.sync.publish_u32(KEY, last_value)
end)
)";

struct OverheadRow {
    std::string adapter;
    int frames{0};
    LatencySummary tick;
    double mean_us{0};
    int reloads{0};
    LatencySummary reload_ms; // values in milliseconds
    bool workload_ok{false};
};

double elapsed_us(std::chrono::steady_clock::time_point a, std::chrono::steady_clock::time_point b) {
    return std::chrono::duration<double, std::micro>(b - a).count();
}

struct OverheadEnv {
    std::shared_ptr<LoopbackHub> hub = LoopbackHub::create();
    std::unique_ptr<NetBridge> host_bridge;
    std::unique_ptr<NetBridge> peer_bridge;
    std::unique_ptr<StateSyncBus> host_bus;
    std::unique_ptr<StateSyncBus> peer_bus;
    memory::LocalMemoryAccessor memory;
    hook::HookManager hooks;
    std::unique_ptr<memory::MemoryWatcher> watcher;
    std::unique_ptr<Chain> chain = std::make_unique<Chain>();
    std::unique_ptr<script::AdapterContext> ctx;
    uint64_t peer_updates{0};

    bool init() {
        TransportConfig cfg;
        cfg.port = 0;
        cfg.channel_count = 2;
        auto ht = std::make_unique<LoopbackTransport>(hub);
        auto pt = std::make_unique<LoopbackTransport>(hub);
        if (!ht->start_host(cfg) || !pt->connect(std::to_string(ht->bound_port()))) return false;
        NetBridgeConfig bcfg;
        bcfg.pump_on_game_thread = true;
        host_bridge = std::make_unique<NetBridge>(std::move(ht), bcfg);
        peer_bridge = std::make_unique<NetBridge>(std::move(pt), bcfg);
        if (!host_bridge->start() || !peer_bridge->start()) return false;
        host_bus = std::make_unique<StateSyncBus>(*host_bridge);
        peer_bus = std::make_unique<StateSyncBus>(*peer_bridge);
        peer_bus->register_property(fnv1a_32("bench.health"),
                                    [this](PeerId, uint32_t, std::span<const std::byte>) { ++peer_updates; });
        for (int i = 0; i < 10 && host_bus->online_peers() == 0; ++i) {
            host_bus->tick_game_thread();
            peer_bus->tick_game_thread();
        }
        watcher = std::make_unique<memory::MemoryWatcher>(memory);
        ctx = std::make_unique<script::AdapterContext>(
            script::AdapterContext{memory, hooks, *host_bus, watcher.get(), nullptr});
        return host_bus->online_peers() == 1;
    }

    // Outside the timed region: drive the network so queues never fill.
    void between_frames(int frame) {
        if (frame % 10 == 0) chain->set(100 + frame); // the watch fires every 10 frames
        host_bus->tick_game_thread();
        peer_bus->tick_game_thread();
    }
};

template <typename TickFn>
LatencySummary time_frames(OverheadEnv& env, int frames, TickFn tick, double& mean) {
    std::vector<double> samples;
    samples.reserve(static_cast<std::size_t>(frames));
    hook::FrameContext frame;
    frame.delta_seconds = 1.0 / 60.0;
    for (int f = -60; f < frames; ++f) { // 60 warm-up frames
        frame.frame_index = static_cast<uint64_t>(f + 60);
        const auto a = std::chrono::steady_clock::now();
        tick(frame);
        const auto b = std::chrono::steady_clock::now();
        if (f >= 0) samples.push_back(elapsed_us(a, b));
        env.between_frames(f + 60);
    }
    double sum = 0;
    for (double s : samples) sum += s;
    mean = samples.empty() ? 0.0 : sum / static_cast<double>(samples.size());
    return summarize_samples(samples.data(), samples.size());
}

std::optional<OverheadRow> bench_native(const fs::path& dll, int frames, int reloads) {
    OverheadEnv env;
    if (!env.init()) return std::nullopt;
    g_block = SampleHostBlock{};
    g_block.chain_base = env.chain->base();
    for (int i = 0; i < 4; ++i) g_block.offsets[i] = Chain::kOffsets[i];
    g_block.offset_count = 4;
    g_block.publish_key = fnv1a_32("bench.health");
    g_block.poll_watcher = 1;

    script::HotReloadPluginLoader loader(*env.ctx);
    if (auto r = loader.load(dll); !r) {
        std::fprintf(stderr, "native adapter: %s\n", r.error().message.c_str());
        return std::nullopt;
    }
    OverheadRow row;
    row.adapter = "native_cpp_dll";
    row.frames = frames;
    row.tick = time_frames(env, frames, [&](const hook::FrameContext& f) { loader.dispatch_tick(f); }, row.mean_us);
    row.workload_ok = g_block.ticks == static_cast<uint64_t>(frames + 60) && g_block.watch_hits > 0 &&
                      g_block.resolve_failures == 0 && env.peer_updates > 0;
    std::vector<double> reload;
    for (int i = 0; i < reloads; ++i) {
        const auto a = std::chrono::steady_clock::now();
        if (!loader.reload()) return std::nullopt;
        reload.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - a).count());
    }
    row.reloads = reloads;
    row.reload_ms = summarize_samples(reload.data(), reload.size());
    return row;
}

std::optional<OverheadRow> bench_lua(int frames, int reloads) {
    OverheadEnv env;
    if (!env.init()) return std::nullopt;
    script::LuaScriptHost lua(*env.ctx);
    lua.define_constant("CHAIN_BASE", static_cast<int64_t>(env.chain->base()));
    lua.define_constant("OFF1", Chain::kOffsets[0]);
    lua.define_constant("OFF2", Chain::kOffsets[1]);
    lua.define_constant("OFF3", Chain::kOffsets[2]);
    lua.define_constant("OFF4", Chain::kOffsets[3]);
    lua.define_constant("PUBLISH_KEY", int64_t{fnv1a_32("bench.health")});
    if (auto r = lua.load_string(kLuaAdapter, "=bench_adapter"); !r) {
        std::fprintf(stderr, "lua adapter: %s\n", r.error().message.c_str());
        return std::nullopt;
    }
    OverheadRow row;
    row.adapter = "lua_sol2";
    row.frames = frames;
    row.tick = time_frames(env, frames, [&](const hook::FrameContext& f) { lua.dispatch_tick(f); }, row.mean_us);
    row.workload_ok = lua.error_count() == 0 && lua.global_integer("watch_hits").value_or(0) > 0 &&
                      lua.global_integer("last_value").has_value() && env.peer_updates > 0;
    std::vector<double> reload;
    for (int i = 0; i < reloads; ++i) {
        const auto a = std::chrono::steady_clock::now();
        if (!lua.reload()) return std::nullopt;
        reload.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - a).count());
    }
    row.reloads = reloads;
    row.reload_ms = summarize_samples(reload.data(), reload.size());
    return row;
}

fs::path exe_dir() {
    wchar_t buf[MAX_PATH];
    const DWORD n = ::GetModuleFileNameW(nullptr, buf, MAX_PATH);
    return fs::path(std::wstring(buf, n)).parent_path();
}

int run(int argc, char** argv) {
    fs::path csv_dir = "out/bench_m3";
    int trials = 50;
    int frames = 600;
    int reloads = 20;
    for (int i = 1; i < argc; ++i) {
        const std::string_view a = argv[i];
        if (a == "--csv" && i + 1 < argc) {
            csv_dir = argv[++i];
        } else if (a == "--trials" && i + 1 < argc) {
            trials = std::max(1, std::atoi(argv[++i]));
        } else if (a == "--frames" && i + 1 < argc) {
            frames = std::max(60, std::atoi(argv[++i]));
        } else if (a == "--reloads" && i + 1 < argc) {
            reloads = std::max(1, std::atoi(argv[++i]));
        } else {
            std::puts("usage: script_sync_bench --csv <dir> [--trials 50] [--frames 600] [--reloads 20]");
            return 1;
        }
    }
    std::error_code ec;
    fs::create_directories(csv_dir, ec);
    if (ec) {
        std::fprintf(stderr, "cannot create %s: %s\n", csv_dir.string().c_str(), ec.message().c_str());
        return 2;
    }

    // ---- 1. scene barrier ----------------------------------------------------
    auto link = [](uint32_t base, uint32_t jitter, double loss) {
        LinkProfile p;
        p.base_oneway_ms = base;
        p.jitter_ms = jitter;
        p.loss_rate = loss;
        return p;
    };
    const std::vector<Scenario> scenarios{
        {"clean", link(0, 0, 0.0), {0, 0}, true, Fault::None},
        {"loss5_delay20", link(20, 5, 0.05), {0, 0}, true, Fault::None},
        {"loss10_delay50", link(50, 10, 0.10), {0, 0}, true, Fault::None},
        {"asymmetric_load", link(0, 0, 0.0), {50'000, 500'000}, false, Fault::None},
        {"peer_disconnect_mid_transition", link(20, 5, 0.0), {80'000, 80'000}, false, Fault::Disconnect},
        {"timeout_abort_recovery", link(20, 5, 0.0), {80'000, 80'000}, false, Fault::TimeoutAbort},
    };
    std::printf("bench 1/2: scene barrier, %d trials per scenario (3 nodes, simulated clock)\n", trials);
    std::vector<BarrierRow> barrier;
    for (const Scenario& sc : scenarios) {
        barrier.push_back(run_scenario(sc, trials));
        const BarrierRow& r = barrier.back();
        std::printf("  %-32s committed=%3d aborted=%3d deadlocks=%d recovered=%3d conv p50=%9.1f p99=%9.1f us stale=%llu\n",
                    r.scenario.c_str(), r.committed, r.aborted, r.deadlocks, r.recovery_commits, r.conv.p50_us,
                    r.conv.p99_us, static_cast<unsigned long long>(r.stale));
    }
    {
        std::ofstream csv(csv_dir / "scene_barrier_eval.csv", std::ios::trunc);
        csv << "scenario,trials,committed,aborted,deadlocks,conv_p50_us,conv_p95_us,conv_p99_us,conv_max_us,"
               "stale_dropped,recovery_commits\n";
        for (const auto& r : barrier) {
            char line[512];
            std::snprintf(line, sizeof(line), "%s,%d,%d,%d,%d,%.1f,%.1f,%.1f,%.1f,%llu,%d\n", r.scenario.c_str(),
                          r.trials, r.committed, r.aborted, r.deadlocks, r.conv.p50_us, r.conv.p95_us, r.conv.p99_us,
                          r.conv.max_us, static_cast<unsigned long long>(r.stale), r.recovery_commits);
            csv << line;
        }
        if (!csv) return 2;
    }

    // ---- 2. script overhead ------------------------------------------------------
    std::printf("bench 2/2: adapter overhead, %d frames + %d reloads each\n", frames, reloads);
    std::vector<OverheadRow> overhead;
    if (auto r = bench_native(exe_dir() / "script_bench_adapter.dll", frames, reloads)) overhead.push_back(*r);
    else return 3;
    if (auto r = bench_lua(frames, reloads)) overhead.push_back(*r);
    else return 3;
    {
        std::ofstream csv(csv_dir / "script_overhead.csv", std::ios::trunc);
        csv << "adapter,frames,tick_p50_us,tick_p95_us,tick_p99_us,tick_max_us,tick_mean_us,reloads,"
               "reload_p50_ms,reload_p95_ms,reload_max_ms,workload_ok\n";
        for (const auto& r : overhead) {
            char line[512];
            std::snprintf(line, sizeof(line), "%s,%d,%.3f,%.3f,%.3f,%.3f,%.3f,%d,%.3f,%.3f,%.3f,%d\n",
                          r.adapter.c_str(), r.frames, r.tick.p50_us, r.tick.p95_us, r.tick.p99_us, r.tick.max_us,
                          r.mean_us, r.reloads, r.reload_ms.p50_us, r.reload_ms.p95_us, r.reload_ms.max_us,
                          r.workload_ok ? 1 : 0);
            csv << line;
            std::printf("  %-15s tick p50=%7.2f p95=%7.2f p99=%7.2f max=%8.2f mean=%7.2f us | reload p50=%7.3f "
                        "p95=%7.3f max=%7.3f ms | workload %s\n",
                        r.adapter.c_str(), r.tick.p50_us, r.tick.p95_us, r.tick.p99_us, r.tick.max_us, r.mean_us,
                        r.reload_ms.p50_us, r.reload_ms.p95_us, r.reload_ms.max_us, r.workload_ok ? "ok" : "FAILED");
        }
        if (!csv) return 2;
    }
    std::printf("wrote %s and %s\n", (csv_dir / "scene_barrier_eval.csv").string().c_str(),
                (csv_dir / "script_overhead.csv").string().c_str());
    for (const auto& r : overhead) {
        if (!r.workload_ok) return 4;
    }
    for (const auto& r : barrier) {
        if (r.deadlocks != 0) return 5;
    }
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    try {
        return run(argc, argv);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "fatal: %s\n", e.what());
    } catch (...) {
        std::fprintf(stderr, "fatal: unknown exception\n");
    }
    return 10;
}

// Vespera M3 tests: StateSyncBus (codec, 3-node property sync, epoch-fenced
// scene barrier incl. fault injection), HotReloadPluginLoader, LuaScriptHost.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <psapi.h>

#include "fixtures/sample_host_block.hpp"

#include "vespera/hook/hook_manager.hpp"
#include "vespera/memory/accessor.hpp"
#include "vespera/memory/watcher.hpp"
#include "vespera/net/loopback_transport.hpp"
#include "vespera/net/net_bridge.hpp"
#include "vespera/net/sync_bus.hpp"
#include "vespera/script/lua_host.hpp"
#include "vespera/script/plugin_loader.hpp"

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

using namespace vespera;
using namespace vespera::net;
namespace fs = std::filesystem;

// ---------------------------------------------------------------------------
// Host block exported to the sample plugin (see fixtures/sample_host_block.hpp)
// ---------------------------------------------------------------------------
namespace {
SampleHostBlock g_block;
}
extern "C" __declspec(dllexport) SampleHostBlock* vespera_sample_host_block() { return &g_block; }

namespace {

// ===========================================================================
// Simulated cluster: LoopbackHub (simulated clock) + sync-mode NetBridges.
// Fully deterministic and single-threaded.
// ===========================================================================
struct SimNode {
    std::unique_ptr<NetBridge> bridge;
    std::unique_ptr<StateSyncBus> bus;
    bool frozen{false}; // not ticked (hung game thread / dead process)
    bool hang{false};   // ticks, but never finishes loading
    uint64_t load_delay_us{20'000};
    std::optional<std::pair<uint64_t, uint32_t>> pending_load; // due time, scene
    int begins{0};
    int commits{0};
    int aborts{0};
    std::string last_abort_reason;
    std::vector<SceneSyncState> states; // distinct consecutive states observed
};

class SimCluster {
public:
    SimCluster(std::size_t n_clients, LinkProfile link = {}, uint32_t timeout_ms = 5000)
        : hub(LoopbackHub::create(LoopbackClock::Simulated)) {
        TransportConfig cfg;
        cfg.port = 0;
        cfg.channel_count = 2;
        cfg.max_peers = 8;
        uint64_t seed = link.seed;
        auto host_t = std::make_unique<LoopbackTransport>(hub, with_seed(link, seed++));
        REQUIRE(host_t->start_host(cfg).has_value());
        const std::string ep = std::to_string(host_t->bound_port());
        host = make_node(std::move(host_t), timeout_ms);
        for (std::size_t i = 0; i < n_clients; ++i) {
            auto t = std::make_unique<LoopbackTransport>(hub, with_seed(link, seed++));
            REQUIRE(t->connect(ep).has_value());
            clients.push_back(make_node(std::move(t), timeout_ms));
        }
        REQUIRE(run_until([&] {
            if (host->bus->online_peers() != n_clients) return false;
            for (auto& c : clients) {
                if (c->bus->online_peers() != 1) return false;
            }
            return true;
        }, 1'000'000));
    }

    std::shared_ptr<LoopbackHub> hub;
    std::unique_ptr<SimNode> host;
    std::vector<std::unique_ptr<SimNode>> clients;
    uint32_t state_flood_key{0}; // != 0: every live node publishes 32 B Unreliable at ~60 Hz

    std::vector<SimNode*> nodes() {
        std::vector<SimNode*> out{host.get()};
        for (auto& c : clients) out.push_back(c.get());
        return out;
    }

    void step(uint64_t us = 1000) {
        const uint64_t now = hub->now_us();
        const bool flood = state_flood_key != 0 && (now / 1000) % 16 == 0;
        for (SimNode* n : nodes()) {
            if (n->frozen) continue;
            if (n->pending_load && now >= n->pending_load->first) {
                const uint32_t scene = n->pending_load->second;
                n->pending_load.reset();
                (void)n->bus->mark_local_scene_loaded(scene);
                const SceneSyncState after = n->bus->scene_state();
                if (n->states.empty() || n->states.back() != after) n->states.push_back(after);
            }
            if (flood) {
                std::array<std::byte, 32> state{};
                (void)n->bus->publish_local_state(state_flood_key, state, SendFlags::Unreliable);
            }
            n->bus->tick_game_thread();
            const SceneSyncState s = n->bus->scene_state();
            if (n->states.empty() || n->states.back() != s) n->states.push_back(s);
        }
        hub->advance_us(us);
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

    bool live_nodes_in_world() {
        for (SimNode* n : nodes()) {
            if (!n->frozen && n->bus->scene_state() != SceneSyncState::InWorld) return false;
        }
        return true;
    }

    void kill(SimNode& n) {
        n.bridge->transport().shutdown();
        n.frozen = true;
    }

private:
    static LinkProfile with_seed(LinkProfile p, uint64_t seed) {
        p.seed = seed * 0x9E3779B97F4A7C15ull + 1;
        return p;
    }

    std::unique_ptr<SimNode> make_node(std::unique_ptr<LoopbackTransport> t, uint32_t timeout_ms) {
        auto node = std::make_unique<SimNode>();
        NetBridgeConfig bcfg;
        bcfg.pump_on_game_thread = true;
        node->bridge = std::make_unique<NetBridge>(std::move(t), bcfg);
        REQUIRE(node->bridge->start().has_value());
        StateSyncConfig scfg;
        scfg.transition_timeout_ms = timeout_ms;
        scfg.clock = [h = hub] { return h->now_us(); };
        node->bus = std::make_unique<StateSyncBus>(*node->bridge, scfg);
        SimNode* raw = node.get();
        auto* hub_ptr = hub.get();
        node->bus->add_scene_listener([raw, hub_ptr](const SceneChangeEvent& ev) {
            switch (ev.kind) {
            case SceneChangeEvent::Kind::Begin:
                ++raw->begins;
                if (raw->hang) break;
                if (raw->load_delay_us == 0) {
                    (void)raw->bus->mark_local_scene_loaded(ev.scene_id); // synchronous load
                } else {
                    raw->pending_load = std::make_pair(hub_ptr->now_us() + raw->load_delay_us, ev.scene_id);
                }
                break;
            case SceneChangeEvent::Kind::Committed: ++raw->commits; break;
            case SceneChangeEvent::Kind::Aborted:
                ++raw->aborts;
                raw->last_abort_reason = std::string(ev.reason);
                raw->pending_load.reset();
                break;
            }
        });
        return node;
    }
};

bool contains_subsequence(const std::vector<SceneSyncState>& seen, std::initializer_list<SceneSyncState> want) {
    auto it = seen.begin();
    for (SceneSyncState s : want) {
        it = std::find(it, seen.end(), s);
        if (it == seen.end()) return false;
        ++it;
    }
    return true;
}

} // namespace

// ===========================================================================
// Codec
// ===========================================================================
TEST_CASE("Sync frames use the documented little-endian layout", "[sync][codec]") {
    STATIC_REQUIRE(fnv1a_32("") == 2166136261u);
    STATIC_REQUIRE(fnv1a_32("a") == 0xE40C292Cu);

    const std::array<std::byte, 3> payload{std::byte{0xAA}, std::byte{0xBB}, std::byte{0xCC}};
    std::vector<std::byte> buf;
    REQUIRE(encode_sync_frame(SyncMsgType::SceneReady, 0x01020304, 0xA0B0C0D0, payload, buf).has_value());
    REQUIRE(buf.size() == kSyncHeaderBytes + 3);
    const std::array<uint8_t, 16> expected{3, 0x04, 0x03, 0x02, 0x01, 0xD0, 0xC0, 0xB0, 0xA0, 3, 0, 0, 0,
                                           0xAA, 0xBB, 0xCC};
    for (std::size_t i = 0; i < expected.size(); ++i) CHECK(static_cast<uint8_t>(buf[i]) == expected[i]);

    const auto f = decode_sync_frame(buf);
    REQUIRE(f.has_value());
    CHECK(f->type == SyncMsgType::SceneReady);
    CHECK(f->epoch == 0x01020304u);
    CHECK(f->key == 0xA0B0C0D0u);
    CHECK(f->payload.size() == 3);

    std::vector<std::byte> truncated(buf.begin(), buf.end() - 1);
    CHECK_FALSE(decode_sync_frame(truncated).has_value()); // PayloadLen mismatch
    std::vector<std::byte> bad_type = buf;
    bad_type[0] = std::byte{9};
    CHECK_FALSE(decode_sync_frame(bad_type).has_value());
    CHECK_FALSE(decode_sync_frame(std::span<const std::byte>(buf.data(), 5)).has_value());
}

// ===========================================================================
// StateSyncBus: property sync and barrier
// ===========================================================================
TEST_CASE("3-node StateSyncBus property sync over the star topology", "[sync][state]") {
    SimCluster c(2);
    const uint32_t kHp = fnv1a_32("player.hp");
    std::vector<std::pair<PeerId, int32_t>> host_seen;
    std::array<int, 2> client_seen{};
    c.host->bus->register_property(kHp, [&](PeerId from, uint32_t, std::span<const std::byte> d) {
        int32_t v = 0;
        std::memcpy(&v, d.data(), sizeof(v));
        host_seen.emplace_back(from, v);
    });
    for (int i = 0; i < 2; ++i) {
        c.clients[i]->bus->register_property(kHp, [&, i](PeerId, uint32_t, std::span<const std::byte>) { ++client_seen[i]; });
    }
    const int32_t hp = 77;
    std::byte bytes[4];
    std::memcpy(bytes, &hp, 4);
    REQUIRE(c.host->bus->publish_local_state(kHp, bytes, SendFlags::Reliable).has_value());
    REQUIRE(c.clients[0]->bus->publish_local_state(kHp, bytes, SendFlags::Reliable).has_value());
    REQUIRE(c.clients[1]->bus->publish_local_state(kHp, bytes).has_value()); // default Unreliable
    REQUIRE(c.run_until([&] { return host_seen.size() == 2 && client_seen[0] == 1 && client_seen[1] == 1; }, 200'000));
    CHECK(host_seen[0].second == 77);
    CHECK(host_seen[0].first != host_seen[1].first);

    // Unknown properties are counted, not delivered.
    REQUIRE(c.host->bus->publish_local_state(fnv1a_32("nobody.listens"), bytes).has_value());
    REQUIRE(c.run_until([&] { return c.clients[0]->bus->metrics().unknown_property_dropped == 1; }, 200'000));
    const SyncBusMetrics hm = c.host->bus->metrics();
    CHECK(hm.of(SyncMsgType::StateUpdate).sent == 2);
    CHECK(hm.of(SyncMsgType::StateUpdate).received == 2);
    CHECK(hm.of(SyncMsgType::StateUpdate).bytes_received == 2 * (kSyncHeaderBytes + 4));
}

TEST_CASE("3-node scene transition walks InWorld -> Transitioning -> WaitingForPeers -> InWorld", "[sync][barrier]") {
    SimCluster c(2);
    c.host->load_delay_us = 10'000; // host ready first, then waits for both clients (20 ms)
    REQUIRE(c.host->bus->begin_scene_transition(7).has_value());
    CHECK(c.host->bus->scene_state() == SceneSyncState::Transitioning);
    CHECK(c.host->bus->begin_scene_transition(8).code() == ErrorCode::InvalidArgument); // one at a time
    REQUIRE(c.run_until([&] {
        return c.host->commits == 1 && c.clients[0]->commits == 1 && c.clients[1]->commits == 1;
    }, 2'000'000));
    for (SimNode* n : c.nodes()) {
        CHECK(n->bus->scene_state() == SceneSyncState::InWorld);
        CHECK(n->bus->current_scene() == 7);
        CHECK(n->bus->current_epoch() == 1);
        CHECK(n->aborts == 0);
        CHECK(contains_subsequence(n->states, {SceneSyncState::Transitioning, SceneSyncState::WaitingForPeers,
                                               SceneSyncState::InWorld}));
        const SyncBusMetrics m = n->bus->metrics();
        CHECK(m.transitions_started == 1);
        CHECK(m.transitions_committed == 1);
        CHECK(m.barrier_convergence.sample_count == 1);
        CHECK(m.barrier_convergence.max_us >= 20'000);
    }
    const SyncBusMetrics hm = c.host->bus->metrics();
    CHECK(hm.of(SyncMsgType::SceneBegin).sent == 2);
    CHECK(hm.of(SyncMsgType::SceneReady).received == 2);
    CHECK(hm.of(SyncMsgType::SceneCommit).sent == 2);

    // A client may request the next transition; the host allocates epoch 2.
    REQUIRE(c.clients[1]->bus->begin_scene_transition(9).has_value());
    REQUIRE(c.run_until([&] { return c.host->commits == 2 && c.clients[0]->commits == 2 && c.clients[1]->commits == 2; },
                        2'000'000));
    for (SimNode* n : c.nodes()) {
        CHECK(n->bus->current_scene() == 9);
        CHECK(n->bus->current_epoch() == 2);
    }
}

TEST_CASE("Asymmetric load times (50 ms vs 500 ms) converge", "[sync][barrier]") {
    SimCluster c(2);
    c.host->load_delay_us = 10'000;
    c.clients[0]->load_delay_us = 50'000;
    c.clients[1]->load_delay_us = 500'000;
    const uint64_t t0 = c.hub->now_us();
    REQUIRE(c.host->bus->begin_scene_transition(3).has_value());
    // The fast client waits in WaitingForPeers for the slow one.
    REQUIRE(c.run_until([&] { return c.clients[0]->bus->scene_state() == SceneSyncState::WaitingForPeers; }, 200'000));
    c.run_until([&] { return c.hub->now_us() - t0 > 300'000; }, 400'000);
    CHECK(c.clients[0]->bus->scene_state() == SceneSyncState::WaitingForPeers);
    CHECK(c.host->bus->scene_state() == SceneSyncState::WaitingForPeers);
    REQUIRE(c.run_until([&] { return c.live_nodes_in_world() && c.host->commits == 1; }, 2'000'000));
    CHECK(c.hub->now_us() - t0 >= 500'000);
    for (SimNode* n : c.nodes()) {
        CHECK(n->commits == 1);
        CHECK(n->bus->current_scene() == 3);
    }
    CHECK(c.host->bus->metrics().barrier_convergence.max_us >= 500'000);
}

TEST_CASE("A client dropping out mid-transition does not deadlock the barrier", "[sync][barrier][fault]") {
    SimCluster c(2, {}, 60'000); // long timeout: recovery must come from the disconnect, not the timer
    c.clients[1]->hang = true;   // would block the barrier forever
    REQUIRE(c.host->bus->begin_scene_transition(5).has_value());
    REQUIRE(c.run_until([&] { return c.clients[1]->begins == 1 && c.clients[0]->bus->scene_state() ==
                                                                       SceneSyncState::WaitingForPeers; },
                        500'000));
    c.run_until([] { return false; }, 100'000);
    CHECK(c.host->bus->scene_state() == SceneSyncState::WaitingForPeers); // still blocked on client 1
    c.kill(*c.clients[1]);
    REQUIRE(c.run_until([&] { return c.host->commits == 1 && c.clients[0]->commits == 1; }, 1'000'000));
    CHECK(c.live_nodes_in_world());
    CHECK(c.host->bus->online_peers() == 1);
    CHECK(c.host->bus->metrics().peers_lost_during_transition == 1);
    CHECK(c.host->aborts == 0);
    CHECK(c.clients[0]->bus->current_scene() == 5);
}

TEST_CASE("A host that vanishes mid-transition makes clients abort locally", "[sync][barrier][fault]") {
    SimCluster c(2, {}, 1'000);
    c.host->hang = true;
    REQUIRE(c.host->bus->begin_scene_transition(4).has_value());
    REQUIRE(c.run_until([&] { return c.clients[0]->begins == 1 && c.clients[1]->begins == 1; }, 200'000));
    c.kill(*c.host);
    REQUIRE(c.run_until([&] { return c.clients[0]->aborts == 1 && c.clients[1]->aborts == 1; }, 500'000));
    CHECK(c.clients[0]->last_abort_reason == "host_lost");
    CHECK(c.live_nodes_in_world());
}

TEST_CASE("Barrier timeout aborts safely and stale-epoch frames are dropped", "[sync][barrier][fault]") {
    SimCluster c(2, {}, 1'000);
    c.clients[1]->load_delay_us = 0;

    SECTION("a permanently hung client triggers SceneAbort and everyone recovers") {
        c.clients[1]->hang = true;
        REQUIRE(c.host->bus->begin_scene_transition(2).has_value());
        REQUIRE(c.run_until([&] { return c.host->aborts == 1; }, 3'000'000));
        CHECK(c.host->last_abort_reason == "timeout");
        REQUIRE(c.run_until([&] { return c.clients[0]->aborts == 1 && c.clients[1]->aborts == 1; }, 500'000));
        CHECK(c.clients[0]->last_abort_reason == "host_abort");
        CHECK(c.live_nodes_in_world());
        for (SimNode* n : c.nodes()) {
            CHECK(n->bus->current_scene() == 0); // rolled back: no commit happened
            CHECK(n->bus->metrics().transitions_aborted == 1);
        }
        // The cluster is usable again.
        c.clients[1]->hang = false;
        REQUIRE(c.host->bus->begin_scene_transition(2).has_value());
        REQUIRE(c.run_until([&] { return c.host->commits == 1 && c.clients[1]->commits == 1; }, 2'000'000));
        CHECK(c.host->bus->current_epoch() == 2);
    }

    SECTION("a frozen client wakes up late and its stale SceneReady is discarded") {
        c.clients[1]->frozen = true; // game thread stalled for 3 s, network buffered meanwhile
        REQUIRE(c.host->bus->begin_scene_transition(2).has_value());
        REQUIRE(c.run_until([&] { return c.host->aborts == 1; }, 3'000'000));
        c.run_until([&] { return c.hub->now_us() > 4'000'000; }, 4'000'000);
        c.clients[1]->frozen = false; // drains Begin(1) -> loads instantly -> Ready(1), then Abort(1)
        REQUIRE(c.run_until([&] { return c.clients[1]->aborts == 1; }, 500'000));
        REQUIRE(c.run_until([&] { return c.host->bus->metrics().stale_epoch_dropped >= 1; }, 500'000));
        CHECK(c.host->bus->scene_state() == SceneSyncState::InWorld);
        CHECK(c.host->commits == 0);

        // Next epoch commits normally; late frames never leak into it.
        REQUIRE(c.host->bus->begin_scene_transition(6).has_value());
        REQUIRE(c.run_until([&] { return c.host->commits == 1 && c.clients[0]->commits == 1 &&
                                         c.clients[1]->commits == 1; },
                            2'000'000));
        CHECK(c.clients[1]->bus->current_epoch() == 2);
    }

    SECTION("control frames carrying another epoch never change state") {
        REQUIRE(c.host->bus->begin_scene_transition(2).has_value());
        c.clients[0]->hang = true;
        REQUIRE(c.run_until([&] { return c.clients[0]->begins == 1; }, 200'000));
        // Forge Commit(epoch 99) / Abort(epoch 0) frames from the host's bridge.
        std::vector<std::byte> forged;
        REQUIRE(encode_sync_frame(SyncMsgType::SceneCommit, 99, 2, {}, forged).has_value());
        REQUIRE(encode_sync_frame(SyncMsgType::SceneAbort, 0, 2, {}, forged).has_value()); // two frames back to back
        const std::span<const std::byte> commit_frame(forged.data(), kSyncHeaderBytes);
        const std::span<const std::byte> abort_frame(forged.data() + kSyncHeaderBytes, kSyncHeaderBytes);
        REQUIRE(c.host->bridge->enqueue_broadcast(kSyncControlChannel, commit_frame).has_value());
        REQUIRE(c.host->bridge->enqueue_broadcast(kSyncControlChannel, abort_frame).has_value());
        const uint64_t before = c.clients[0]->bus->metrics().stale_epoch_dropped;
        REQUIRE(c.run_until([&] { return c.clients[0]->bus->metrics().stale_epoch_dropped == before + 2; }, 200'000));
        CHECK(c.clients[0]->bus->scene_state() == SceneSyncState::Transitioning);
        CHECK(c.clients[0]->commits == 0);
        CHECK(c.clients[0]->aborts == 0);
        // Malformed datagrams on the control channel are counted too.
        const std::array<std::byte, 4> junk{};
        REQUIRE(c.host->bridge->enqueue_broadcast(kSyncControlChannel, junk).has_value());
        REQUIRE(c.run_until([&] { return c.clients[0]->bus->metrics().malformed_dropped == 1; }, 200'000));
    }
}

TEST_CASE("3-node barrier converges 100% under 10% loss and 50+-10 ms jitter", "[sync][barrier][impairment]") {
    LinkProfile link;
    link.base_oneway_ms = 50;
    link.jitter_ms = 10;
    link.loss_rate = 0.10;
    link.seed = 4242;
    SimCluster c(2, link, 15'000);
    c.state_flood_key = fnv1a_32("flood"); // concurrent 60 Hz Unreliable state traffic
    c.host->load_delay_us = 40'000;
    c.clients[0]->load_delay_us = 120'000;
    c.clients[1]->load_delay_us = 80'000;
    constexpr int kTrials = 20;
    for (int t = 1; t <= kTrials; ++t) {
        REQUIRE(c.host->bus->begin_scene_transition(static_cast<uint32_t>(100 + t)).has_value());
        REQUIRE(c.run_until([&] {
            return c.host->commits == t && c.clients[0]->commits == t && c.clients[1]->commits == t &&
                   c.live_nodes_in_world();
        }, 20'000'000));
    }
    for (SimNode* n : c.nodes()) {
        CHECK(n->aborts == 0);
        CHECK(n->bus->current_scene() == 100 + kTrials);
        CHECK(n->bus->metrics().transitions_committed == kTrials);
    }
    // Loss really happened on the state channel while the barrier stayed exact.
    CHECK(c.host->bridge->transport().stats().packets_dropped_simulated > 0);
    CHECK(c.host->bridge->transport().stats().retransmissions_simulated > 0);
    const LatencySummary conv = c.host->bus->metrics().barrier_convergence;
    CHECK(conv.sample_count == kTrials);
    CHECK(conv.p50_us >= 120'000 + 100'000); // slowest load + at least one round trip
}

// ===========================================================================
// Script layer fixtures
// ===========================================================================
namespace {

fs::path exe_dir() {
    wchar_t buf[MAX_PATH];
    const DWORD n = ::GetModuleFileNameW(nullptr, buf, MAX_PATH);
    return fs::path(std::wstring(buf, n)).parent_path();
}

// 4-offset pointer chain: [[[[base]+0x48]+0x10]+0x28]+0x14 -> int32 health.
struct ChainFixture {
    alignas(8) std::array<std::byte, 0x100> l0{}, l1{}, l2{}, l3{};
    std::byte* root{nullptr};
    static constexpr std::array<int64_t, 4> kOffsets{0x48, 0x10, 0x28, 0x14};

    ChainFixture() {
        root = l0.data();
        std::byte* p1 = l1.data();
        std::byte* p2 = l2.data();
        std::byte* p3 = l3.data();
        // base -> [base] must be l0 itself, so keep a pointer-to-l0 slot.
        std::memcpy(slot.data(), &root, sizeof(root));
        std::memcpy(l0.data() + 0x48, &p1, sizeof(p1));
        std::memcpy(l1.data() + 0x10, &p2, sizeof(p2));
        std::memcpy(l2.data() + 0x28, &p3, sizeof(p3));
        set_health(100);
    }
    alignas(8) std::array<std::byte, 16> slot{};
    uint64_t base() const { return reinterpret_cast<uint64_t>(slot.data()); }
    int32_t* health_ptr() { return reinterpret_cast<int32_t*>(l3.data() + 0x14); }
    int32_t health() { return *health_ptr(); }
    void set_health(int32_t v) { *health_ptr() = v; }
};

struct ScriptEnv {
    SimCluster cluster{1};
    memory::LocalMemoryAccessor memory;
    hook::HookManager hooks;
    memory::MemoryWatcher watcher{memory};
    std::unique_ptr<ChainFixture> chain = std::make_unique<ChainFixture>();
    script::AdapterContext ctx{memory, hooks, *cluster.host->bus, &watcher, nullptr};

    SimNode& host() { return *cluster.host; }
    SimNode& client() { return *cluster.clients[0]; }
};

std::size_t module_count() {
    HMODULE mods[1024];
    DWORD needed = 0;
    ::K32EnumProcessModules(::GetCurrentProcess(), mods, sizeof(mods), &needed);
    return needed / sizeof(HMODULE);
}

DWORD handle_count() {
    DWORD n = 0;
    ::GetProcessHandleCount(::GetCurrentProcess(), &n);
    return n;
}

SIZE_T private_bytes() {
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    pmc.cb = sizeof(pmc);
    ::K32GetProcessMemoryInfo(::GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc));
    return pmc.PrivateUsage;
}

void reset_block(ChainFixture& chain, uint32_t publish_key = 0, uint32_t remote_key = 0) {
    g_block = SampleHostBlock{};
    g_block.chain_base = chain.base();
    for (int i = 0; i < 4; ++i) g_block.offsets[i] = ChainFixture::kOffsets[i];
    g_block.offset_count = 4;
    g_block.publish_key = publish_key;
    g_block.remote_key = remote_key;
}

struct TempDir {
    fs::path path;
    explicit TempDir(const std::string& tag) {
        path = fs::temp_directory_path() / ("vespera_test_" + tag + "_" + std::to_string(::GetCurrentProcessId()));
        std::error_code ec;
        fs::remove_all(path, ec);
        fs::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

} // namespace

// ===========================================================================
// HotReloadPluginLoader
// ===========================================================================
TEST_CASE("Plugin loader shadow-copies, leaves the original writable and hot-reloads", "[script][plugin]") {
    ScriptEnv env;
    const fs::path v1 = exe_dir() / "sample_plugin.dll";
    const fs::path v2 = exe_dir() / "sample_plugin_v2.dll";
    REQUIRE(fs::exists(v1));
    REQUIRE(fs::exists(v2));
    TempDir work("plugin_work");
    TempDir shadow("plugin_shadow");
    const fs::path plugin = work.path / "plugin.dll";
    fs::copy_file(v1, plugin);
    fs::path pdb = v1;
    pdb.replace_extension(".pdb");
    const bool has_pdb = fs::exists(pdb);
    if (has_pdb) fs::copy_file(pdb, work.path / "plugin.pdb");

    const uint32_t kPub = fnv1a_32("plugin.health");
    const uint32_t kRemote = fnv1a_32("plugin.remote");
    reset_block(*env.chain, kPub, kRemote);
    int client_updates = 0;
    int32_t client_value = 0;
    env.client().bus->register_property(kPub, [&](PeerId, uint32_t, std::span<const std::byte> d) {
        std::memcpy(&client_value, d.data(), sizeof(client_value));
        ++client_updates;
    });

    script::PluginLoaderConfig cfg;
    cfg.shadow_root = shadow.path;
    {
        script::HotReloadPluginLoader loader(env.ctx, cfg);
        REQUIRE(loader.load(plugin).has_value());
        REQUIRE(loader.loaded());
        CHECK(loader.adapter_name() == "sample_plugin v1");
        CHECK(g_block.version == 1);
        CHECK(g_block.attach_count == 1);
        CHECK(loader.shadow_path().parent_path().parent_path() == shadow.path);
        CHECK(loader.shadow_path() != fs::absolute(plugin));
        if (has_pdb) CHECK(fs::exists(loader.shadow_path().parent_path() / "plugin.pdb"));

        // The original file is not locked: exclusive write access + overwrite succeed.
        HANDLE h = ::CreateFileW(plugin.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        CHECK(h != INVALID_HANDLE_VALUE);
        if (h != INVALID_HANDLE_VALUE) ::CloseHandle(h);
        fs::copy_file(v2, plugin, fs::copy_options::overwrite_existing); // "rebuild" while running

        // Tick: 4-offset chain read + publish reaches the client.
        hook::FrameContext frame;
        env.chain->set_health(321);
        for (int i = 0; i < 3; ++i) {
            frame.frame_index = static_cast<uint64_t>(i);
            loader.dispatch_tick(frame);
            env.cluster.step();
        }
        CHECK(g_block.ticks == 3);
        CHECK(g_block.last_value == 321);
        CHECK(g_block.resolve_failures == 0);
        REQUIRE(env.cluster.run_until([&] { return client_updates >= 3; }, 200'000));
        CHECK(client_value == 321);

        // A property registered by the plugin receives remote state.
        const int32_t remote = -5;
        std::byte rb[4];
        std::memcpy(rb, &remote, 4);
        REQUIRE(env.client().bus->publish_local_state(kRemote, rb, SendFlags::Reliable).has_value());
        REQUIRE(env.cluster.run_until([&] { return g_block.remote_updates == 1; }, 200'000));
        CHECK(g_block.remote_value == -5);

        // Hot reload picks up the rebuilt file.
        const fs::path first_dir = loader.shadow_path().parent_path();
        REQUIRE(loader.reload().has_value());
        CHECK(loader.adapter_name() == "sample_plugin v2");
        CHECK(g_block.version == 2);
        CHECK(g_block.detach_count == 1);
        CHECK_FALSE(fs::exists(first_dir)); // old copy deleted
        CHECK(loader.generation() == 2);
    }
    // Destructor: unloaded, every shadow copy removed.
    CHECK(g_block.detach_count == 2);
    CHECK(fs::is_empty(shadow.path));
}

TEST_CASE("20 consecutive plugin reloads succeed without leaking", "[script][plugin]") {
    ScriptEnv env;
    const fs::path v1 = exe_dir() / "sample_plugin.dll";
    const fs::path v2 = exe_dir() / "sample_plugin_v2.dll";
    TempDir work("plugin_reload");
    TempDir shadow("plugin_reload_shadow");
    const fs::path plugin = work.path / "plugin.dll";
    fs::copy_file(v1, plugin);
    reset_block(*env.chain);
    script::PluginLoaderConfig cfg;
    cfg.shadow_root = shadow.path;
    script::HotReloadPluginLoader loader(env.ctx, cfg);
    REQUIRE(loader.load(plugin).has_value());
    // Warm-up reload so lazily created OS resources exist before measuring.
    REQUIRE(loader.reload().has_value());
    const std::size_t modules_before = module_count();
    const DWORD handles_before = handle_count();
    const SIZE_T private_before = private_bytes();

    hook::FrameContext frame;
    for (int i = 0; i < 20; ++i) {
        fs::copy_file(i % 2 == 0 ? v2 : v1, plugin, fs::copy_options::overwrite_existing);
        REQUIRE(loader.reload().has_value());
        CHECK(loader.adapter_name() == (i % 2 == 0 ? "sample_plugin v2" : "sample_plugin v1"));
        loader.dispatch_tick(frame);
    }
    CHECK(loader.generation() == 22);
    CHECK(g_block.attach_count == 22);
    CHECK(g_block.detach_count == 21);
    CHECK(g_block.ticks == 20);
    CHECK(module_count() == modules_before);
    CHECK(handle_count() <= handles_before + 4);
    CHECK(private_bytes() < private_before + 16 * 1024 * 1024);
    CHECK(loader.pending_cleanups() == 0);
    std::size_t dirs = 0;
    for (const auto& e : fs::directory_iterator(shadow.path)) dirs += e.is_directory() ? 1 : 0;
    CHECK(dirs == 1); // only the currently loaded copy
}

TEST_CASE("Plugin loader rejects ABI mismatches and bad paths safely", "[script][plugin]") {
    ScriptEnv env;
    reset_block(*env.chain);
    TempDir shadow("plugin_abi_shadow");
    script::PluginLoaderConfig cfg;
    cfg.shadow_root = shadow.path;
    script::HotReloadPluginLoader loader(env.ctx, cfg);

    const auto bad = loader.load(exe_dir() / "sample_plugin_badabi.dll");
    CHECK(bad.code() == ErrorCode::InvalidArgument);
    CHECK(bad.error().message.find("ABI") != std::string::npos);
    CHECK_FALSE(loader.loaded());
    CHECK(g_block.attach_count == 0); // never attached
    CHECK(fs::is_empty(shadow.path)); // rejected copy cleaned up

    CHECK(loader.load(exe_dir() / "does_not_exist.dll").code() == ErrorCode::NotFound);
    CHECK(loader.reload().code() == ErrorCode::InvalidArgument); // source is still the bad-ABI DLL
    // A DLL without the adapter exports is refused as well.
    CHECK(loader.load(exe_dir() / "vespera_test_targets.dll").code() == ErrorCode::NotFound);
    CHECK_FALSE(loader.loaded());
    CHECK(fs::is_empty(shadow.path));

    // The loader is still usable after failures.
    REQUIRE(loader.load(exe_dir() / "sample_plugin.dll").has_value());
    CHECK(loader.adapter_name() == "sample_plugin v1");
}

// ===========================================================================
// LuaScriptHost
// ===========================================================================
namespace {
void define_chain(script::LuaScriptHost& lua, const ChainFixture& chain) {
    lua.define_constant("CHAIN_BASE", static_cast<int64_t>(chain.base()));
    lua.define_constant("OFF1", ChainFixture::kOffsets[0]);
    lua.define_constant("OFF2", ChainFixture::kOffsets[1]);
    lua.define_constant("OFF3", ChainFixture::kOffsets[2]);
    lua.define_constant("OFF4", ChainFixture::kOffsets[3]);
}

fs::path lua_fixture() { return fs::path(VESPERA_TEST_FIXTURES_DIR) / "sample_adapter.lua"; }
} // namespace

TEST_CASE("Lua adapter resolves chains, watches memory and syncs state and scenes", "[script][lua]") {
    ScriptEnv env;
    script::LuaScriptHost lua(env.ctx);
    define_chain(lua, *env.chain);
    REQUIRE(lua.load_file(lua_fixture()).has_value());
    REQUIRE(lua.loaded());
    CHECK(lua.error_count() == 0);

    const uint32_t kHealth = fnv1a_32("player.health");
    int32_t client_health = 0;
    int client_updates = 0;
    env.client().bus->register_property(kHealth, [&](PeerId, uint32_t, std::span<const std::byte> d) {
        std::memcpy(&client_health, d.data(), 4);
        ++client_updates;
    });

    hook::FrameContext frame;
    auto tick = [&](int n) {
        for (int i = 0; i < n; ++i) {
            frame.frame_index++;
            lua.dispatch_tick(frame);
            env.cluster.step();
        }
    };
    tick(2);
    CHECK(lua.global_integer("ticks") == 2);
    CHECK(lua.global_integer("health") == 100);
    CHECK(lua.global_integer("resolved_addr") == reinterpret_cast<int64_t>(env.chain->health_ptr()));

    env.chain->set_health(55); // C++ side change -> Lua watch fires
    tick(1);
    CHECK(lua.global_integer("health_changes") == 1);
    CHECK(lua.global_integer("last_watched") == 55);
    REQUIRE(env.cluster.run_until([&] { return client_updates >= 3 && client_health == 55; }, 200'000));

    REQUIRE(lua.execute("assert(heal(10))").has_value()); // Lua write_i32 visible to C++
    CHECK(env.chain->health() == 65);

    // Remote property into Lua.
    const int32_t remote = 1234;
    std::byte rb[4];
    std::memcpy(rb, &remote, 4);
    REQUIRE(env.client().bus->publish_local_state(fnv1a_32("remote.health"), rb, SendFlags::Reliable).has_value());
    REQUIRE(env.cluster.run_until([&] { return lua.global_integer("remote_updates") == 1; }, 200'000));
    CHECK(lua.global_integer("remote_value") == 1234);

    // Scene transition driven through the Lua listener (it marks the host loaded).
    env.host().hang = true; // only Lua may finish the host load
    REQUIRE(lua.execute("assert(vespera.sync.begin_scene_transition(42))").has_value());
    REQUIRE(env.cluster.run_until([&] { return env.client().commits == 1; }, 1'000'000));
    CHECK(lua.global_integer("scene_begins") == 1);
    CHECK(lua.global_integer("scene_commits") == 1);
    CHECK(env.host().bus->current_scene() == 42);
    REQUIRE(lua.execute("assert(vespera.sync.scene_state() == 'InWorld' and vespera.sync.epoch() == 1)").has_value());

    // reload(): fresh state, registrations re-created exactly once.
    REQUIRE(lua.reload().has_value());
    CHECK(lua.global_integer("ticks") == 0);
    REQUIRE(env.client().bus->publish_local_state(fnv1a_32("remote.health"), rb, SendFlags::Reliable).has_value());
    REQUIRE(env.cluster.run_until([&] { return lua.global_integer("remote_updates") == 1; }, 200'000));
    env.cluster.run_until([] { return false; }, 50'000);
    CHECK(lua.global_integer("remote_updates") == 1);
    CHECK(env.watcher.size() == 1); // old watch removed, new one added
    CHECK(lua.error_count() == 0);
}

TEST_CASE("Lua syntax, runtime and nil errors are isolated from the host", "[script][lua]") {
    ScriptEnv env;
    script::LuaScriptHost lua(env.ctx);

    SECTION("syntax error") {
        const auto r = lua.load_string("this is not lua (", "=broken");
        CHECK(r.code() == ErrorCode::ScriptLoadFailed);
        CHECK_FALSE(lua.loaded());
        CHECK(lua.error_count() == 1);
        CHECK(lua.last_error().find("syntax") != std::string::npos);
    }
    SECTION("runtime error while loading") {
        const auto r = lua.load_string("error('boom at load')", "=boom");
        CHECK(r.code() == ErrorCode::ScriptRuntimeError);
        CHECK(r.error().message.find("boom at load") != std::string::npos);
        CHECK_FALSE(lua.loaded());
    }
    SECTION("nil dereference and bad arguments inside callbacks") {
        REQUIRE(lua.load_string(R"(
            calls = 0
            vespera.on_tick(function(frame)
                calls = calls + 1
                if frame % 3 == 0 then local t = nil; return t.field end   -- nil index
                if frame % 3 == 1 then return vespera.memory.read_i32("not an address") end
                error("explicit failure")
            end)
            vespera.sync.register_property(vespera.sync.hash_key("bad"), function() local x = nil; x() end)
        )", "=faulty").has_value());
        hook::FrameContext frame;
        for (int i = 0; i < 9; ++i) {
            frame.frame_index = static_cast<uint64_t>(i);
            lua.dispatch_tick(frame);
        }
        CHECK(lua.global_integer("calls") == 9);
        CHECK(lua.error_count() == 9);
        std::byte b[1]{};
        REQUIRE(env.client().bus->publish_local_state(fnv1a_32("bad"), b, SendFlags::Reliable).has_value());
        REQUIRE(env.cluster.run_until([&] { return lua.error_count() == 10; }, 200'000));
        CHECK(lua.last_error().find("property callback") != std::string::npos);
        CHECK(lua.loaded()); // still alive and usable
        CHECK(lua.execute("calls = calls + 100").has_value());
        CHECK(lua.global_integer("calls") == 109);
    }
    SECTION("invalid memory is reported as nil, err - not a crash") {
        REQUIRE(lua.load_string(R"(
            local v, err = vespera.memory.read_i32(0x10)
            null_err = (v == nil and err ~= nil) and 1 or 0
            local ok_w, werr = vespera.memory.write_u32(0, 5)
            write_err = (ok_w == nil and werr ~= nil) and 1 or 0
            local base = vespera.memory.module_base("")
            has_base = base and 1 or 0
            local missing = vespera.memory.module_base("no_such_module.dll")
            missing_nil = (missing == nil) and 1 or 0
            local chain = vespera.pointer_chain.module("", 0, {0x7FFFFFFF0000, 8})
            local addr, cerr = chain:resolve()
            chain_err = (addr == nil and cerr ~= nil) and 1 or 0
            local hit = vespera.memory.scan_pattern("", "4D 5A")   -- 'MZ' header
            scan_ok = (hit == base) and 1 or 0
        )", "=memory").has_value());
        CHECK(lua.global_integer("null_err") == 1);
        CHECK(lua.global_integer("write_err") == 1);
        CHECK(lua.global_integer("has_base") == 1);
        CHECK(lua.global_integer("missing_nil") == 1);
        CHECK(lua.global_integer("chain_err") == 1);
        CHECK(lua.global_integer("scan_ok") == 1);
        CHECK(lua.error_count() == 0);
    }
    SECTION("unsafe libraries are not exposed") {
        REQUIRE(lua.load_string("has_io = io and 1 or 0; has_os = os and 1 or 0; has_dofile = dofile and 1 or 0",
                                "=sandbox")
                    .has_value());
        CHECK(lua.global_integer("has_io") == 0);
        CHECK(lua.global_integer("has_os") == 0);
        CHECK(lua.global_integer("has_dofile") == 0);
    }
}

// Vespera M2 tests: ITransport contract (Loopback + ENet), LinkProfile
// determinism, NetBridge stress / sync mode / telemetry.

#include "vespera/net/enet_transport.hpp"
#include "vespera/net/loopback_transport.hpp"
#include "vespera/net/net_bridge.hpp"

#include <catch2/catch_template_test_macros.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <new>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

// ---------------------------------------------------------------------------
// Allocation counter (for the "record() never allocates" check)
// ---------------------------------------------------------------------------
namespace {
std::atomic<uint64_t> g_allocations{0};
}

void* operator new(std::size_t size) {
    g_allocations.fetch_add(1, std::memory_order_relaxed);
    if (void* p = std::malloc(size ? size : 1)) return p;
    throw std::bad_alloc{};
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }

using namespace vespera;
using namespace vespera::net;
using namespace std::chrono_literals;

namespace {

std::vector<std::byte> make_payload(uint32_t seq, std::size_t size = 64) {
    std::vector<std::byte> out(std::max<std::size_t>(size, 8));
    std::memcpy(out.data(), &seq, sizeof(seq));
    for (std::size_t i = sizeof(seq); i < out.size(); ++i) out[i] = static_cast<std::byte>((seq + i) & 0xFF);
    return out;
}

uint32_t seq_of(const std::vector<std::byte>& payload) {
    uint32_t seq = 0;
    if (payload.size() >= sizeof(seq)) std::memcpy(&seq, payload.data(), sizeof(seq));
    return seq;
}

bool payload_intact(const std::vector<std::byte>& payload) {
    const uint32_t seq = seq_of(payload);
    for (std::size_t i = sizeof(seq); i < payload.size(); ++i) {
        if (payload[i] != static_cast<std::byte>((seq + i) & 0xFF)) return false;
    }
    return true;
}

std::span<const std::byte> as_span(const std::vector<std::byte>& v) { return {v.data(), v.size()}; }

struct Endpoint {
    std::unique_ptr<ITransport> t;
    std::vector<NetEvent> events;

    void poll() { t->poll(events); }
    std::size_t count(NetEventType type) const {
        return static_cast<std::size_t>(
            std::count_if(events.begin(), events.end(), [&](const NetEvent& e) { return e.type == type; }));
    }
    std::vector<const NetEvent*> packets(ChannelId ch) const {
        std::vector<const NetEvent*> out;
        for (const auto& e : events) {
            if (e.type == NetEventType::PacketReceived && e.channel == ch) out.push_back(&e);
        }
        return out;
    }
    PeerId first_peer(NetEventType type) const {
        for (const auto& e : events) {
            if (e.type == type) return e.peer;
        }
        return kInvalidPeerId;
    }
};

template <typename Pred>
bool pump_until(std::initializer_list<Endpoint*> eps, Pred pred, std::chrono::milliseconds timeout = 5000ms) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        for (Endpoint* e : eps) e->poll();
        if (pred()) return true;
        std::this_thread::sleep_for(1ms);
    }
    for (Endpoint* e : eps) e->poll();
    return pred();
}

TransportConfig host_config() {
    TransportConfig cfg;
    cfg.bind_address = "127.0.0.1";
    cfg.port = 0;
    cfg.max_peers = 8;
    cfg.channel_count = 4;
    cfg.timeout_ms = 3000;
    return cfg;
}

struct LoopbackFactory {
    std::shared_ptr<LoopbackHub> hub = LoopbackHub::create();
    std::unique_ptr<ITransport> make() { return std::make_unique<LoopbackTransport>(hub); }
    static uint16_t port_of(ITransport& t) { return static_cast<LoopbackTransport&>(t).bound_port(); }
};

struct EnetFactory {
    std::unique_ptr<ITransport> make() {
        TransportConfig client = host_config();
        return std::make_unique<EnetTransport>(nullptr, client);
    }
    static uint16_t port_of(ITransport& t) { return static_cast<EnetTransport&>(t).bound_port(); }
};

template <typename F>
std::string endpoint_of(F&, ITransport& host) {
    return "127.0.0.1:" + std::to_string(F::port_of(host));
}

// Host + n clients, all connected (each client saw PeerConnected, host saw n).
template <typename F>
void connect_star(F& factory, Endpoint& host, std::vector<Endpoint>& clients) {
    host.t = factory.make();
    REQUIRE(host.t->start_host(host_config()).has_value());
    REQUIRE(F::port_of(*host.t) != 0);
    const std::string ep = endpoint_of(factory, *host.t);
    for (auto& c : clients) {
        c.t = factory.make();
        REQUIRE(c.t->connect(ep).has_value());
    }
    const bool ok = pump_until({&host}, [&] {
        for (auto& c : clients) c.poll();
        if (host.count(NetEventType::PeerConnected) != clients.size()) return false;
        return std::all_of(clients.begin(), clients.end(),
                           [](const Endpoint& c) { return c.count(NetEventType::PeerConnected) == 1; });
    });
    REQUIRE(ok);
}

} // namespace

// ===========================================================================
// Metrics
// ===========================================================================
TEST_CASE("LatencySampler computes nearest-rank percentiles", "[net][metrics]") {
    LatencySampler s(1000);
    for (int i = 1; i <= 100; ++i) s.record(static_cast<double>(i));
    const LatencySummary sum = s.summarize();
    CHECK(sum.sample_count == 100);
    CHECK(sum.p50_us == 50.0);
    CHECK(sum.p95_us == 95.0);
    CHECK(sum.p99_us == 99.0);
    CHECK(sum.max_us == 100.0);

    LatencySampler ring(10);
    for (int i = 1; i <= 1000; ++i) ring.record(static_cast<double>(i));
    const LatencySummary r = ring.summarize();
    CHECK(r.sample_count == 1000); // total ever recorded
    CHECK(r.p50_us == 995.0);      // window = 991..1000
    CHECK(r.max_us == 1000.0);

    LatencySampler empty(16);
    CHECK(empty.summarize().sample_count == 0);
    CHECK(empty.summarize().max_us == 0.0);
}

TEST_CASE("LatencySampler::record never allocates", "[net][metrics]") {
    LatencySampler s(4096);
    const uint64_t before = g_allocations.load();
    for (int i = 0; i < 100000; ++i) s.record_us(static_cast<uint64_t>(i));
    CHECK(g_allocations.load() == before);
    CHECK(s.count() == 100000);
}

// ===========================================================================
// ITransport contract: identical expectations for Loopback and ENet
// ===========================================================================
TEMPLATE_TEST_CASE("ITransport contract", "[net][contract]", LoopbackFactory, EnetFactory) {
    TestType factory;

    SECTION("host and client see each other connect") {
        Endpoint host;
        std::vector<Endpoint> clients(1);
        connect_star(factory, host, clients);
        CHECK(host.t->is_host());
        CHECK_FALSE(clients[0].t->is_host());
        CHECK(host.first_peer(NetEventType::PeerConnected) != kInvalidPeerId);
        CHECK(clients[0].first_peer(NetEventType::PeerConnected) != kInvalidPeerId);
        CHECK(host.t->local_peer_id() != kInvalidPeerId);
        CHECK(clients[0].t->local_peer_id() != kInvalidPeerId);
        for (const auto& e : host.events) CHECK(e.timestamp_us != 0);
    }

    SECTION("reliable packets arrive intact and in order, both directions") {
        Endpoint host;
        std::vector<Endpoint> clients(1);
        connect_star(factory, host, clients);
        Endpoint& client = clients[0];
        const PeerId host_id = client.first_peer(NetEventType::PeerConnected);
        const PeerId client_id = host.first_peer(NetEventType::PeerConnected);
        constexpr uint32_t kCount = 200;
        for (uint32_t i = 0; i < kCount; ++i) {
            const auto p = make_payload(i, 64 + (i % 7) * 100);
            REQUIRE(client.t->send(host_id, 1, as_span(p), SendFlags::Reliable).has_value());
            REQUIRE(host.t->send(client_id, 2, as_span(p), SendFlags::Reliable).has_value());
        }
        REQUIRE(pump_until({&host, &client}, [&] {
            return host.packets(1).size() == kCount && client.packets(2).size() == kCount;
        }));
        for (uint32_t i = 0; i < kCount; ++i) {
            const NetEvent& a = *host.packets(1)[i];
            const NetEvent& b = *client.packets(2)[i];
            CHECK(seq_of(a.payload) == i);
            CHECK(seq_of(b.payload) == i);
            CHECK(a.peer == client_id);
            CHECK(b.peer == host_id);
            CHECK(payload_intact(a.payload));
            CHECK(payload_intact(b.payload));
            CHECK(a.timestamp_us != 0);
        }
        const TransportStats cs = client.t->stats();
        const TransportStats hs = host.t->stats();
        CHECK(cs.packets_sent == kCount);
        CHECK(cs.packets_received == kCount);
        CHECK(hs.packets_received == kCount);
        CHECK(cs.payload_bytes_sent == hs.payload_bytes_received);
        CHECK(cs.bytes_sent >= cs.payload_bytes_sent);
        CHECK(hs.bytes_received >= hs.payload_bytes_received);
    }

    SECTION("unreliable packets are delivered on a clean link") {
        Endpoint host;
        std::vector<Endpoint> clients(1);
        connect_star(factory, host, clients);
        Endpoint& client = clients[0];
        const PeerId host_id = client.first_peer(NetEventType::PeerConnected);
        constexpr uint32_t kCount = 100;
        for (uint32_t i = 0; i < kCount; ++i) {
            const auto p = make_payload(i);
            REQUIRE(client.t->send(host_id, 0, as_span(p), SendFlags::Unreliable).has_value());
            REQUIRE(client.t->send(host_id, 3, as_span(p), SendFlags::UnreliableNoDelay).has_value());
            if (i % 10 == 9) client.poll(); // let ENet flush in small bursts
        }
        pump_until({&host, &client}, [&] {
            return host.packets(0).size() == kCount && host.packets(3).size() == kCount;
        }, 2000ms);
        CHECK(host.packets(0).size() >= kCount * 9 / 10);
        CHECK(host.packets(3).size() >= kCount * 9 / 10);
        for (const NetEvent* e : host.packets(3)) CHECK(payload_intact(e->payload));
    }

    SECTION("broadcast reaches every connected client") {
        Endpoint host;
        std::vector<Endpoint> clients(3);
        connect_star(factory, host, clients);
        const auto p = make_payload(42);
        REQUIRE(host.t->broadcast(1, as_span(p), SendFlags::Reliable).has_value());
        REQUIRE(pump_until({&host}, [&] {
            for (auto& c : clients) c.poll();
            return std::all_of(clients.begin(), clients.end(),
                               [](const Endpoint& c) { return c.packets(1).size() == 1; });
        }));
        for (auto& c : clients) CHECK(seq_of(c.packets(1)[0]->payload) == 42);
        CHECK(host.t->stats().packets_sent == 3);

        // A client broadcast reaches the host.
        REQUIRE(clients[0].t->broadcast(2, as_span(p), SendFlags::Reliable).has_value());
        REQUIRE(pump_until({&host, &clients[0]}, [&] { return host.packets(2).size() == 1; }));
    }

    SECTION("graceful disconnect is detected by the other side") {
        Endpoint host;
        std::vector<Endpoint> clients(2);
        connect_star(factory, host, clients);
        // Learn client 0's id on the host from a tagged packet.
        const auto tag = make_payload(7);
        const PeerId host_id = clients[0].first_peer(NetEventType::PeerConnected);
        REQUIRE(clients[0].t->send(host_id, 0, as_span(tag), SendFlags::Reliable).has_value());
        REQUIRE(pump_until({&host, &clients[0]}, [&] { return host.packets(0).size() == 1; }));
        const PeerId client0_id = host.packets(0)[0]->peer;

        clients[0].t->shutdown();
        REQUIRE(pump_until({&host, &clients[1]}, [&] { return host.count(NetEventType::PeerDisconnected) == 1; }));
        CHECK(host.first_peer(NetEventType::PeerDisconnected) == client0_id);
        CHECK(host.t->send(client0_id, 0, as_span(tag), SendFlags::Reliable).code() == ErrorCode::NetPeerNotFound);
        // The remaining client is unaffected.
        CHECK(clients[1].count(NetEventType::PeerDisconnected) == 0);

        // Host shutdown is detected by the remaining client.
        host.t->shutdown();
        REQUIRE(pump_until({&clients[1]}, [&] { return clients[1].count(NetEventType::PeerDisconnected) == 1; }));
        clients[0].t->shutdown(); // idempotent
    }

    SECTION("invalid usage is reported through Result") {
        auto idle = factory.make();
        const auto p = make_payload(1);
        CHECK(idle->send(1, 0, as_span(p), SendFlags::Reliable).code() == ErrorCode::NetNotInitialized);
        CHECK(idle->broadcast(0, as_span(p), SendFlags::Reliable).code() == ErrorCode::NetNotInitialized);
        CHECK(idle->connect("not-an-endpoint").code() == ErrorCode::InvalidArgument);
        std::vector<NetEvent> none;
        idle->poll(none);
        CHECK(none.empty());

        Endpoint host;
        std::vector<Endpoint> clients(1);
        connect_star(factory, host, clients);
        CHECK(host.t->send(0xDEADBEEF, 0, as_span(p), SendFlags::Reliable).code() == ErrorCode::NetPeerNotFound);
        const PeerId client_id = host.first_peer(NetEventType::PeerConnected);
        CHECK(host.t->send(client_id, 200, as_span(p), SendFlags::Reliable).code() == ErrorCode::InvalidArgument);
        CHECK(host.t->start_host(host_config()).code() == ErrorCode::InvalidArgument);
        CHECK(host.t->stats().send_failures == 2);
    }
}

// ===========================================================================
// Lifecycle: several ENet instances in one process
// ===========================================================================
TEST_CASE("Concurrent EnetTransport instances share one ENet runtime safely", "[net][enet]") {
    REQUIRE(EnetRuntimeGuard::active_count() == 0);
    constexpr int kThreads = 6;
    constexpr int kRounds = 3;
    std::atomic<int> failures{0};
    for (int round = 0; round < kRounds; ++round) {
        std::vector<std::thread> threads;
        for (int t = 0; t < kThreads; ++t) {
            threads.emplace_back([&] {
                EnetFactory f;
                Endpoint host;
                Endpoint client;
                host.t = f.make();
                client.t = f.make();
                if (!host.t->start_host(host_config())) { ++failures; return; }
                if (!client.t->connect(endpoint_of(f, *host.t))) { ++failures; return; }
                if (!pump_until({&host, &client}, [&] {
                        return host.count(NetEventType::PeerConnected) == 1 &&
                               client.count(NetEventType::PeerConnected) == 1;
                    })) { ++failures; return; }
                const PeerId host_id = client.first_peer(NetEventType::PeerConnected);
                for (uint32_t i = 0; i < 20; ++i) {
                    const auto p = make_payload(i);
                    if (!client.t->send(host_id, 0, as_span(p), SendFlags::Reliable)) ++failures;
                }
                if (!pump_until({&host, &client}, [&] { return host.packets(0).size() == 20; })) ++failures;
                client.t->shutdown();
                host.t->shutdown();
            });
        }
        for (auto& th : threads) th.join();
    }
    CHECK(failures.load() == 0);
    CHECK(EnetRuntimeGuard::active_count() == 0);

    // Overlapping guard lifetimes never deinitialise early.
    auto g1 = EnetRuntimeGuard::acquire();
    REQUIRE(g1.has_value());
    {
        auto g2 = EnetRuntimeGuard::acquire();
        REQUIRE(g2.has_value());
        CHECK(EnetRuntimeGuard::active_count() == 2);
    }
    CHECK(EnetRuntimeGuard::active_count() == 1);
    EnetFactory f;
    Endpoint host;
    host.t = f.make();
    REQUIRE(host.t->start_host(host_config()).has_value()); // runtime still alive
    host.t->shutdown();
    g1.value().release();
    CHECK(EnetRuntimeGuard::active_count() == 0);
}

// ===========================================================================
// LinkProfile: deterministic impairment
// ===========================================================================
namespace {

struct ImpairmentTrace {
    std::vector<std::tuple<uint32_t, ChannelId, uint64_t>> deliveries; // seq, channel, arrival (sim us)
    TransportStats sender;
    TransportStats receiver;
    std::vector<uint64_t> sent_at; // per seq
};

ImpairmentTrace run_impairment(const LinkProfile& profile, uint32_t unreliable, uint32_t reliable) {
    auto hub = LoopbackHub::create(LoopbackClock::Simulated);
    LoopbackTransport host(hub);
    LoopbackTransport client(hub, profile);
    TransportConfig cfg = host_config();
    REQUIRE(host.start_host(cfg).has_value());
    REQUIRE(client.connect(std::to_string(host.bound_port())).has_value());
    std::vector<NetEvent> host_events;
    std::vector<NetEvent> client_events;
    host.poll(host_events);
    client.poll(client_events);
    REQUIRE(client_events.size() == 1);
    const PeerId host_id = client_events[0].peer;
    host_events.clear();

    ImpairmentTrace trace;
    const uint32_t total = unreliable + reliable;
    trace.sent_at.resize(total);
    uint32_t next = 0;
    // One datagram per simulated millisecond, then drain for 5 simulated seconds.
    for (uint32_t tick = 0; tick < total + 5000; ++tick) {
        if (next < total) {
            const bool is_reliable = next >= unreliable;
            const auto p = make_payload(next);
            trace.sent_at[next] = hub->now_us();
            REQUIRE(client.send(host_id, is_reliable ? 1 : 0, as_span(p),
                                is_reliable ? SendFlags::Reliable : SendFlags::Unreliable).has_value());
            ++next;
        }
        host.poll(host_events);
        for (auto& e : host_events) {
            if (e.type == NetEventType::PacketReceived) {
                trace.deliveries.emplace_back(seq_of(e.payload), e.channel, hub->now_us());
            }
        }
        host_events.clear();
        hub->advance_us(1000);
    }
    trace.sender = client.stats();
    trace.receiver = host.stats();
    return trace;
}

} // namespace

TEST_CASE("LinkProfile impairment is reproducible for a fixed seed", "[net][loopback][impairment]") {
    LinkProfile profile;
    profile.base_oneway_ms = 20;
    profile.jitter_ms = 10;
    profile.loss_rate = 0.10;
    profile.reorder_rate = 0.05;
    profile.seed = 1234;

    const ImpairmentTrace a = run_impairment(profile, 2000, 500);
    const ImpairmentTrace b = run_impairment(profile, 2000, 500);
    CHECK(a.deliveries == b.deliveries);
    CHECK(a.sender.packets_dropped_simulated == b.sender.packets_dropped_simulated);
    CHECK(a.sender.retransmissions_simulated == b.sender.retransmissions_simulated);
    CHECK(a.sender.bytes_sent == b.sender.bytes_sent);

    LinkProfile other = profile;
    other.seed = 98765;
    const ImpairmentTrace c = run_impairment(other, 2000, 500);
    CHECK(c.deliveries != a.deliveries);

    // Unreliable: delivered + simulated drops == sent; loss close to 10%.
    std::size_t unreliable_delivered = 0;
    std::size_t reliable_delivered = 0;
    bool reordered = false;
    uint32_t last_unreliable = 0;
    uint32_t last_reliable = 0;
    bool first_reliable = true;
    for (const auto& [seq, ch, at] : a.deliveries) {
        const uint64_t latency = at - a.sent_at[seq];
        CHECK(latency >= 20'000); // never faster than the base one-way delay
        if (ch == 0) {
            ++unreliable_delivered;
            CHECK(latency <= 20'000 + 10'000 + 10'000 + 1'000); // base + jitter + reorder extra + 1 tick
            if (seq < last_unreliable) reordered = true;
            last_unreliable = std::max(last_unreliable, seq);
        } else {
            ++reliable_delivered;
            if (!first_reliable) CHECK(seq > last_reliable); // ordered
            last_reliable = seq;
            first_reliable = false;
        }
    }
    CHECK(unreliable_delivered + a.sender.packets_dropped_simulated == 2000);
    const double loss = static_cast<double>(a.sender.packets_dropped_simulated) / 2000.0;
    CHECK(loss > 0.07);
    CHECK(loss < 0.13);
    CHECK(reordered);
    // Reliable: never lost, but retransmissions were simulated.
    CHECK(reliable_delivered == 500);
    CHECK(a.sender.retransmissions_simulated > 0);
    CHECK(a.receiver.packets_received == unreliable_delivered + reliable_delivered);
    CHECK(a.sender.bytes_sent ==
          (2000 + 500 + a.sender.retransmissions_simulated) * (64 + LoopbackTransport::kSimulatedHeaderBytes));
}

TEST_CASE("Reliable loopback traffic survives heavy loss with retransmission delay", "[net][loopback][impairment]") {
    LinkProfile profile;
    profile.base_oneway_ms = 10;
    profile.loss_rate = 0.5;
    profile.seed = 7;
    const ImpairmentTrace t = run_impairment(profile, 0, 400);
    REQUIRE(t.deliveries.size() == 400);
    CHECK(t.sender.packets_dropped_simulated == 0);
    CHECK(t.sender.retransmissions_simulated > 100); // ~50% of attempts lost
    uint64_t worst = 0;
    for (const auto& [seq, ch, at] : t.deliveries) worst = std::max(worst, at - t.sent_at[seq]);
    CHECK(worst > 10'000 + 21'000); // at least one retransmission timeout (RTO = 21 ms)

    LinkProfile clean;
    const ImpairmentTrace z = run_impairment(clean, 300, 300);
    CHECK(z.deliveries.size() == 600);
    CHECK(z.sender.packets_dropped_simulated == 0);
    CHECK(z.sender.retransmissions_simulated == 0);
}

// ===========================================================================
// NetBridge
// ===========================================================================
namespace {

// Game thread: 60 Hz frames; sends kTotal reliable messages in kPerFrame
// batches to the first connected peer and verifies the kTotal it receives.
struct GameThreadResult {
    uint32_t received{0};
    bool in_order{true};
    bool intact{true};
    uint32_t send_failures{0};
    int frames{0};
    bool timed_out{false};
};

GameThreadResult run_game_thread(NetBridge& bridge, uint32_t total, uint32_t per_frame) {
    GameThreadResult r;
    std::vector<NetEvent> events;
    PeerId peer = kInvalidPeerId;
    uint32_t sent = 0;
    const auto frame = std::chrono::microseconds(16'667);
    auto next = std::chrono::steady_clock::now();
    const auto deadline = next + 60s;
    while (r.received < total || sent < total) {
        if (std::chrono::steady_clock::now() > deadline) {
            r.timed_out = true;
            break;
        }
        events.clear();
        bridge.drain_events(events);
        for (const NetEvent& e : events) {
            if (e.type == NetEventType::PeerConnected && peer == kInvalidPeerId) peer = e.peer;
            if (e.type != NetEventType::PacketReceived) continue;
            if (seq_of(e.payload) != r.received) r.in_order = false;
            if (!payload_intact(e.payload)) r.intact = false;
            ++r.received;
        }
        if (peer != kInvalidPeerId) {
            for (uint32_t i = 0; i < per_frame && sent < total; ++i, ++sent) {
                const auto p = make_payload(sent);
                if (!bridge.enqueue_send(peer, 1, as_span(p), SendFlags::Reliable)) ++r.send_failures;
            }
        }
        ++r.frames;
        next += frame;
        std::this_thread::sleep_until(next);
    }
    return r;
}

} // namespace

TEMPLATE_TEST_CASE("NetBridge moves 10,000 reliable messages each way at 60 Hz", "[net][bridge][stress]",
                   LoopbackFactory, EnetFactory) {
    TestType factory;
    auto host_t = factory.make();
    auto client_t = factory.make();
    REQUIRE(host_t->start_host(host_config()).has_value());
    REQUIRE(client_t->connect(endpoint_of(factory, *host_t)).has_value());

    NetBridgeConfig cfg;
    cfg.outbound_capacity = 1024;
    cfg.inbound_capacity = 1024;
    NetBridge host_bridge(std::move(host_t), cfg);
    NetBridge client_bridge(std::move(client_t), cfg);
    REQUIRE(host_bridge.start().has_value());
    REQUIRE(client_bridge.start().has_value());
    CHECK(host_bridge.running());
    CHECK(host_bridge.start().code() == ErrorCode::InvalidArgument); // already running

    constexpr uint32_t kTotal = 10'000;
    constexpr uint32_t kPerFrame = 100; // 100 frames ~= 1.7 s at 60 Hz
    GameThreadResult host_result;
    GameThreadResult client_result;
    std::thread host_game([&] { host_result = run_game_thread(host_bridge, kTotal, kPerFrame); });
    std::thread client_game([&] { client_result = run_game_thread(client_bridge, kTotal, kPerFrame); });
    host_game.join();
    client_game.join();

    for (const GameThreadResult* r : {&host_result, &client_result}) {
        CHECK_FALSE(r->timed_out);
        CHECK(r->received == kTotal);
        CHECK(r->in_order);
        CHECK(r->intact);
        CHECK(r->send_failures == 0);
        CHECK(r->frames >= 100);
    }

    const auto t0 = std::chrono::steady_clock::now();
    client_bridge.stop();
    host_bridge.stop();
    CHECK(std::chrono::steady_clock::now() - t0 < 2s); // clean, prompt join
    CHECK_FALSE(client_bridge.running());
    CHECK_FALSE(host_bridge.running());
    client_bridge.stop(); // idempotent

    for (NetBridge* b : {&host_bridge, &client_bridge}) {
        const BridgeMetrics m = b->metrics();
        CHECK(m.outbound_enqueued == kTotal);
        CHECK(m.outbound_dropped == 0);
        CHECK(m.outbound_sent == kTotal);
        CHECK(m.outbound_send_failed == 0);
        CHECK(m.outbound_bytes_enqueued == uint64_t{kTotal} * 64);
        CHECK(m.inbound_delivered == kTotal + 1); // + PeerConnected
        CHECK(m.inbound_dropped == 0);
        CHECK(m.inbound_bytes_delivered == uint64_t{kTotal} * 64);
        CHECK(m.outbound_high_watermark >= 1);
        CHECK(m.outbound_high_watermark <= b->outbound_capacity());
        CHECK(m.inbound_high_watermark >= 1);
        CHECK(m.inbound_high_watermark <= b->inbound_capacity());
        for (const LatencySummary* s : {&m.game_drain_latency, &m.game_enqueue_latency,
                                        &m.enqueue_to_send_latency, &m.recv_to_game_latency}) {
            CHECK(s->sample_count > 0);
            CHECK(s->p50_us <= s->p95_us);
            CHECK(s->p95_us <= s->p99_us);
            CHECK(s->p99_us <= s->max_us);
        }
        CHECK(m.game_enqueue_latency.sample_count == kTotal);
        CHECK(m.enqueue_to_send_latency.sample_count == kTotal);
        CHECK(m.recv_to_game_latency.sample_count == kTotal + 1);
        CHECK(b->transport().stats().packets_received == kTotal);
    }
    host_bridge.transport().shutdown();
    client_bridge.transport().shutdown();
}

namespace {

// Decorator that records which thread touches the transport.
class ThreadCheckingTransport final : public ITransport {
public:
    explicit ThreadCheckingTransport(std::unique_ptr<ITransport> inner) : inner_(std::move(inner)) {}

    Result<void> start_host(const TransportConfig& cfg) override { note(); return inner_->start_host(cfg); }
    Result<void> connect(std::string_view ep) override { note(); return inner_->connect(ep); }
    void shutdown() override { note(); inner_->shutdown(); }
    Result<void> send(PeerId p, ChannelId c, std::span<const std::byte> d, SendFlags f) override {
        note();
        ++sends;
        return inner_->send(p, c, d, f);
    }
    Result<void> broadcast(ChannelId c, std::span<const std::byte> d, SendFlags f) override {
        note();
        ++sends;
        return inner_->broadcast(c, d, f);
    }
    void poll(std::vector<NetEvent>& out) override { note(); ++polls; inner_->poll(out); }
    PeerId local_peer_id() const noexcept override { return inner_->local_peer_id(); }
    bool is_host() const noexcept override { return inner_->is_host(); }
    TransportStats stats() const noexcept override { return inner_->stats(); }

    std::atomic<bool> foreign_thread{false};
    std::thread::id owner = std::this_thread::get_id();
    int sends{0};
    int polls{0};

private:
    void note() {
        if (std::this_thread::get_id() != owner) foreign_thread = true;
    }
    std::unique_ptr<ITransport> inner_;
};

} // namespace

TEST_CASE("NetBridge pump_on_game_thread keeps every transport call on the game thread", "[net][bridge][sync]") {
    auto hub = LoopbackHub::create();
    Endpoint host;
    host.t = std::make_unique<LoopbackTransport>(hub);
    REQUIRE(host.t->start_host(host_config()).has_value());

    auto checker = std::make_unique<ThreadCheckingTransport>(std::make_unique<LoopbackTransport>(hub));
    ThreadCheckingTransport& probe = *checker;
    REQUIRE(probe.connect(std::to_string(static_cast<LoopbackTransport&>(*host.t).bound_port())).has_value());

    NetBridgeConfig cfg;
    cfg.pump_on_game_thread = true;
    NetBridge bridge(std::move(checker), cfg);
    REQUIRE(bridge.sync_mode());
    REQUIRE(bridge.start().has_value());
    CHECK_FALSE(bridge.running()); // no network thread in sync mode
    std::this_thread::sleep_for(20ms);
    CHECK(probe.polls == 0); // nobody pumps behind our back

    std::vector<NetEvent> events;
    REQUIRE(bridge.pump_sync().has_value());
    bridge.drain_events(events);
    REQUIRE(events.size() == 1);
    REQUIRE(events[0].type == NetEventType::PeerConnected);
    const PeerId host_id = events[0].peer;

    const auto p = make_payload(5);
    REQUIRE(bridge.enqueue_send(host_id, 0, as_span(p)).has_value());
    REQUIRE(bridge.enqueue_broadcast(1, as_span(p)).has_value());
    host.poll();
    CHECK(host.packets(0).empty()); // not sent until the game thread pumps
    CHECK(probe.sends == 0);
    REQUIRE(bridge.pump_sync().has_value());
    CHECK(probe.sends == 2);
    REQUIRE(pump_until({&host}, [&] { return host.packets(0).size() == 1 && host.packets(1).size() == 1; }));

    // Host reply arrives only through pump_sync + drain_events.
    const PeerId client_id = host.first_peer(NetEventType::PeerConnected);
    REQUIRE(host.t->send(client_id, 2, as_span(p), SendFlags::Reliable).has_value());
    events.clear();
    for (int i = 0; i < 100 && events.empty(); ++i) {
        REQUIRE(bridge.pump_sync().has_value());
        bridge.drain_events(events);
        std::this_thread::sleep_for(1ms);
    }
    REQUIRE(events.size() == 1);
    CHECK(events[0].channel == 2);
    CHECK_FALSE(probe.foreign_thread.load());

    const BridgeMetrics m = bridge.metrics();
    CHECK(m.outbound_sent == 2);
    CHECK(m.inbound_delivered == 2);
    bridge.stop(); // no thread: no-op

    NetBridge async(probe, NetBridgeConfig{});
    CHECK(async.pump_sync().code() == ErrorCode::NetNotInitialized);
}

TEST_CASE("NetBridge accounts for full queues and inbound back-pressure", "[net][bridge]") {
    auto hub = LoopbackHub::create();
    Endpoint host;
    host.t = std::make_unique<LoopbackTransport>(hub);
    REQUIRE(host.t->start_host(host_config()).has_value());
    auto client = std::make_unique<LoopbackTransport>(hub);
    REQUIRE(client->connect(std::to_string(static_cast<LoopbackTransport&>(*host.t).bound_port())).has_value());

    NetBridgeConfig cfg;
    cfg.pump_on_game_thread = true;
    cfg.outbound_capacity = 2;
    cfg.inbound_capacity = 2;
    cfg.inbound_backlog_limit = 1;
    NetBridge bridge(std::move(client), cfg);
    REQUIRE(bridge.start().has_value());

    std::vector<NetEvent> events;
    REQUIRE(bridge.pump_sync().has_value());
    REQUIRE(bridge.drain_events(events) == 1); // PeerConnected
    const PeerId host_id = events[0].peer;
    events.clear();

    // Outbound: capacity 2, third enqueue is rejected and counted.
    const auto p = make_payload(1);
    CHECK(bridge.enqueue_send(host_id, 0, as_span(p)).has_value());
    CHECK(bridge.enqueue_send(host_id, 0, as_span(p)).has_value());
    CHECK(bridge.enqueue_send(host_id, 0, as_span(p)).code() == ErrorCode::NetSendFailed);
    std::vector<std::byte> huge(kMaxPayloadBytes + 1);
    CHECK(bridge.enqueue_send(host_id, 0, as_span(huge)).code() == ErrorCode::InvalidArgument);
    BridgeMetrics m = bridge.metrics();
    CHECK(m.outbound_enqueued == 2);
    CHECK(m.outbound_dropped == 2);
    CHECK(m.outbound_high_watermark == 2);

    // Inbound: 5 packets, queue 2 + backlog 1 -> 2 dropped.
    REQUIRE(pump_until({&host}, [&] { return host.count(NetEventType::PeerConnected) == 1; }));
    const PeerId client_id = host.first_peer(NetEventType::PeerConnected);
    for (uint32_t i = 0; i < 5; ++i) {
        const auto q = make_payload(i);
        REQUIRE(host.t->send(client_id, 0, as_span(q), SendFlags::Reliable).has_value());
    }
    REQUIRE(bridge.pump_sync().has_value());
    m = bridge.metrics();
    CHECK(m.inbound_dropped == 2);
    CHECK(m.inbound_high_watermark == 2);
    CHECK(bridge.drain_events(events, 1) == 1); // max_events honoured
    CHECK(bridge.drain_events(events) == 1);
    REQUIRE(bridge.pump_sync().has_value());    // backlog item forwarded
    CHECK(bridge.drain_events(events) == 1);
    REQUIRE(events.size() == 3);
    CHECK(seq_of(events[0].payload) == 0);
    CHECK(seq_of(events[1].payload) == 1);
    CHECK(seq_of(events[2].payload) == 2);
}

TEST_CASE("NetBridge in async mode stops promptly while idle and when destroyed", "[net][bridge]") {
    auto hub = LoopbackHub::create();
    for (int i = 0; i < 20; ++i) {
        auto t = std::make_unique<LoopbackTransport>(hub);
        TransportConfig cfg = host_config();
        REQUIRE(t->start_host(cfg).has_value());
        NetBridge bridge(std::move(t));
        REQUIRE(bridge.start().has_value());
        std::this_thread::sleep_for(std::chrono::milliseconds(i % 3)); // idle / spinning / asleep
        const auto t0 = std::chrono::steady_clock::now();
        if (i % 2 == 0) bridge.stop(); // odd iterations: destructor joins
        CHECK(std::chrono::steady_clock::now() - t0 < 500ms);
    }
}

// net_echo_cli - Vespera M2 network verification tool.
//
// Interactive / automation:
//   net_echo_cli --backend enet --host [--port 7777] [--once] [--duration-s N]
//   net_echo_cli --backend enet --join 127.0.0.1:7777 [--count 20] [--interval-ms 50]
//   net_echo_cli --backend steam --host            (prints the lobby id)
//   net_echo_cli --backend steam --join <lobby id>
//   --count 0 on --join reads lines from stdin and sends them ("/quit" exits).
//   --pump-on-game-thread runs NetBridge in sync mode (game thread pumps).
//
// Paper benchmarks (reproducible CSV output):
//   net_echo_cli --bench --csv out/bench_m2 [--frames 600] [--pings 1000]
//     bridge_isolation.csv      Direct Sync ENet vs Decoupled NetBridge game-thread cost
//     transport_impairment.csv  RTT / delivery / byte overhead under LinkProfile impairment
//
// Example program: the console Ctrl+C flag below is process-signal plumbing,
// not library state (vespera::net itself holds no globals besides the ENet
// runtime guard).

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <timeapi.h>

#include "vespera/core/spsc_queue.hpp"
#include "vespera/net/enet_transport.hpp"
#include "vespera/net/loopback_transport.hpp"
#include "vespera/net/net_bridge.hpp"
#if defined(VESPERA_HAS_STEAM)
#include "vespera/net/steam_p2p_transport.hpp"
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#pragma comment(lib, "winmm.lib")

using namespace vespera;
using namespace vespera::net;
using namespace std::chrono_literals;

namespace {

std::atomic<bool> g_interrupted{false};

BOOL WINAPI on_console_ctrl(DWORD type) {
    if (type == CTRL_C_EVENT || type == CTRL_BREAK_EVENT || type == CTRL_CLOSE_EVENT) {
        g_interrupted.store(true);
        return TRUE;
    }
    return FALSE;
}

// ---------------------------------------------------------------------------
// Options
// ---------------------------------------------------------------------------
enum class Mode { None, Host, Join, Bench };

struct Options {
    Mode mode{Mode::None};
    std::string backend{"enet"};
    std::string address;
    uint16_t port{7777};
    uint32_t count{10};
    uint32_t interval_ms{50};
    uint32_t payload{64};
    uint32_t duration_s{0}; // host: 0 = until Ctrl+C / --once
    bool once{false};
    bool pump_on_game_thread{false};
    std::filesystem::path csv_dir{"out/bench_m2"};
    uint32_t frames{600};
    uint32_t pings{1000};
};

void usage() {
    std::puts(
        "usage:\n"
        "  net_echo_cli --backend enet|steam --host [--port 7777] [--once] [--duration-s N]\n"
        "  net_echo_cli --backend enet|steam --join <ip:port | lobby id> [--port 7777]\n"
        "               [--count N (0 = stdin)] [--interval-ms 50] [--payload 64]\n"
        "  common: [--pump-on-game-thread]\n"
        "  net_echo_cli --bench --csv <dir> [--frames 600] [--pings 1000]");
}

bool parse_u32(const char* s, uint32_t& out) {
    char* end = nullptr;
    const unsigned long v = std::strtoul(s, &end, 10);
    if (end == s || *end != '\0') return false;
    out = static_cast<uint32_t>(v);
    return true;
}

std::optional<Options> parse(int argc, char** argv) {
    Options o;
    for (int i = 1; i < argc; ++i) {
        const std::string_view a = argv[i];
        auto next = [&]() -> const char* { return i + 1 < argc ? argv[++i] : nullptr; };
        uint32_t v = 0;
        if (a == "--host") {
            o.mode = Mode::Host;
        } else if (a == "--join") {
            const char* s = next();
            if (!s) return std::nullopt;
            o.mode = Mode::Join;
            o.address = s;
        } else if (a == "--bench") {
            o.mode = Mode::Bench;
        } else if (a == "--backend") {
            const char* s = next();
            if (!s) return std::nullopt;
            o.backend = s;
        } else if (a == "--csv") {
            const char* s = next();
            if (!s) return std::nullopt;
            o.csv_dir = s;
        } else if (a == "--once") {
            o.once = true;
        } else if (a == "--pump-on-game-thread") {
            o.pump_on_game_thread = true;
        } else if (a == "--port" || a == "--count" || a == "--interval-ms" || a == "--payload" ||
                   a == "--duration-s" || a == "--frames" || a == "--pings") {
            const char* s = next();
            if (!s || !parse_u32(s, v)) return std::nullopt;
            if (a == "--port") o.port = static_cast<uint16_t>(v);
            if (a == "--count") o.count = v;
            if (a == "--interval-ms") o.interval_ms = v;
            if (a == "--payload") o.payload = std::max<uint32_t>(v, 16);
            if (a == "--duration-s") o.duration_s = v;
            if (a == "--frames") o.frames = std::max<uint32_t>(v, 300);
            if (a == "--pings") o.pings = std::max<uint32_t>(v, 100);
        } else if (a == "--help" || a == "-h") {
            return std::nullopt;
        } else {
            std::fprintf(stderr, "unknown argument: %s\n", argv[i]);
            return std::nullopt;
        }
    }
    if (o.mode == Mode::None) return std::nullopt;
    return o;
}

// ---------------------------------------------------------------------------
// Wire format shared by echo and benchmarks
// ---------------------------------------------------------------------------
constexpr uint32_t kMagic = 0x45505356; // "VSPE"

struct EchoHeader {
    uint32_t magic;
    uint32_t seq;
    uint64_t send_us;
};

std::vector<std::byte> make_packet(uint32_t seq, uint64_t send_us, std::size_t size, std::string_view text = {}) {
    std::vector<std::byte> out(std::max(size, sizeof(EchoHeader) + text.size()));
    const EchoHeader h{kMagic, seq, send_us};
    std::memcpy(out.data(), &h, sizeof(h));
    if (!text.empty()) std::memcpy(out.data() + sizeof(h), text.data(), text.size());
    return out;
}

std::optional<EchoHeader> read_header(const std::vector<std::byte>& p) {
    if (p.size() < sizeof(EchoHeader)) return std::nullopt;
    EchoHeader h;
    std::memcpy(&h, p.data(), sizeof(h));
    if (h.magic != kMagic) return std::nullopt;
    return h;
}

std::string text_of(const std::vector<std::byte>& p) {
    if (p.size() <= sizeof(EchoHeader)) return {};
    std::string s(reinterpret_cast<const char*>(p.data()) + sizeof(EchoHeader), p.size() - sizeof(EchoHeader));
    s.erase(std::find(s.begin(), s.end(), '\0'), s.end());
    return s;
}

std::span<const std::byte> as_span(const std::vector<std::byte>& v) { return {v.data(), v.size()}; }

// Channel encodes the flag so the echo side can mirror it.
constexpr ChannelId kReliableChannel = 0;
constexpr ChannelId kUnreliableChannel = 1;
SendFlags flags_for(ChannelId ch) { return ch == kUnreliableChannel ? SendFlags::Unreliable : SendFlags::Reliable; }

// ---------------------------------------------------------------------------
// Transport factory
// ---------------------------------------------------------------------------
Result<std::unique_ptr<ITransport>> make_transport(const std::string& backend, const TransportConfig& cfg,
                                                   Logger* logger) {
    if (backend == "enet") return std::unique_ptr<ITransport>(std::make_unique<EnetTransport>(logger, cfg));
#if defined(VESPERA_HAS_STEAM)
    if (backend == "steam") return std::unique_ptr<ITransport>(std::make_unique<SteamP2PTransport>(logger, cfg));
#else
    if (backend == "steam") {
        return make_error(ErrorCode::NetNotInitialized,
                          "this build has no Steam backend (configure with STEAMWORKS_SDK_DIR)");
    }
#endif
    return make_error(ErrorCode::InvalidArgument, "unknown backend '" + backend + "'");
}

TransportConfig config_for(const Options& o) {
    TransportConfig cfg;
    cfg.port = o.port;
    cfg.channel_count = 2;
    cfg.max_peers = 16;
    cfg.timeout_ms = 5000;
    cfg.pump_on_game_thread = o.pump_on_game_thread;
    return cfg;
}

// 60 Hz pacing helper.
class FramePacer {
public:
    explicit FramePacer(std::chrono::microseconds period) : period_(period), next_(std::chrono::steady_clock::now()) {}
    void wait() {
        next_ += period_;
        const auto now = std::chrono::steady_clock::now();
        if (next_ < now) next_ = now; // fell behind: do not try to catch up
        std::this_thread::sleep_until(next_);
    }

private:
    std::chrono::microseconds period_;
    std::chrono::steady_clock::time_point next_;
};
constexpr std::chrono::microseconds kFrame60Hz{16'667};

void print_metrics(const char* who, const NetBridge& bridge) {
    const BridgeMetrics m = bridge.metrics();
    std::printf("[%s] bridge: enqueued=%llu sent=%llu dropped=%llu delivered=%llu inbound_dropped=%llu "
                "hwm out/in=%llu/%llu drain p99=%.1fus enqueue->send p99=%.1fus\n",
                who, static_cast<unsigned long long>(m.outbound_enqueued),
                static_cast<unsigned long long>(m.outbound_sent), static_cast<unsigned long long>(m.outbound_dropped),
                static_cast<unsigned long long>(m.inbound_delivered),
                static_cast<unsigned long long>(m.inbound_dropped),
                static_cast<unsigned long long>(m.outbound_high_watermark),
                static_cast<unsigned long long>(m.inbound_high_watermark), m.game_drain_latency.p99_us,
                m.enqueue_to_send_latency.p99_us);
}

void pump_if_sync(NetBridge& bridge) {
    if (bridge.sync_mode()) (void)bridge.pump_sync();
}

// ---------------------------------------------------------------------------
// --host: echo server
// ---------------------------------------------------------------------------
int run_host(const Options& o) {
    auto transport = make_transport(o.backend, config_for(o), nullptr);
    if (!transport) {
        std::fprintf(stderr, "[host] %s\n", transport.error().message.c_str());
        return 2;
    }
    ITransport& t = *transport.value();
    if (auto r = t.start_host(config_for(o)); !r) {
        std::fprintf(stderr, "[host] start_host failed: %s\n", r.error().message.c_str());
        return 2;
    }
    if (auto* enet = dynamic_cast<EnetTransport*>(&t)) {
        std::printf("[host] listening on udp port %u (backend %s)\n", enet->bound_port(), o.backend.c_str());
    } else {
        std::printf("[host] backend %s started, waiting for lobby...\n", o.backend.c_str());
    }
    std::fflush(stdout);

    NetBridgeConfig bcfg;
    bcfg.pump_on_game_thread = o.pump_on_game_thread;
    NetBridge bridge(std::move(transport).value(), bcfg);
    if (auto r = bridge.start(); !r) {
        std::fprintf(stderr, "[host] bridge start failed: %s\n", r.error().message.c_str());
        return 2;
    }

    const auto started = std::chrono::steady_clock::now();
    std::vector<NetEvent> events;
    std::size_t peers = 0;
    bool had_peer = false;
    uint64_t echoed = 0;
    FramePacer pacer(kFrame60Hz);
    while (!g_interrupted.load()) {
        pump_if_sync(bridge);
        events.clear();
        bridge.drain_events(events);
        for (const NetEvent& e : events) {
            switch (e.type) {
            case NetEventType::LobbyCreated:
                std::printf("[host] lobby created: %llu  (join with --join %llu)\n",
                            static_cast<unsigned long long>(e.lobby_id), static_cast<unsigned long long>(e.lobby_id));
                break;
            case NetEventType::PeerConnected:
                ++peers;
                had_peer = true;
                std::printf("[host] peer %llu connected (%zu online)\n", static_cast<unsigned long long>(e.peer), peers);
                break;
            case NetEventType::PeerDisconnected:
                peers = peers ? peers - 1 : 0;
                std::printf("[host] peer %llu disconnected (%zu online)\n", static_cast<unsigned long long>(e.peer),
                            peers);
                break;
            case NetEventType::PacketReceived: {
                const std::string text = text_of(e.payload);
                if (!text.empty()) {
                    std::printf("[host] <- %llu: %s\n", static_cast<unsigned long long>(e.peer), text.c_str());
                }
                if (bridge.enqueue_send(e.peer, e.channel, as_span(e.payload), flags_for(e.channel))) ++echoed;
                break;
            }
            default: break;
            }
            std::fflush(stdout);
        }
        if (o.once && had_peer && peers == 0) break;
        if (o.duration_s != 0 && std::chrono::steady_clock::now() - started > std::chrono::seconds(o.duration_s)) break;
        pump_if_sync(bridge); // sync mode: push this frame's echoes out now
        pacer.wait();
    }
    pump_if_sync(bridge);
    std::printf("[host] echoed %llu packets, shutting down\n", static_cast<unsigned long long>(echoed));
    bridge.stop();
    bridge.transport().shutdown();
    print_metrics("host", bridge);
    return 0;
}

// ---------------------------------------------------------------------------
// --join: client
// ---------------------------------------------------------------------------
int run_join(const Options& o) {
    TransportConfig cfg = config_for(o);
    auto transport = make_transport(o.backend, cfg, nullptr);
    if (!transport) {
        std::fprintf(stderr, "[join] %s\n", transport.error().message.c_str());
        return 2;
    }
    std::string endpoint = o.address;
    if (o.backend == "enet" && endpoint.find(':') == std::string::npos) endpoint += ":" + std::to_string(o.port);
    if (auto r = transport.value()->connect(endpoint); !r) {
        std::fprintf(stderr, "[join] connect failed: %s\n", r.error().message.c_str());
        return 2;
    }
    NetBridgeConfig bcfg;
    bcfg.pump_on_game_thread = o.pump_on_game_thread;
    NetBridge bridge(std::move(transport).value(), bcfg);
    if (auto r = bridge.start(); !r) {
        std::fprintf(stderr, "[join] bridge start failed: %s\n", r.error().message.c_str());
        return 2;
    }

    std::vector<NetEvent> events;
    PeerId host = kInvalidPeerId;
    const auto connect_deadline = std::chrono::steady_clock::now() + 15s;
    while (host == kInvalidPeerId && !g_interrupted.load() && std::chrono::steady_clock::now() < connect_deadline) {
        pump_if_sync(bridge);
        events.clear();
        bridge.drain_events(events);
        for (const NetEvent& e : events) {
            if (e.type == NetEventType::LobbyJoined) {
                std::printf("[join] joined lobby %llu\n", static_cast<unsigned long long>(e.lobby_id));
            }
            if (e.type == NetEventType::PeerConnected && host == kInvalidPeerId) host = e.peer;
            if (e.type == NetEventType::PeerDisconnected) {
                std::fprintf(stderr, "[join] connection refused / timed out\n");
                bridge.stop();
                return 3;
            }
        }
        std::this_thread::sleep_for(5ms);
    }
    if (host == kInvalidPeerId) {
        std::fprintf(stderr, "[join] could not connect to %s\n", endpoint.c_str());
        bridge.stop();
        bridge.transport().shutdown();
        return 3;
    }
    std::printf("[join] connected to host peer %llu\n", static_cast<unsigned long long>(host));
    std::fflush(stdout);

    // Interactive stdin mode: a reader thread feeds lines through an SPSC queue.
    SpscQueue<std::string> lines(256);
    std::atomic<bool> stdin_done{false};
    if (o.count == 0) {
        std::thread([&lines, &stdin_done] {
            std::string line;
            while (std::getline(std::cin, line)) {
                while (!lines.try_push(line)) std::this_thread::sleep_for(1ms);
                if (line == "/quit") break;
            }
            stdin_done.store(true);
        }).detach(); // blocked in getline at exit; the process ends anyway
        std::puts("[join] type lines to send, /quit to leave");
    }

    std::vector<double> rtts;
    uint32_t sent = 0;
    uint32_t echoes = 0;
    bool host_gone = false;
    auto next_send = std::chrono::steady_clock::now();
    std::optional<std::chrono::steady_clock::time_point> drain_until;
    FramePacer pacer(kFrame60Hz);
    while (!g_interrupted.load() && !host_gone) {
        pump_if_sync(bridge);
        events.clear();
        bridge.drain_events(events);
        for (const NetEvent& e : events) {
            if (e.type == NetEventType::PeerDisconnected && e.peer == host) host_gone = true;
            if (e.type != NetEventType::PacketReceived) continue;
            if (const auto h = read_header(e.payload)) {
                ++echoes;
                rtts.push_back(static_cast<double>(monotonic_us() - h->send_us));
                const std::string text = text_of(e.payload);
                if (!text.empty()) {
                    std::printf("[join] echo #%u: %s (%.0f us)\n", h->seq, text.c_str(), rtts.back());
                }
            }
        }
        const auto now = std::chrono::steady_clock::now();
        if (o.count == 0) {
            std::string line;
            bool quit = false;
            while (lines.try_pop(line)) {
                if (line == "/quit") {
                    quit = true;
                    break;
                }
                const auto p = make_packet(sent++, monotonic_us(), o.payload, line);
                (void)bridge.enqueue_send(host, kReliableChannel, as_span(p), SendFlags::Reliable);
            }
            if (quit || (stdin_done.load() && lines.empty_approx())) break;
        } else if (sent < o.count) {
            if (now >= next_send) {
                const std::string text = "hello #" + std::to_string(sent);
                const auto p = make_packet(sent, monotonic_us(), o.payload, text);
                if (bridge.enqueue_send(host, kReliableChannel, as_span(p), SendFlags::Reliable)) ++sent;
                next_send = now + std::chrono::milliseconds(o.interval_ms);
            }
        } else {
            if (!drain_until) drain_until = now + 3s;
            if (echoes >= sent || now > *drain_until) break;
        }
        pump_if_sync(bridge); // sync mode: send this frame's messages now
        pacer.wait();
    }

    pump_if_sync(bridge);
    bridge.stop();
    bridge.transport().shutdown(); // graceful ENet disconnect
    LatencySummary s = summarize_samples(rtts.data(), rtts.size());
    std::printf("[join] sent=%u echoed=%u rtt p50=%.0fus p95=%.0fus p99=%.0fus max=%.0fus%s\n", sent, echoes,
                s.p50_us, s.p95_us, s.p99_us, s.max_us, host_gone ? " (host left)" : "");
    print_metrics("join", bridge);
    std::puts("[join] disconnected cleanly");
    if (o.count != 0 && echoes != o.count) return 4;
    return 0;
}

// ---------------------------------------------------------------------------
// --bench
// ---------------------------------------------------------------------------

// Echo server on its own thread (plays the remote peer).
class EnetEchoServer {
public:
    Result<void> start() {
        TransportConfig cfg;
        cfg.bind_address = "127.0.0.1";
        cfg.port = 0;
        cfg.channel_count = 2;
        if (auto r = transport_.start_host(cfg); !r) return r;
        thread_ = std::jthread([this](std::stop_token st) {
            std::vector<NetEvent> events;
            while (!st.stop_requested()) {
                events.clear();
                transport_.poll(events);
                for (const NetEvent& e : events) {
                    if (e.type == NetEventType::PacketReceived) {
                        (void)transport_.send(e.peer, e.channel, as_span(e.payload), flags_for(e.channel));
                    }
                }
                if (events.empty()) ::SwitchToThread();
            }
            transport_.shutdown();
        });
        return ok();
    }
    uint16_t port() const { return transport_.bound_port(); }
    void stop() {
        thread_.request_stop();
        if (thread_.joinable()) thread_.join();
    }

private:
    EnetTransport transport_;
    std::jthread thread_;
};

struct IsolationRow {
    std::string mode;
    uint32_t frames{0};
    uint32_t packets_per_frame{0};
    LatencySummary frame_cost;
    double mean_us{0};
    LatencySummary rtt;
    uint64_t echoes{0};
    uint64_t sent{0};
    uint64_t out_hwm{0};
    uint64_t in_hwm{0};
};

bool wait_connected_direct(ITransport& t, PeerId& host) {
    std::vector<NetEvent> ev;
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (std::chrono::steady_clock::now() < deadline) {
        t.poll(ev);
        for (const auto& e : ev) {
            if (e.type == NetEventType::PeerConnected) {
                host = e.peer;
                return true;
            }
        }
        ev.clear();
        std::this_thread::sleep_for(1ms);
    }
    return false;
}

std::optional<IsolationRow> bench_isolation(bool decoupled, uint32_t frames, uint32_t per_frame) {
    EnetEchoServer server;
    if (auto r = server.start(); !r) {
        std::fprintf(stderr, "bench: echo server failed: %s\n", r.error().message.c_str());
        return std::nullopt;
    }
    TransportConfig ccfg;
    ccfg.channel_count = 2;
    auto client = std::make_unique<EnetTransport>(nullptr, ccfg);
    if (!client->connect("127.0.0.1:" + std::to_string(server.port()))) return std::nullopt;

    IsolationRow row;
    row.mode = decoupled ? "decoupled_netbridge" : "direct_sync_enet";
    row.frames = frames;
    row.packets_per_frame = per_frame;
    std::vector<double> cost;
    std::vector<double> rtt;
    cost.reserve(frames);
    rtt.reserve(static_cast<std::size_t>(frames) * per_frame);
    std::vector<NetEvent> events;
    events.reserve(256);
    constexpr uint32_t kWarmup = 30;

    auto consume = [&](bool measured) {
        for (const NetEvent& e : events) {
            if (e.type != NetEventType::PacketReceived) continue;
            if (const auto h = read_header(e.payload); h && measured) {
                rtt.push_back(static_cast<double>(monotonic_us() - h->send_us));
                ++row.echoes;
            }
        }
        events.clear();
    };

    if (!decoupled) {
        PeerId host = kInvalidPeerId;
        if (!wait_connected_direct(*client, host)) return std::nullopt;
        FramePacer pacer(kFrame60Hz);
        uint32_t seq = 0;
        for (uint32_t f = 0; f < frames + kWarmup; ++f) {
            const bool measured = f >= kWarmup;
            const uint64_t t0 = monotonic_us();
            for (uint32_t k = 0; k < per_frame; ++k) {
                const auto p = make_packet(seq++, monotonic_us(), 64);
                if (client->send(host, kUnreliableChannel, as_span(p), SendFlags::Unreliable) && measured) ++row.sent;
            }
            client->poll(events); // game thread services the socket itself
            consume(measured);
            const uint64_t t1 = monotonic_us();
            if (measured) cost.push_back(static_cast<double>(t1 - t0));
            pacer.wait();
        }
        client->shutdown();
    } else {
        NetBridge bridge(std::move(client));
        if (!bridge.start()) return std::nullopt;
        PeerId host = kInvalidPeerId;
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (host == kInvalidPeerId && std::chrono::steady_clock::now() < deadline) {
            bridge.drain_events(events);
            for (const auto& e : events) {
                if (e.type == NetEventType::PeerConnected) host = e.peer;
            }
            events.clear();
            std::this_thread::sleep_for(1ms);
        }
        if (host == kInvalidPeerId) return std::nullopt;
        FramePacer pacer(kFrame60Hz);
        uint32_t seq = 0;
        for (uint32_t f = 0; f < frames + kWarmup; ++f) {
            const bool measured = f >= kWarmup;
            const uint64_t t0 = monotonic_us();
            for (uint32_t k = 0; k < per_frame; ++k) {
                const auto p = make_packet(seq++, monotonic_us(), 64);
                if (bridge.enqueue_send(host, kUnreliableChannel, as_span(p), SendFlags::Unreliable) && measured) {
                    ++row.sent;
                }
            }
            bridge.drain_events(events);
            consume(measured);
            const uint64_t t1 = monotonic_us();
            if (measured) cost.push_back(static_cast<double>(t1 - t0));
            pacer.wait();
        }
        bridge.stop();
        bridge.transport().shutdown();
        const BridgeMetrics m = bridge.metrics();
        row.out_hwm = m.outbound_high_watermark;
        row.in_hwm = m.inbound_high_watermark;
    }
    server.stop();
    double sum = 0;
    for (double c : cost) sum += c;
    row.mean_us = cost.empty() ? 0.0 : sum / static_cast<double>(cost.size());
    row.frame_cost = summarize_samples(cost.data(), cost.size());
    row.rtt = summarize_samples(rtt.data(), rtt.size());
    return row;
}

struct ImpairmentRow {
    std::string config;
    std::string backend;
    std::string flags;
    std::string clock;
    double loss{0};
    uint32_t base_ms{0};
    uint32_t jitter_ms{0};
    uint64_t pings{0};
    uint64_t echoes{0};
    uint64_t server_received{0};
    LatencySummary rtt;
    uint64_t bytes_sent{0};
    uint64_t bytes_received{0};
    uint64_t payload_sent{0};
    uint64_t retransmissions{0};
    uint64_t drops{0};
};

void accumulate_stats(ImpairmentRow& row, const TransportStats& a, const TransportStats& b) {
    row.bytes_sent = a.bytes_sent + b.bytes_sent;
    row.bytes_received = a.bytes_received + b.bytes_received;
    row.payload_sent = a.payload_bytes_sent + b.payload_bytes_sent;
    row.retransmissions = a.retransmissions_simulated + b.retransmissions_simulated;
    row.drops = a.packets_dropped_simulated + b.packets_dropped_simulated;
}

// Loopback, simulated clock: fully deterministic for a given seed.
ImpairmentRow bench_loopback(const std::string& name, const LinkProfile& profile, bool reliable, uint32_t pings) {
    ImpairmentRow row;
    row.config = name;
    row.backend = "loopback";
    row.flags = reliable ? "reliable" : "unreliable";
    row.clock = "simulated";
    row.loss = profile.loss_rate;
    row.base_ms = profile.base_oneway_ms;
    row.jitter_ms = profile.jitter_ms;

    auto hub = LoopbackHub::create(LoopbackClock::Simulated);
    LinkProfile server_profile = profile;
    server_profile.seed = profile.seed ^ 0x9E3779B97F4A7C15ull; // independent return path
    LoopbackTransport server(hub, server_profile);
    LoopbackTransport client(hub, profile);
    TransportConfig cfg;
    cfg.port = 0;
    cfg.channel_count = 2;
    if (!server.start_host(cfg) || !client.connect(std::to_string(server.bound_port()))) return row;
    std::vector<NetEvent> sev;
    std::vector<NetEvent> cev;
    server.poll(sev);
    client.poll(cev);
    const PeerId host = cev.empty() ? kInvalidPeerId : cev[0].peer;
    sev.clear();
    cev.clear();

    const ChannelId ch = reliable ? kReliableChannel : kUnreliableChannel;
    std::vector<double> rtt;
    rtt.reserve(pings);
    constexpr uint64_t kTickUs = 100;         // 0.1 ms simulation step
    constexpr uint64_t kSendEveryUs = 1000;   // one ping per simulated ms
    const uint64_t t_start = hub->now_us();
    const uint64_t t_end = t_start + uint64_t{pings} * kSendEveryUs + 5'000'000; // + 5 s drain
    uint32_t sent = 0;
    for (uint64_t now = t_start; now < t_end; now = hub->now_us()) {
        if (sent < pings && now >= t_start + uint64_t{sent} * kSendEveryUs) {
            const auto p = make_packet(sent, now, 64);
            if (client.send(host, ch, as_span(p), flags_for(ch))) ++sent;
        }
        server.poll(sev);
        for (const NetEvent& e : sev) {
            if (e.type == NetEventType::PacketReceived) {
                ++row.server_received;
                (void)server.send(e.peer, e.channel, as_span(e.payload), flags_for(e.channel));
            }
        }
        sev.clear();
        client.poll(cev);
        for (const NetEvent& e : cev) {
            if (const auto h = read_header(e.payload); h && e.type == NetEventType::PacketReceived) {
                rtt.push_back(static_cast<double>(hub->now_us() - h->send_us));
                ++row.echoes;
            }
        }
        cev.clear();
        if (sent == pings && row.echoes == pings) break;
        hub->advance_us(kTickUs);
    }
    row.pings = sent;
    row.rtt = summarize_samples(rtt.data(), rtt.size());
    accumulate_stats(row, client.stats(), server.stats());
    return row;
}

// Real ENet over localhost, single thread driving both ends.
ImpairmentRow bench_enet_clean(bool reliable, uint32_t pings) {
    ImpairmentRow row;
    row.config = "enet_localhost_clean";
    row.backend = "enet";
    row.flags = reliable ? "reliable" : "unreliable";
    row.clock = "steady";
    TransportConfig cfg;
    cfg.bind_address = "127.0.0.1";
    cfg.port = 0;
    cfg.channel_count = 2;
    EnetTransport server(nullptr, cfg);
    EnetTransport client(nullptr, cfg);
    if (!server.start_host(cfg) || !client.connect("127.0.0.1:" + std::to_string(server.bound_port()))) return row;
    std::vector<NetEvent> sev;
    std::vector<NetEvent> cev;
    PeerId host = kInvalidPeerId;
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (host == kInvalidPeerId && std::chrono::steady_clock::now() < deadline) {
        server.poll(sev);
        client.poll(cev);
        for (const auto& e : cev) {
            if (e.type == NetEventType::PeerConnected) host = e.peer;
        }
        sev.clear();
        cev.clear();
    }
    if (host == kInvalidPeerId) return row;

    const ChannelId ch = reliable ? kReliableChannel : kUnreliableChannel;
    std::vector<double> rtt;
    rtt.reserve(pings);
    const uint64_t t_start = monotonic_us();
    const uint64_t send_every = 1000; // 1 ping per ms
    uint32_t sent = 0;
    uint64_t finish_by = 0;
    for (;;) {
        const uint64_t now = monotonic_us();
        if (sent < pings && now >= t_start + uint64_t{sent} * send_every) {
            const auto p = make_packet(sent, now, 64);
            if (client.send(host, ch, as_span(p), flags_for(ch))) ++sent;
        }
        client.poll(cev); // flushes the ping
        for (int pass = 0; pass < 2; ++pass) { // second pass flushes the echoes
            server.poll(sev);
            for (const NetEvent& e : sev) {
                if (e.type == NetEventType::PacketReceived) {
                    ++row.server_received;
                    (void)server.send(e.peer, e.channel, as_span(e.payload), flags_for(e.channel));
                }
            }
            sev.clear();
        }
        client.poll(cev);
        for (const NetEvent& e : cev) {
            if (const auto h = read_header(e.payload); h && e.type == NetEventType::PacketReceived) {
                rtt.push_back(static_cast<double>(monotonic_us() - h->send_us));
                ++row.echoes;
            }
        }
        cev.clear();
        if (sent == pings) {
            if (finish_by == 0) finish_by = monotonic_us() + 1'000'000;
            if (row.echoes == pings || monotonic_us() > finish_by) break;
        }
        ::SwitchToThread();
    }
    row.pings = sent;
    row.rtt = summarize_samples(rtt.data(), rtt.size());
    client.shutdown();
    server.shutdown();
    accumulate_stats(row, client.stats(), server.stats());
    return row;
}

int run_bench(const Options& o) {
    std::error_code ec;
    std::filesystem::create_directories(o.csv_dir, ec);
    if (ec) {
        std::fprintf(stderr, "bench: cannot create %s: %s\n", o.csv_dir.string().c_str(), ec.message().c_str());
        return 2;
    }
    ::timeBeginPeriod(1); // 1 ms sleep granularity for 60 Hz pacing
    ::SetThreadPriority(::GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);

    // ---- 1. bridge isolation ---------------------------------------------
    std::printf("bench 1/2: bridge isolation (%u frames @ 60 Hz per run)\n", o.frames);
    std::vector<IsolationRow> iso;
    for (uint32_t per_frame : {1u, 8u}) {
        for (bool decoupled : {false, true}) {
            auto row = bench_isolation(decoupled, o.frames, per_frame);
            if (!row) {
                std::fprintf(stderr, "bench: isolation run failed\n");
                ::timeEndPeriod(1);
                return 3;
            }
            std::printf("  %-20s ppf=%u  game-thread cost p50=%7.1f p95=%7.1f p99=%7.1f max=%8.1f us | "
                        "rtt p50=%7.1f us | echoes %llu/%llu\n",
                        row->mode.c_str(), per_frame, row->frame_cost.p50_us, row->frame_cost.p95_us,
                        row->frame_cost.p99_us, row->frame_cost.max_us, row->rtt.p50_us,
                        static_cast<unsigned long long>(row->echoes), static_cast<unsigned long long>(row->sent));
            iso.push_back(std::move(*row));
        }
    }
    {
        std::ofstream csv(o.csv_dir / "bridge_isolation.csv", std::ios::trunc);
        csv << "mode,frames,packets_per_frame,payload_bytes,p50_us,p95_us,p99_us,max_us,mean_us,"
               "rtt_p50_us,rtt_p95_us,rtt_p99_us,packets_sent,echoes_received,"
               "outbound_high_watermark,inbound_high_watermark\n";
        for (const auto& r : iso) {
            char line[512];
            std::snprintf(line, sizeof(line), "%s,%u,%u,64,%.2f,%.2f,%.2f,%.2f,%.3f,%.2f,%.2f,%.2f,%llu,%llu,%llu,%llu\n",
                          r.mode.c_str(), r.frames, r.packets_per_frame, r.frame_cost.p50_us, r.frame_cost.p95_us,
                          r.frame_cost.p99_us, r.frame_cost.max_us, r.mean_us, r.rtt.p50_us, r.rtt.p95_us,
                          r.rtt.p99_us, static_cast<unsigned long long>(r.sent),
                          static_cast<unsigned long long>(r.echoes), static_cast<unsigned long long>(r.out_hwm),
                          static_cast<unsigned long long>(r.in_hwm));
            csv << line;
        }
        if (!csv) {
            std::fprintf(stderr, "bench: writing bridge_isolation.csv failed\n");
            ::timeEndPeriod(1);
            return 2;
        }
    }

    // ---- 2. transport impairment ------------------------------------------
    std::printf("bench 2/2: transport impairment (%u pings per run)\n", o.pings);
    std::vector<ImpairmentRow> imp;
    for (bool reliable : {true, false}) imp.push_back(bench_enet_clean(reliable, o.pings));
    struct Delay {
        uint32_t base;
        uint32_t jitter;
    };
    uint64_t seed = 20260001;
    for (double loss : {0.0, 0.05, 0.10}) {
        for (Delay d : {Delay{0, 0}, Delay{20, 5}, Delay{50, 10}}) {
            LinkProfile p;
            p.base_oneway_ms = d.base;
            p.jitter_ms = d.jitter;
            p.loss_rate = loss;
            p.seed = seed++;
            const std::string name = "loopback_loss" + std::to_string(static_cast<int>(loss * 100 + 0.5)) +
                                     "_delay" + std::to_string(d.base);
            for (bool reliable : {true, false}) imp.push_back(bench_loopback(name, p, reliable, o.pings));
        }
    }
    {
        std::ofstream csv(o.csv_dir / "transport_impairment.csv", std::ios::trunc);
        csv << "config,backend,flags,clock,loss_rate,base_oneway_ms,jitter_ms,pings_sent,echoes_received,"
               "delivery_rate,oneway_delivery_rate,rtt_p50_us,rtt_p95_us,rtt_p99_us,rtt_max_us,"
               "bytes_sent,bytes_received,payload_bytes_sent,overhead_ratio,retransmissions,simulated_drops\n";
        for (const auto& r : imp) {
            const double delivery = r.pings ? static_cast<double>(r.echoes) / static_cast<double>(r.pings) : 0.0;
            const double oneway = r.pings ? static_cast<double>(r.server_received) / static_cast<double>(r.pings) : 0.0;
            const double overhead =
                r.payload_sent ? static_cast<double>(r.bytes_sent) / static_cast<double>(r.payload_sent) : 0.0;
            char line[768];
            std::snprintf(line, sizeof(line),
                          "%s,%s,%s,%s,%.2f,%u,%u,%llu,%llu,%.4f,%.4f,%.1f,%.1f,%.1f,%.1f,%llu,%llu,%llu,%.4f,%llu,%llu\n",
                          r.config.c_str(), r.backend.c_str(), r.flags.c_str(), r.clock.c_str(), r.loss, r.base_ms,
                          r.jitter_ms, static_cast<unsigned long long>(r.pings),
                          static_cast<unsigned long long>(r.echoes), delivery, oneway, r.rtt.p50_us, r.rtt.p95_us,
                          r.rtt.p99_us, r.rtt.max_us, static_cast<unsigned long long>(r.bytes_sent),
                          static_cast<unsigned long long>(r.bytes_received),
                          static_cast<unsigned long long>(r.payload_sent), overhead,
                          static_cast<unsigned long long>(r.retransmissions),
                          static_cast<unsigned long long>(r.drops));
            csv << line;
            std::printf("  %-22s %-10s delivery=%6.2f%% rtt p50=%9.1f p99=%9.1f us overhead=%.3fx\n",
                        r.config.c_str(), r.flags.c_str(), delivery * 100.0, r.rtt.p50_us, r.rtt.p99_us, overhead);
        }
        if (!csv) {
            std::fprintf(stderr, "bench: writing transport_impairment.csv failed\n");
            ::timeEndPeriod(1);
            return 2;
        }
    }
    ::timeEndPeriod(1);
    std::printf("wrote %s and %s\n", (o.csv_dir / "bridge_isolation.csv").string().c_str(),
                (o.csv_dir / "transport_impairment.csv").string().c_str());
    return 0;
}

int run(int argc, char** argv) {
    const auto opts = parse(argc, argv);
    if (!opts) {
        usage();
        return 1;
    }
    ::SetConsoleCtrlHandler(on_console_ctrl, TRUE);
    switch (opts->mode) {
    case Mode::Host: return run_host(*opts);
    case Mode::Join: return run_join(*opts);
    case Mode::Bench: return run_bench(*opts);
    case Mode::None: break;
    }
    usage();
    return 1;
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

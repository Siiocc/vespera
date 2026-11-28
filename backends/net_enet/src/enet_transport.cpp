// <enet/enet.h> pulls in <winsock2.h>; it must come before anything that may
// include <windows.h>.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <enet/enet.h>

#include "vespera/net/enet_transport.hpp"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <mutex>
#include <optional>
#include <random>
#include <string>
#include <unordered_map>
#include <utility>

namespace vespera::net {

// ---------------------------------------------------------------------------
// EnetRuntimeGuard
// ---------------------------------------------------------------------------
namespace {

struct EnetRuntimeState {
    std::mutex mu;
    int refs{0};
};

EnetRuntimeState& runtime_state() noexcept {
    static EnetRuntimeState state; // process-wide by necessity (ENet C API)
    return state;
}

Error enet_error(ErrorCode code, std::string msg) { return make_error(code, std::move(msg)); }

bool split_endpoint(std::string_view endpoint, std::string& host, uint16_t& port) {
    const auto colon = endpoint.rfind(':');
    if (colon == std::string_view::npos) return false;
    const std::string_view digits = endpoint.substr(colon + 1);
    unsigned value = 0;
    const auto [ptr, ec] = std::from_chars(digits.data(), digits.data() + digits.size(), value);
    if (digits.empty() || ec != std::errc{} || ptr != digits.data() + digits.size() || value == 0 || value > 65535) {
        return false;
    }
    host.assign(endpoint.substr(0, colon));
    if (host.empty()) host = "127.0.0.1";
    port = static_cast<uint16_t>(value);
    return true;
}

enet_uint32 to_enet_flags(SendFlags flags) noexcept {
    switch (flags) {
    case SendFlags::Reliable: return ENET_PACKET_FLAG_RELIABLE;
    case SendFlags::Unreliable: return 0;
    case SendFlags::UnreliableNoDelay: return ENET_PACKET_FLAG_UNSEQUENCED;
    }
    return ENET_PACKET_FLAG_RELIABLE;
}

PeerId peer_id_of(const ENetPeer* peer) noexcept {
    return static_cast<PeerId>(reinterpret_cast<std::uintptr_t>(peer->data));
}

} // namespace

Result<EnetRuntimeGuard> EnetRuntimeGuard::acquire() noexcept {
    auto& st = runtime_state();
    std::lock_guard lock(st.mu);
    if (st.refs == 0 && enet_initialize() != 0) {
        return enet_error(ErrorCode::NetNotInitialized, "enet_initialize() failed (Winsock startup)");
    }
    ++st.refs;
    EnetRuntimeGuard guard;
    guard.owns_ = true;
    return guard;
}

EnetRuntimeGuard& EnetRuntimeGuard::operator=(EnetRuntimeGuard&& other) noexcept {
    if (this != &other) {
        release();
        owns_ = other.owns_;
        other.owns_ = false;
    }
    return *this;
}

void EnetRuntimeGuard::release() noexcept {
    if (!owns_) return;
    owns_ = false;
    auto& st = runtime_state();
    std::lock_guard lock(st.mu);
    if (--st.refs == 0) enet_deinitialize();
}

int EnetRuntimeGuard::active_count() noexcept {
    auto& st = runtime_state();
    std::lock_guard lock(st.mu);
    return st.refs;
}

// ---------------------------------------------------------------------------
// EnetTransport
// ---------------------------------------------------------------------------
struct EnetTransport::Impl {
    static constexpr uint32_t kShutdownWaitMs = 500;

    Logger* logger{nullptr};
    TransportConfig client_config;
    std::optional<EnetRuntimeGuard> runtime;
    ENetHost* host{nullptr};
    uint8_t channel_count{1};
    uint32_t timeout_ms{5000};
    std::unordered_map<PeerId, ENetPeer*> peers; // connected peers
    ENetPeer* pending{nullptr};                  // client: connection in progress
    PeerId next_id{1};

    std::atomic<bool> hosting{false};
    std::atomic<uint16_t> port{0};
    std::atomic<PeerId> local_id{kInvalidPeerId};
    std::atomic<std::size_t> peer_count{0};

    std::atomic<uint64_t> packets_sent{0}, packets_received{0}, bytes_sent{0}, bytes_received{0};
    std::atomic<uint64_t> payload_sent{0}, payload_received{0}, send_failures{0};
    std::atomic<double> rtt_ms{0.0};

    void log_info(std::string_view what) noexcept {
        if (logger) logger->info("enet: {}", what);
    }

    // Moves ENet's 32-bit wire counters into 64-bit totals.
    void harvest() noexcept {
        if (host == nullptr) return;
        bytes_sent.fetch_add(host->totalSentData, std::memory_order_relaxed);
        bytes_received.fetch_add(host->totalReceivedData, std::memory_order_relaxed);
        host->totalSentData = 0;
        host->totalReceivedData = 0;
        host->totalSentPackets = 0;
        host->totalReceivedPackets = 0;
        double sum = 0.0;
        std::size_t n = 0;
        for (const auto& [id, peer] : peers) {
            sum += peer->roundTripTime;
            ++n;
        }
        rtt_ms.store(n ? sum / static_cast<double>(n) : 0.0, std::memory_order_relaxed);
    }

    Result<void> acquire_runtime() {
        if (runtime) return ok();
        auto guard = EnetRuntimeGuard::acquire();
        if (!guard) return std::move(guard).error();
        runtime.emplace(std::move(guard).value());
        return ok();
    }

    void destroy_host() noexcept {
        if (host != nullptr) {
            harvest();
            enet_host_destroy(host);
            host = nullptr;
        }
        peers.clear();
        pending = nullptr;
        peer_count.store(0, std::memory_order_relaxed);
        hosting.store(false, std::memory_order_release);
        port.store(0, std::memory_order_relaxed);
        runtime.reset(); // releases the ENet reference last
    }

    void set_timeouts(ENetPeer* peer) const noexcept {
        enet_peer_timeout(peer, 0, timeout_ms, std::max<uint32_t>(timeout_ms, 1000));
    }

    Result<void> validate(ChannelId channel, std::span<const std::byte> data) const {
        if (host == nullptr) return enet_error(ErrorCode::NetNotInitialized, "enet transport is not running");
        if (channel >= channel_count) {
            return enet_error(ErrorCode::InvalidArgument, "channel " + std::to_string(channel) + " out of range");
        }
        if (data.size() > kMaxPayloadBytes) return enet_error(ErrorCode::InvalidArgument, "payload too large");
        return ok();
    }

    // Returns false when ENet rejected the packet.
    bool send_to(ENetPeer* peer, ChannelId channel, ENetPacket* packet, std::size_t payload) noexcept {
        if (enet_peer_send(peer, channel, packet) < 0) return false;
        packets_sent.fetch_add(1, std::memory_order_relaxed);
        payload_sent.fetch_add(payload, std::memory_order_relaxed);
        return true;
    }
};

EnetTransport::EnetTransport(Logger* logger, TransportConfig client_config) : impl_(std::make_unique<Impl>()) {
    impl_->logger = logger;
    impl_->client_config = std::move(client_config);
}

EnetTransport::~EnetTransport() { shutdown(); }

Result<void> EnetTransport::start_host(const TransportConfig& cfg) {
    try {
        if (impl_->host != nullptr) return enet_error(ErrorCode::InvalidArgument, "enet transport already running");
        if (cfg.channel_count == 0) return enet_error(ErrorCode::InvalidArgument, "channel_count must be >= 1");
        if (cfg.max_peers == 0 || cfg.max_peers > ENET_PROTOCOL_MAXIMUM_PEER_ID) {
            return enet_error(ErrorCode::InvalidArgument, "max_peers out of range");
        }
        if (auto r = impl_->acquire_runtime(); !r) return r;

        ENetAddress address{};
        address.port = cfg.port;
        if (cfg.bind_address.empty() || cfg.bind_address == "0.0.0.0") {
            address.host = ENET_HOST_ANY;
        } else if (enet_address_set_host_ip(&address, cfg.bind_address.c_str()) != 0) {
            impl_->destroy_host();
            return enet_error(ErrorCode::InvalidArgument, "bad bind address '" + cfg.bind_address + "'");
        }
        impl_->host = enet_host_create(&address, cfg.max_peers, cfg.channel_count, 0, 0);
        if (impl_->host == nullptr) {
            impl_->destroy_host();
            return enet_error(ErrorCode::AccessDenied,
                              "enet_host_create failed (port " + std::to_string(cfg.port) + " in use?)");
        }
        impl_->channel_count = cfg.channel_count;
        impl_->timeout_ms = cfg.timeout_ms;
        ENetAddress bound{};
        if (enet_socket_get_address(impl_->host->socket, &bound) == 0) {
            impl_->port.store(bound.port, std::memory_order_relaxed);
        } else {
            impl_->port.store(cfg.port, std::memory_order_relaxed);
        }
        impl_->hosting.store(true, std::memory_order_release);
        std::random_device rd;
        impl_->local_id.store((static_cast<PeerId>(rd()) << 32 | rd()) | 1, std::memory_order_release);
        impl_->log_info("hosting on port " + std::to_string(bound_port()));
        return ok();
    } catch (...) {
        impl_->destroy_host();
        return enet_error(ErrorCode::InternalError, "enet start_host failed");
    }
}

Result<void> EnetTransport::connect(std::string_view endpoint) {
    try {
        if (impl_->host != nullptr) return enet_error(ErrorCode::InvalidArgument, "enet transport already running");
        std::string host_name;
        uint16_t port = 0;
        if (!split_endpoint(endpoint, host_name, port)) {
            return enet_error(ErrorCode::InvalidArgument, "bad endpoint '" + std::string(endpoint) + "' (ip:port)");
        }
        const TransportConfig& cfg = impl_->client_config;
        if (cfg.channel_count == 0) return enet_error(ErrorCode::InvalidArgument, "channel_count must be >= 1");
        if (auto r = impl_->acquire_runtime(); !r) return r;

        ENetAddress address{};
        address.port = port;
        if (enet_address_set_host(&address, host_name.c_str()) != 0) {
            impl_->destroy_host();
            return enet_error(ErrorCode::NotFound, "cannot resolve '" + host_name + "'");
        }
        impl_->host = enet_host_create(nullptr, 1, cfg.channel_count, 0, 0);
        if (impl_->host == nullptr) {
            impl_->destroy_host();
            return enet_error(ErrorCode::InternalError, "enet_host_create (client) failed");
        }
        impl_->channel_count = cfg.channel_count;
        impl_->timeout_ms = cfg.timeout_ms;
        ENetPeer* peer = enet_host_connect(impl_->host, &address, cfg.channel_count, 0);
        if (peer == nullptr) {
            impl_->destroy_host();
            return enet_error(ErrorCode::InternalError, "enet_host_connect failed");
        }
        const PeerId id = impl_->next_id++;
        peer->data = reinterpret_cast<void*>(static_cast<std::uintptr_t>(id));
        impl_->set_timeouts(peer);
        impl_->pending = peer;
        impl_->hosting.store(false, std::memory_order_release);
        std::random_device rd;
        impl_->local_id.store((static_cast<PeerId>(rd()) << 32 | rd()) | 1, std::memory_order_release);
        impl_->log_info("connecting to " + std::string(endpoint));
        return ok();
    } catch (...) {
        impl_->destroy_host();
        return enet_error(ErrorCode::InternalError, "enet connect failed");
    }
}

void EnetTransport::shutdown() {
    Impl& im = *impl_;
    if (im.host == nullptr) {
        im.runtime.reset();
        return;
    }
    std::size_t waiting = 0;
    for (auto& [id, peer] : im.peers) {
        enet_peer_disconnect(peer, 0);
        ++waiting;
    }
    if (im.pending != nullptr) {
        enet_peer_reset(im.pending); // never connected: drop silently
        im.pending = nullptr;
    }
    if (waiting > 0) {
        const enet_uint32 deadline = enet_time_get() + Impl::kShutdownWaitMs;
        ENetEvent ev;
        while (waiting > 0 && static_cast<int32_t>(deadline - enet_time_get()) > 0) {
            const int r = enet_host_service(im.host, &ev, 10);
            if (r < 0) break;
            if (r == 0) continue;
            if (ev.type == ENET_EVENT_TYPE_RECEIVE) {
                enet_packet_destroy(ev.packet);
            } else if (ev.type == ENET_EVENT_TYPE_DISCONNECT) {
                --waiting;
            }
        }
        for (ENetPeer* p = im.host->peers; p < im.host->peers + im.host->peerCount; ++p) {
            if (p->state != ENET_PEER_STATE_DISCONNECTED) enet_peer_reset(p);
        }
    }
    im.log_info("shut down");
    im.destroy_host();
}

Result<void> EnetTransport::send(PeerId peer, ChannelId channel, std::span<const std::byte> data,
                                 SendFlags flags) {
    if (auto r = impl_->validate(channel, data); !r) {
        impl_->send_failures.fetch_add(1, std::memory_order_relaxed);
        return r;
    }
    const auto it = impl_->peers.find(peer);
    if (it == impl_->peers.end()) {
        impl_->send_failures.fetch_add(1, std::memory_order_relaxed);
        return enet_error(ErrorCode::NetPeerNotFound, "enet peer " + std::to_string(peer) + " not connected");
    }
    ENetPacket* packet = enet_packet_create(data.data(), data.size(), to_enet_flags(flags));
    if (packet == nullptr) {
        impl_->send_failures.fetch_add(1, std::memory_order_relaxed);
        return enet_error(ErrorCode::NetSendFailed, "enet_packet_create failed");
    }
    if (!impl_->send_to(it->second, channel, packet, data.size())) {
        if (packet->referenceCount == 0) enet_packet_destroy(packet);
        impl_->send_failures.fetch_add(1, std::memory_order_relaxed);
        return enet_error(ErrorCode::NetSendFailed, "enet_peer_send failed");
    }
    return ok();
}

Result<void> EnetTransport::broadcast(ChannelId channel, std::span<const std::byte> data, SendFlags flags) {
    if (auto r = impl_->validate(channel, data); !r) {
        impl_->send_failures.fetch_add(1, std::memory_order_relaxed);
        return r;
    }
    if (impl_->peers.empty()) return ok();
    ENetPacket* packet = enet_packet_create(data.data(), data.size(), to_enet_flags(flags));
    if (packet == nullptr) {
        impl_->send_failures.fetch_add(1, std::memory_order_relaxed);
        return enet_error(ErrorCode::NetSendFailed, "enet_packet_create failed");
    }
    bool any_failed = false;
    for (auto& [id, peer] : impl_->peers) {
        if (!impl_->send_to(peer, channel, packet, data.size())) any_failed = true;
    }
    if (packet->referenceCount == 0) enet_packet_destroy(packet);
    if (any_failed) {
        impl_->send_failures.fetch_add(1, std::memory_order_relaxed);
        return enet_error(ErrorCode::NetSendFailed, "enet broadcast failed for at least one peer");
    }
    return ok();
}

void EnetTransport::poll(std::vector<NetEvent>& out_events) {
    Impl& im = *impl_;
    if (im.host == nullptr) return;
    ENetEvent ev;
    for (int budget = 0; budget < 65536; ++budget) {
        const int r = enet_host_service(im.host, &ev, 0);
        if (r < 0) {
            if (im.logger) im.logger->warn("enet: enet_host_service failed");
            break;
        }
        if (r == 0) break;
        try {
            NetEvent out;
            out.timestamp_us = monotonic_us();
            switch (ev.type) {
            case ENET_EVENT_TYPE_CONNECT: {
                PeerId id = peer_id_of(ev.peer);
                if (id == kInvalidPeerId) { // incoming connection on a host
                    id = im.next_id++;
                    ev.peer->data = reinterpret_cast<void*>(static_cast<std::uintptr_t>(id));
                    im.set_timeouts(ev.peer);
                }
                if (ev.peer == im.pending) im.pending = nullptr;
                im.peers[id] = ev.peer;
                im.peer_count.store(im.peers.size(), std::memory_order_relaxed);
                out.type = NetEventType::PeerConnected;
                out.peer = id;
                out_events.push_back(std::move(out));
                break;
            }
            case ENET_EVENT_TYPE_DISCONNECT: {
                const PeerId id = peer_id_of(ev.peer);
                if (ev.peer == im.pending) im.pending = nullptr;
                im.peers.erase(id);
                im.peer_count.store(im.peers.size(), std::memory_order_relaxed);
                ev.peer->data = nullptr;
                if (id != kInvalidPeerId) {
                    out.type = NetEventType::PeerDisconnected;
                    out.peer = id;
                    out_events.push_back(std::move(out));
                }
                break;
            }
            case ENET_EVENT_TYPE_RECEIVE: {
                out.type = NetEventType::PacketReceived;
                out.peer = peer_id_of(ev.peer);
                out.channel = ev.channelID;
                const auto* bytes = reinterpret_cast<const std::byte*>(ev.packet->data);
                out.payload.assign(bytes, bytes + ev.packet->dataLength);
                im.packets_received.fetch_add(1, std::memory_order_relaxed);
                im.payload_received.fetch_add(ev.packet->dataLength, std::memory_order_relaxed);
                enet_packet_destroy(ev.packet);
                ev.packet = nullptr;
                out_events.push_back(std::move(out));
                break;
            }
            case ENET_EVENT_TYPE_NONE: break;
            }
        } catch (...) {
            if (ev.type == ENET_EVENT_TYPE_RECEIVE && ev.packet != nullptr) enet_packet_destroy(ev.packet);
            if (im.logger) im.logger->error("enet: out of memory while polling; event dropped");
        }
    }
    im.harvest();
}

PeerId EnetTransport::local_peer_id() const noexcept { return impl_->local_id.load(std::memory_order_acquire); }
bool EnetTransport::is_host() const noexcept { return impl_->hosting.load(std::memory_order_acquire); }
uint16_t EnetTransport::bound_port() const noexcept { return impl_->port.load(std::memory_order_relaxed); }
std::size_t EnetTransport::connected_peers() const noexcept {
    return impl_->peer_count.load(std::memory_order_relaxed);
}

TransportStats EnetTransport::stats() const noexcept {
    TransportStats s;
    s.packets_sent = impl_->packets_sent.load(std::memory_order_relaxed);
    s.packets_received = impl_->packets_received.load(std::memory_order_relaxed);
    s.bytes_sent = impl_->bytes_sent.load(std::memory_order_relaxed);
    s.bytes_received = impl_->bytes_received.load(std::memory_order_relaxed);
    s.payload_bytes_sent = impl_->payload_sent.load(std::memory_order_relaxed);
    s.payload_bytes_received = impl_->payload_received.load(std::memory_order_relaxed);
    s.send_failures = impl_->send_failures.load(std::memory_order_relaxed);
    s.rtt_ms = impl_->rtt_ms.load(std::memory_order_relaxed);
    return s;
}

} // namespace vespera::net

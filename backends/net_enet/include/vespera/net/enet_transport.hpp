#pragma once
// Vespera - ENet UDP transport backend (target vespera::net_enet).
//
// <enet/enet.h> (and therefore <winsock2.h>) is only included by the backend
// implementation; this header is safe to include anywhere.
//
// PeerIds are transport-local handles assigned in connection order (1, 2, ...).
// Flag mapping: Reliable -> ENET_PACKET_FLAG_RELIABLE, Unreliable -> 0
// (unreliable but sequenced), UnreliableNoDelay -> ENET_PACKET_FLAG_UNSEQUENCED.
// bytes_sent/bytes_received report ENet's wire counters (UDP payload incl.
// ENet protocol headers, acks, pings and retransmissions).

#include "vespera/core/log.hpp"
#include "vespera/core/result.hpp"
#include "vespera/net/transport.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>

namespace vespera::net {

// Process-wide, reference-counted enet_initialize()/enet_deinitialize().
// The one deliberate piece of process state in vespera::net: the ENet C
// library requires it. Thread-safe; any number of transports may hold a guard.
class EnetRuntimeGuard {
public:
    [[nodiscard]] static Result<EnetRuntimeGuard> acquire() noexcept;

    EnetRuntimeGuard(EnetRuntimeGuard&& other) noexcept : owns_(other.owns_) { other.owns_ = false; }
    EnetRuntimeGuard& operator=(EnetRuntimeGuard&& other) noexcept;
    EnetRuntimeGuard(const EnetRuntimeGuard&) = delete;
    EnetRuntimeGuard& operator=(const EnetRuntimeGuard&) = delete;
    ~EnetRuntimeGuard() { release(); }

    void release() noexcept;
    [[nodiscard]] bool owns() const noexcept { return owns_; }
    // Number of live guards (diagnostics / tests).
    [[nodiscard]] static int active_count() noexcept;

private:
    EnetRuntimeGuard() noexcept = default;
    bool owns_{false};
};

class EnetTransport final : public ITransport {
public:
    // `client_config` supplies channel_count / timeout_ms for connect().
    explicit EnetTransport(Logger* logger = nullptr, TransportConfig client_config = {});
    ~EnetTransport() override;

    EnetTransport(const EnetTransport&) = delete;
    EnetTransport& operator=(const EnetTransport&) = delete;

    [[nodiscard]] Result<void> start_host(const TransportConfig& cfg) override;
    // "ip:port" or "hostname:port" (an empty host means 127.0.0.1).
    [[nodiscard]] Result<void> connect(std::string_view endpoint) override;
    // Sends disconnects to every peer and waits up to ~500 ms for their acks.
    void shutdown() override;

    [[nodiscard]] Result<void> send(PeerId peer, ChannelId channel, std::span<const std::byte> data,
                                    SendFlags flags) override;
    [[nodiscard]] Result<void> broadcast(ChannelId channel, std::span<const std::byte> data,
                                         SendFlags flags) override;
    void poll(std::vector<NetEvent>& out_events) override;

    [[nodiscard]] PeerId local_peer_id() const noexcept override;
    [[nodiscard]] bool is_host() const noexcept override;
    [[nodiscard]] TransportStats stats() const noexcept override;

    // Actual UDP port of the host socket (resolves port 0); 0 when not hosting.
    [[nodiscard]] uint16_t bound_port() const noexcept;
    [[nodiscard]] std::size_t connected_peers() const noexcept;

    struct Impl;

private:
    std::unique_ptr<Impl> impl_;
};

} // namespace vespera::net

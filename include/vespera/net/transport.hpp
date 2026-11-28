#pragma once
// Vespera - ITransport: unified transport abstraction (ENet / Steamworks P2P /
// Loopback all implement it). SPEC.md section 3.3, plus stats().
//
// Threading contract: an ITransport instance is driven by ONE thread at a time
// (the NetBridge network thread, or the game thread in pump_on_game_thread
// mode). Only stats(), local_peer_id() and is_host() may be called
// concurrently from other threads.
//
// connect() is asynchronous: success means the attempt started; a
// PeerConnected event is reported by a later poll(). PeerIds are opaque and
// only meaningful to the transport that produced them.

#include "vespera/core/result.hpp"
#include "vespera/net/metrics.hpp"
#include "vespera/net/types.hpp"

#include <span>
#include <string_view>
#include <vector>

namespace vespera::net {

class ITransport {
public:
    virtual ~ITransport() = default;

    [[nodiscard]] virtual Result<void> start_host(const TransportConfig& cfg) = 0;
    [[nodiscard]] virtual Result<void> connect(std::string_view endpoint_or_lobby_id) = 0;
    // Graceful when possible (peers are told about the disconnect). Idempotent.
    virtual void shutdown() = 0;

    [[nodiscard]] virtual Result<void> send(
        PeerId peer, ChannelId channel, std::span<const std::byte> data, SendFlags flags) = 0;
    [[nodiscard]] virtual Result<void> broadcast(
        ChannelId channel, std::span<const std::byte> data, SendFlags flags) = 0;

    // Non-blocking: appends every pending network event to out_events.
    virtual void poll(std::vector<NetEvent>& out_events) = 0;

    [[nodiscard]] virtual PeerId local_peer_id() const noexcept = 0;
    [[nodiscard]] virtual bool is_host() const noexcept = 0;
    [[nodiscard]] virtual TransportStats stats() const noexcept = 0;
};

} // namespace vespera::net

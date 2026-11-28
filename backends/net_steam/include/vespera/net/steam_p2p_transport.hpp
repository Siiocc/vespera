#pragma once
// Vespera - Steamworks P2P transport backend (target vespera::net_steam).
// Built only when the Steamworks SDK is found (cmake/FindSteamworks.cmake).
//
// Topology: ISteamMatchmaking lobby + ISteamNetworkingMessages sessions.
//   * start_host(cfg): (optionally) writes steam_appid.txt (default 480) and
//     initialises SteamAPI, then creates a lobby. LobbyCreated carries the
//     lobby id that clients pass to connect().
//   * connect("<lobby id>" | "lobby:<lobby id>"): joins that lobby; LobbyJoined
//     is followed by PeerConnected for every other member.
//   * Members joining / leaving the lobby produce PeerConnected /
//     PeerDisconnected; a failed P2P session produces PeerDisconnected.
// PeerIds are SteamID64s. Sessions are accepted only from current lobby members.
//
// SteamAPI ownership: with TransportConfig::steam_init_api (default) the
// transport calls SteamAPI_Init/SteamAPI_RunCallbacks (inside poll())/
// SteamAPI_Shutdown itself, reference-counted per process. With
// steam_init_api = false the host game owns SteamAPI and pumps callbacks;
// combine with NetBridgeConfig::pump_on_game_thread = true so every Steam call
// happens on the game thread.
//
// bytes_sent/bytes_received equal the payload byte counts: Steam does not
// expose per-session wire counters through ISteamNetworkingMessages.

#include "vespera/core/log.hpp"
#include "vespera/core/result.hpp"
#include "vespera/net/transport.hpp"

#include <cstdint>
#include <memory>

namespace vespera::net {

class SteamP2PTransport final : public ITransport {
public:
    // `client_config` supplies channel_count / steam_* options for connect().
    explicit SteamP2PTransport(Logger* logger = nullptr, TransportConfig client_config = {});
    ~SteamP2PTransport() override;

    SteamP2PTransport(const SteamP2PTransport&) = delete;
    SteamP2PTransport& operator=(const SteamP2PTransport&) = delete;

    [[nodiscard]] Result<void> start_host(const TransportConfig& cfg) override;
    [[nodiscard]] Result<void> connect(std::string_view lobby_id) override;
    void shutdown() override;

    [[nodiscard]] Result<void> send(PeerId peer, ChannelId channel, std::span<const std::byte> data,
                                    SendFlags flags) override;
    [[nodiscard]] Result<void> broadcast(ChannelId channel, std::span<const std::byte> data,
                                         SendFlags flags) override;
    void poll(std::vector<NetEvent>& out_events) override;

    [[nodiscard]] PeerId local_peer_id() const noexcept override;
    [[nodiscard]] bool is_host() const noexcept override;
    [[nodiscard]] TransportStats stats() const noexcept override;

    // 0 until the lobby has been created / joined.
    [[nodiscard]] uint64_t lobby_id() const noexcept;

    // Writes steam_appid.txt containing `app_id` in the current working
    // directory unless the file already exists. Returns true when the file
    // was created, false when it already existed.
    [[nodiscard]] static Result<bool> ensure_steam_appid_file(uint32_t app_id) noexcept;

    struct Impl;

private:
    std::unique_ptr<Impl> impl_;
};

} // namespace vespera::net

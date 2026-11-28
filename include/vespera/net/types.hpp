#pragma once
// Vespera - vespera::net basic types (SPEC.md section 3.3).

#include <cstddef>
#include <cstdint>
#include <string>
#include <type_traits>
#include <vector>

namespace vespera::net {

using PeerId = uint64_t;    // SteamID64, or a transport-local handle (ENet / Loopback)
using ChannelId = uint8_t;

// 0 is never a valid peer on any backend.
inline constexpr PeerId kInvalidPeerId = 0;

enum class SendFlags : uint8_t {
    Reliable          = 0, // retransmitted until acknowledged, ordered per channel
    Unreliable        = 1, // may be lost; ENet keeps it sequenced (late packets dropped)
    UnreliableNoDelay = 2, // may be lost, unsequenced, never batched / delayed
};

enum class NetEventType : uint8_t {
    PeerConnected,
    PeerDisconnected,
    PacketReceived,
    LobbyCreated,
    LobbyJoined,
};

struct NetEvent {
    NetEventType type{NetEventType::PacketReceived};
    PeerId peer{kInvalidPeerId};
    ChannelId channel{0};
    uint64_t lobby_id{0};
    // Microseconds on vespera::net::monotonic_us() at which the transport
    // produced the event (packet receive time / connection change time).
    // Used for receive -> game-thread latency statistics.
    uint64_t timestamp_us{0};
    std::vector<std::byte> payload;
};

// Events cross the NetBridge SPSC queues: they must never throw while being
// moved or destroyed (SpscQueue<T> static_asserts the latter).
static_assert(std::is_nothrow_destructible_v<NetEvent>);
static_assert(std::is_nothrow_move_constructible_v<NetEvent>);
static_assert(std::is_nothrow_move_assignable_v<NetEvent>);

struct TransportConfig {
    std::string bind_address{"0.0.0.0"};
    uint16_t port{7777};           // 0 = let the OS / loopback hub pick a free port
    uint32_t max_peers{16};
    uint8_t channel_count{4};      // valid ChannelIds are [0, channel_count)
    uint32_t timeout_ms{5000};     // peer timeout / connection attempt timeout
    uint32_t steam_app_id{480};    // default: Spacewar AppID 480
    bool pump_on_game_thread{false};
    // Steam only: when true the transport calls SteamAPI_Init/RunCallbacks/
    // Shutdown itself; set false when the host game already owns SteamAPI.
    bool steam_init_api{true};
    // Steam only: create steam_appid.txt (with steam_app_id) in the working
    // directory when it does not exist yet.
    bool steam_write_appid_file{true};
};

// Largest payload accepted by send()/broadcast() on any Vespera backend.
inline constexpr std::size_t kMaxPayloadBytes = 1u << 20; // 1 MiB

} // namespace vespera::net

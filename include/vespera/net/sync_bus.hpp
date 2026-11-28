#pragma once
// Vespera - StateSyncBus: property state sync + epoch-fenced scene transition
// barrier (SPEC.md section 3.3), layered on NetBridge.
//
// Wire frame (all integers explicit little-endian, 13-byte header):
//   [MsgType:1][Epoch:4][KeyOrSceneId:4][PayloadLen:4][Payload: PayloadLen bytes]
//   StateUpdate  key   = PropertyKey, payload = property bytes   channel 1 (default Unreliable)
//   SceneBegin   key   = target scene id                         channel 0, Reliable
//   SceneReady   key   = loaded scene id                         channel 0, Reliable
//   SceneCommit  key   = committed scene id                      channel 0, Reliable
//   SceneAbort   key   = aborted target scene id                 channel 0, Reliable
// A frame whose PayloadLen does not match the datagram size is malformed.
//
// Topology: star. The transport host is the barrier coordinator and the only
// node that allocates epochs; clients talk to the host only (StateUpdates
// published by a client reach the host, not other clients).
//
// Scene transition barrier (SceneTransitionBarrier):
//   host   begin_scene_transition(S): ++epoch, Transitioning, waiting set =
//          online peers, broadcast SceneBegin(epoch, S).
//   client begin_scene_transition(S): sends a SceneBegin(epoch 0) *request*;
//          the host starts the transition (if it is InWorld).
//   client receives SceneBegin(e > epoch): adopts e, Transitioning.
//   any    mark_local_scene_loaded(S): Transitioning -> WaitingForPeers;
//          a client sends SceneReady(e, S) to the host.
//   host   commits when it is loaded and every peer still in the waiting set
//          is ready: broadcast SceneCommit(e, S), InWorld.
//   Fault tolerance:
//     * PeerDisconnected removes the peer from the waiting set and re-checks
//       the quorum (no permanent deadlock); a client that loses the host
//       aborts locally.
//     * Host: transition_timeout_ms without quorum -> broadcast SceneAbort,
//       back to InWorld. Client: no Commit/Abort within 2x timeout -> local
//       abort (recovers even if the host vanished silently).
//     * Every control frame with epoch != current epoch (or for a transition
//       that already finished) is dropped and counted in stale_epoch_dropped.
//
// Threading: game thread only (construction, tick_game_thread, all API
// calls). The bus drains ALL events of its NetBridge; packets on other
// channels are handed to the raw event callback. In NetBridge sync mode
// tick_game_thread() also calls pump_sync() before and after processing.

#include "vespera/core/log.hpp"
#include "vespera/core/result.hpp"
#include "vespera/net/metrics.hpp"
#include "vespera/net/net_bridge.hpp"
#include "vespera/net/types.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace vespera::net {

// FNV-1a 32-bit, for property-name -> PropertyKey.
[[nodiscard]] constexpr uint32_t fnv1a_32(std::string_view text) noexcept {
    uint32_t hash = 2166136261u;
    for (const char c : text) {
        hash ^= static_cast<uint8_t>(c);
        hash *= 16777619u;
    }
    return hash;
}

enum class SyncMsgType : uint8_t {
    StateUpdate = 1,
    SceneBegin = 2,
    SceneReady = 3,
    SceneCommit = 4,
    SceneAbort = 5,
};
inline constexpr std::size_t kSyncMsgTypeCount = 6; // index 0 unused

inline constexpr std::size_t kSyncHeaderBytes = 13;
inline constexpr ChannelId kSyncControlChannel = 0;
inline constexpr ChannelId kSyncStateChannel = 1;

struct SyncFrame {
    SyncMsgType type{SyncMsgType::StateUpdate};
    uint32_t epoch{0};
    uint32_t key{0}; // PropertyKey or scene id
    std::span<const std::byte> payload;
};

// Appends one encoded frame to `out`. Fails for oversized payloads.
[[nodiscard]] Result<void> encode_sync_frame(SyncMsgType type, uint32_t epoch, uint32_t key,
                                             std::span<const std::byte> payload, std::vector<std::byte>& out);
// Validates type, header size and PayloadLen. `payload` aliases `datagram`.
[[nodiscard]] Result<SyncFrame> decode_sync_frame(std::span<const std::byte> datagram) noexcept;

enum class SceneSyncState : uint8_t {
    InWorld,
    Transitioning,
    WaitingForPeers,
};
[[nodiscard]] std::string_view to_string(SceneSyncState state) noexcept;

struct StateSyncConfig {
    uint32_t transition_timeout_ms{10'000};
    SendFlags default_state_flags{SendFlags::Unreliable};
    std::size_t latency_sample_capacity{LatencySampler::kDefaultCapacity};
    // Time source in microseconds; defaults to monotonic_us(). Tests and
    // benchmarks pass LoopbackHub::now_us for deterministic simulated time.
    std::function<uint64_t()> clock;
};

struct SyncMessageCounters {
    uint64_t sent{0};
    uint64_t received{0};
    uint64_t bytes_sent{0};     // encoded frame bytes
    uint64_t bytes_received{0};
};

struct SyncBusMetrics {
    std::array<SyncMessageCounters, kSyncMsgTypeCount> by_type{}; // index = SyncMsgType value
    uint64_t transitions_started{0};
    uint64_t transitions_committed{0};
    uint64_t transitions_aborted{0};
    uint64_t stale_epoch_dropped{0};
    uint64_t malformed_dropped{0};
    uint64_t unknown_property_dropped{0};
    uint64_t peers_lost_during_transition{0};
    LatencySummary barrier_convergence; // begin -> commit as seen by this node (us)

    [[nodiscard]] const SyncMessageCounters& of(SyncMsgType t) const noexcept {
        return by_type[static_cast<std::size_t>(t)];
    }
};

struct SceneChangeEvent {
    enum class Kind : uint8_t { Begin, Committed, Aborted };
    Kind kind{Kind::Begin};
    uint32_t epoch{0};
    uint32_t scene_id{0};     // target scene of the transition
    uint64_t duration_us{0};  // Committed/Aborted: time since this node entered the transition
    std::string_view reason;  // Aborted: "timeout", "host_abort", "host_lost", "superseded"
};

class StateSyncBus {
public:
    using PropertyKey = uint32_t; // fnv1a_32 of the property name
    using StateApplyCallback = std::function<void(PeerId from, PropertyKey key, std::span<const std::byte> data)>;
    using SceneChangeCallback = std::function<void(const SceneChangeEvent&)>;
    using RawEventCallback = std::function<void(const NetEvent&)>;
    using ListenerId = uint32_t;

    // `bridge` must outlive the bus; the bus is its only drain_events() caller.
    explicit StateSyncBus(NetBridge& bridge, StateSyncConfig config = {}, Logger* logger = nullptr);
    ~StateSyncBus();
    StateSyncBus(const StateSyncBus&) = delete;
    StateSyncBus& operator=(const StateSyncBus&) = delete;

    void register_property(PropertyKey key, StateApplyCallback on_remote_update);
    bool unregister_property(PropertyKey key) noexcept;
    [[nodiscard]] Result<void> publish_local_state(PropertyKey key, std::span<const std::byte> data,
                                                   SendFlags flags = SendFlags::Unreliable);

    // Host: starts a new epoch. Client: asks the host to start one.
    [[nodiscard]] Result<void> begin_scene_transition(uint32_t target_scene_id);
    [[nodiscard]] Result<void> mark_local_scene_loaded(uint32_t loaded_scene_id);
    [[nodiscard]] SceneSyncState scene_state() const noexcept { return state_; }
    [[nodiscard]] uint32_t current_epoch() const noexcept { return epoch_; }
    [[nodiscard]] uint32_t current_scene() const noexcept { return current_scene_; }
    [[nodiscard]] uint32_t target_scene() const noexcept { return target_scene_; }
    [[nodiscard]] bool is_host() const noexcept;
    [[nodiscard]] std::size_t online_peers() const noexcept { return peers_.size(); }
    [[nodiscard]] bool has_peer(PeerId peer) const noexcept { return peers_.contains(peer); }

    // Multiple listeners (game code, Lua host, plugins). Returns an id > 0.
    ListenerId add_scene_listener(SceneChangeCallback cb);
    bool remove_scene_listener(ListenerId id) noexcept;
    void set_raw_event_callback(RawEventCallback cb) { raw_callback_ = std::move(cb); }

    // Game thread, once per frame: drains the bridge, applies remote state,
    // advances the barrier and enforces timeouts.
    void tick_game_thread();

    [[nodiscard]] SyncBusMetrics metrics() const noexcept;
    [[nodiscard]] NetBridge& bridge() noexcept { return bridge_; }

private:
    uint64_t now() const noexcept;
    Result<void> send_control(SyncMsgType type, uint32_t key, PeerId to, bool to_all);
    void handle_event(NetEvent& ev);
    void handle_frame(PeerId from, const SyncFrame& frame, std::size_t wire_bytes);
    void on_peer_connected(PeerId peer);
    void on_peer_disconnected(PeerId peer);
    void enter_transition(uint32_t epoch, uint32_t scene_id);
    void host_check_quorum();
    void finish(SceneChangeEvent::Kind kind, std::string_view reason);
    void notify(const SceneChangeEvent& ev);
    void check_timeouts();
    void count_stale() noexcept { ++metrics_.stale_epoch_dropped; }

    NetBridge& bridge_;
    StateSyncConfig config_;
    Logger* logger_;

    std::unordered_map<PropertyKey, StateApplyCallback> properties_;
    std::vector<std::pair<ListenerId, SceneChangeCallback>> listeners_;
    ListenerId next_listener_{1};
    RawEventCallback raw_callback_;

    std::unordered_set<PeerId> peers_;
    PeerId host_peer_{kInvalidPeerId}; // client: the coordinator

    SceneSyncState state_{SceneSyncState::InWorld};
    uint32_t epoch_{0};
    uint32_t current_scene_{0};
    uint32_t target_scene_{0};
    uint64_t transition_started_us_{0};
    bool local_loaded_{false};
    std::unordered_set<PeerId> waiting_;
    std::unordered_set<PeerId> ready_;

    std::vector<NetEvent> events_;
    std::vector<std::byte> scratch_;
    SyncBusMetrics metrics_;
    LatencySampler convergence_;
};

} // namespace vespera::net

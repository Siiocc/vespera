#pragma once
// Vespera - NetBridge: Game Thread <-> Network Thread bridge over two lock-free
// SPSC queues (SPEC.md section 4.1 / 4.2).
//
//   game thread  --enqueue_send/enqueue_broadcast-->  game_to_net_  --> ITransport::send
//   game thread  <--drain_events--  net_to_game_  <--  ITransport::poll
//
// Modes
//   * Async (default): start() launches a std::jthread "network thread" that
//     owns the transport: it drains game_to_net_, calls send()/broadcast() and
//     polls the transport, pushing events into net_to_game_. While running,
//     no other thread may touch the transport.
//   * Sync (NetBridgeConfig::pump_on_game_thread = true): no thread is created
//     and the transport is never touched outside pump_sync(), which the game
//     thread calls once per frame (for hosts that already pump SteamAPI).
//
// Thread roles: exactly one "game thread" calls enqueue_*, drain_events and
// pump_sync (it is the SPSC producer of game_to_net_ and consumer of
// net_to_game_). start()/stop() belong to the owner and must not race with
// each other. metrics() may be called from any thread.
//
// Inbound back-pressure: when net_to_game_ is full the network thread keeps
// events in a private backlog (bounded by inbound_backlog_limit) and retries,
// so Reliable traffic is not lost while the game thread catches up; only
// events beyond the backlog limit are dropped (inbound_dropped).

#include "vespera/core/log.hpp"
#include "vespera/core/result.hpp"
#include "vespera/core/spsc_queue.hpp"
#include "vespera/net/metrics.hpp"
#include "vespera/net/transport.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <span>
#include <thread>
#include <type_traits>
#include <vector>

namespace vespera::net {

struct NetBridgeConfig {
    std::size_t outbound_capacity{4096};      // game_to_net_ slots (rounded to 2^n)
    std::size_t inbound_capacity{4096};       // net_to_game_ slots (rounded to 2^n)
    std::size_t inbound_backlog_limit{65536}; // network-thread overflow buffer
    std::size_t max_sends_per_iteration{1024};
    uint32_t idle_wait_us{250};               // network thread sleep when idle
    std::size_t latency_sample_capacity{LatencySampler::kDefaultCapacity};
    bool pump_on_game_thread{false};
};

// Message carried by game_to_net_.
struct OutboundMessage {
    PeerId peer{kInvalidPeerId};
    ChannelId channel{0};
    SendFlags flags{SendFlags::Reliable};
    bool broadcast{false};
    uint64_t enqueue_us{0};
    std::vector<std::byte> payload;
};
static_assert(std::is_nothrow_destructible_v<OutboundMessage>);
static_assert(std::is_nothrow_move_constructible_v<OutboundMessage>);

class NetBridge {
public:
    // Borrows the transport: it must outlive the bridge.
    explicit NetBridge(ITransport& transport, NetBridgeConfig config = {}, Logger* logger = nullptr);
    // Owns the transport. `transport` must not be null.
    explicit NetBridge(std::unique_ptr<ITransport> transport, NetBridgeConfig config = {},
                       Logger* logger = nullptr);
    ~NetBridge(); // stop()

    NetBridge(const NetBridge&) = delete;
    NetBridge& operator=(const NetBridge&) = delete;

    // Async mode: launches the network thread. Sync mode: no-op success.
    [[nodiscard]] Result<void> start();
    // Joins the network thread (after a final best-effort flush of queued
    // outbound messages). Does not shut the transport down. Idempotent.
    void stop() noexcept;
    [[nodiscard]] bool running() const noexcept { return running_.load(std::memory_order_acquire); }
    [[nodiscard]] bool sync_mode() const noexcept { return config_.pump_on_game_thread; }

    // ---- game thread ------------------------------------------------------
    // Non-blocking; fails with NetSendFailed when the outbound queue is full,
    // InvalidArgument for oversized payloads. Copies the payload.
    [[nodiscard]] Result<void> enqueue_send(PeerId peer, ChannelId channel, std::span<const std::byte> data,
                                            SendFlags flags = SendFlags::Reliable) noexcept;
    [[nodiscard]] Result<void> enqueue_broadcast(ChannelId channel, std::span<const std::byte> data,
                                                 SendFlags flags = SendFlags::Reliable) noexcept;

    // Moves up to max_events pending events into `out` (appends). Returns the
    // number moved. If `out` cannot grow, stops early (events stay queued).
    std::size_t drain_events(std::vector<NetEvent>& out, std::size_t max_events = SIZE_MAX) noexcept;

    // Sync mode only: send queued outbound messages, then poll the transport.
    // Returns NetNotInitialized in async mode.
    [[nodiscard]] Result<void> pump_sync() noexcept;

    // ---- any thread -------------------------------------------------------
    [[nodiscard]] BridgeMetrics metrics() const noexcept;
    [[nodiscard]] ITransport& transport() noexcept { return *transport_; }
    [[nodiscard]] std::size_t outbound_capacity() const noexcept { return game_to_net_.capacity(); }
    [[nodiscard]] std::size_t inbound_capacity() const noexcept { return net_to_game_.capacity(); }

private:
    Result<void> enqueue(OutboundMessage&& msg) noexcept;
    bool pump_once() noexcept; // network role: one send+poll pass; true if work was done
    void flush_outbound() noexcept;
    void forward_inbound() noexcept;
    void network_main(std::stop_token stop) noexcept;
    void wake_network() noexcept;

    NetBridgeConfig config_;
    Logger* logger_;
    std::unique_ptr<ITransport> owned_;
    ITransport* transport_;

    SpscQueue<OutboundMessage> game_to_net_;
    SpscQueue<NetEvent> net_to_game_;

    // Network-role state (network thread, or game thread in sync mode).
    std::vector<NetEvent> poll_scratch_;
    std::deque<NetEvent> backlog_;

    // Telemetry. Each counter / sampler has exactly one writer thread.
    std::atomic<uint64_t> outbound_enqueued_{0};
    std::atomic<uint64_t> outbound_dropped_{0};
    std::atomic<uint64_t> outbound_sent_{0};
    std::atomic<uint64_t> outbound_send_failed_{0};
    std::atomic<uint64_t> outbound_bytes_enqueued_{0};
    std::atomic<uint64_t> inbound_delivered_{0};
    std::atomic<uint64_t> inbound_dropped_{0};
    std::atomic<uint64_t> inbound_bytes_delivered_{0};
    std::atomic<uint64_t> outbound_hwm_{0};
    std::atomic<uint64_t> inbound_hwm_{0};
    LatencySampler game_drain_latency_;
    LatencySampler game_enqueue_latency_;
    LatencySampler enqueue_to_send_latency_;
    LatencySampler recv_to_game_latency_;

    std::atomic<bool> running_{false};
    std::atomic<bool> network_idle_{false};
    void* wake_event_{nullptr}; // HANDLE (auto-reset), owned
    void* idle_timer_{nullptr}; // HANDLE (high-resolution waitable timer), owned
    std::jthread network_thread_; // last member: joined before anything above is destroyed
};

} // namespace vespera::net

#pragma once
// Vespera - in-memory loopback transport with deterministic link impairment.
//
// A LoopbackHub is an explicit "virtual network" object (no global state):
// every LoopbackTransport created on the same hub can host or connect by
// port, without touching real sockets. Endpoint strings accept "7777",
// "127.0.0.1:7777" or "loopback:7777" (the part after the last ':').
//
// Link impairment (LinkProfile) is applied by the SENDER to each datagram it
// emits, using a std::mt19937_64 seeded from LinkProfile::seed:
//   * one-way delay  = base_oneway_ms + U[0, jitter_ms]
//   * reorder        : with probability reorder_rate a datagram gets an extra
//                      max(jitter, base/2, 1 ms) delay, so later datagrams overtake it
//   * Unreliable / UnreliableNoDelay: each datagram is lost with probability
//                      loss_rate and counted in packets_dropped_simulated.
//                      Surviving datagrams may arrive out of order.
//   * Reliable       : never lost. Every lost transmission attempt is counted in
//                      retransmissions_simulated and delays delivery by one
//                      retransmission timeout RTO = 2*base + 4*jitter + 1 ms
//                      (attempts are capped at 32; loss_rate is clamped to
//                      [0, 0.95]). Reliable datagrams stay in order per
//                      (sender, receiver, channel) - head-of-line blocking is
//                      modelled by never delivering one before its predecessor.
// Wire accounting: every transmission (including retransmissions and dropped
// datagrams) costs payload + kSimulatedHeaderBytes in bytes_sent; acks are not
// modelled. Connection/disconnection notifications are not delayed or lost.
//
// Determinism: with LoopbackClock::Simulated, time only moves through
// LoopbackHub::advance_us(), so a single-threaded test that issues the same
// calls with the same seed observes exactly the same deliveries, order and
// counters. With LoopbackClock::Steady the same random decisions are taken but
// delivery follows the real clock.

#include "vespera/core/log.hpp"
#include "vespera/net/transport.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>

namespace vespera::net {

struct LinkProfile {
    uint32_t base_oneway_ms{0};
    uint32_t jitter_ms{0};
    double loss_rate{0.0};    // [0, 1]
    double reorder_rate{0.0}; // [0, 1]
    uint64_t seed{0x5EED5EED5EED5EEDull};
};

enum class LoopbackClock : uint8_t {
    Steady,    // vespera::net::monotonic_us()
    Simulated, // manual time, advanced by LoopbackHub::advance_us()
};

class LoopbackTransport;

class LoopbackHub {
public:
    [[nodiscard]] static std::shared_ptr<LoopbackHub> create(LoopbackClock clock = LoopbackClock::Steady);

    ~LoopbackHub();
    LoopbackHub(const LoopbackHub&) = delete;
    LoopbackHub& operator=(const LoopbackHub&) = delete;

    [[nodiscard]] LoopbackClock clock() const noexcept;
    [[nodiscard]] uint64_t now_us() const noexcept;
    // Simulated clock only (no-op otherwise). Thread-safe.
    void advance_us(uint64_t delta_us) noexcept;

    struct Impl;

private:
    explicit LoopbackHub(LoopbackClock clock);
    friend class LoopbackTransport;
    std::unique_ptr<Impl> impl_;
};

class LoopbackTransport final : public ITransport {
public:
    static constexpr std::size_t kSimulatedHeaderBytes = 8;

    explicit LoopbackTransport(std::shared_ptr<LoopbackHub> hub, LinkProfile profile = {},
                               Logger* logger = nullptr);
    ~LoopbackTransport() override;

    LoopbackTransport(const LoopbackTransport&) = delete;
    LoopbackTransport& operator=(const LoopbackTransport&) = delete;

    [[nodiscard]] Result<void> start_host(const TransportConfig& cfg) override;
    [[nodiscard]] Result<void> connect(std::string_view endpoint) override;
    void shutdown() override;

    [[nodiscard]] Result<void> send(PeerId peer, ChannelId channel, std::span<const std::byte> data,
                                    SendFlags flags) override;
    [[nodiscard]] Result<void> broadcast(ChannelId channel, std::span<const std::byte> data,
                                         SendFlags flags) override;
    void poll(std::vector<NetEvent>& out_events) override;

    [[nodiscard]] PeerId local_peer_id() const noexcept override;
    [[nodiscard]] bool is_host() const noexcept override;
    [[nodiscard]] TransportStats stats() const noexcept override;

    // Validated copy (rates clamped). Takes effect for subsequent sends.
    void set_link_profile(const LinkProfile& profile) noexcept;
    [[nodiscard]] LinkProfile link_profile() const noexcept;
    // Port actually registered on the hub (resolves port 0), 0 when not hosting.
    [[nodiscard]] uint16_t bound_port() const noexcept;
    // Datagrams scheduled to THIS endpoint that are not yet due.
    [[nodiscard]] std::size_t pending_inbound() const noexcept;

    struct Impl;

private:
    std::unique_ptr<Impl> impl_;
};

} // namespace vespera::net

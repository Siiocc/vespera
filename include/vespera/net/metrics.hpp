#pragma once
// Vespera - lightweight built-in telemetry for vespera::net.
//
// LatencySampler is a fixed-capacity ring of the most recent samples. record()
// is wait-free and never allocates (the ring is allocated once in the
// constructor); summarize() copies and sorts the retained window, so it
// allocates and is meant for reporting, not for the hot path.
//
// Threading: one writer thread per sampler; summarize()/count() may run
// concurrently on any thread (slots are relaxed atomics, so a concurrent
// summary is a consistent-enough snapshot of individually valid samples).

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>

namespace vespera::net {

// Monotonic microsecond clock shared by every vespera::net component.
[[nodiscard]] inline uint64_t monotonic_us() noexcept {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                                     std::chrono::steady_clock::now().time_since_epoch())
                                     .count());
}

struct LatencySummary {
    double p50_us{0.0};
    double p95_us{0.0};
    double p99_us{0.0};
    double max_us{0.0};
    uint64_t sample_count{0}; // total samples ever recorded (>= retained window)
};

class LatencySampler {
public:
    static constexpr std::size_t kDefaultCapacity = 8192;

    // capacity is clamped to [1, 2^24]. Allocates once.
    explicit LatencySampler(std::size_t capacity = kDefaultCapacity);

    LatencySampler(const LatencySampler&) = delete;
    LatencySampler& operator=(const LatencySampler&) = delete;
    LatencySampler(LatencySampler&&) = delete;
    LatencySampler& operator=(LatencySampler&&) = delete;

    void record(double microseconds) noexcept;
    void record_us(uint64_t microseconds) noexcept { record(static_cast<double>(microseconds)); }

    // Nearest-rank percentiles over the retained window. `max_us` covers the
    // retained window too. Never throws: returns an empty summary if the copy
    // cannot be allocated.
    [[nodiscard]] LatencySummary summarize() const noexcept;

    [[nodiscard]] uint64_t count() const noexcept { return count_.load(std::memory_order_acquire); }
    [[nodiscard]] std::size_t capacity() const noexcept { return capacity_; }
    // Not safe concurrently with record().
    void reset() noexcept;

private:
    std::size_t capacity_;
    std::unique_ptr<std::atomic<uint64_t>[]> slots_; // bit patterns of doubles
    std::atomic<uint64_t> count_{0};
};

// Nearest-rank summary of an arbitrary sample set (sorts `samples` in place).
// Helper for offline benchmark reporting.
[[nodiscard]] LatencySummary summarize_samples(double* samples, std::size_t count) noexcept;

struct TransportStats {
    uint64_t packets_sent{0};              // application packets handed to the wire (per peer)
    uint64_t packets_received{0};          // application packets delivered by poll()
    uint64_t bytes_sent{0};                // wire bytes incl. protocol headers, acks, retransmissions
    uint64_t bytes_received{0};            // wire bytes incl. protocol headers
    uint64_t payload_bytes_sent{0};        // application payload bytes only
    uint64_t payload_bytes_received{0};
    uint64_t packets_dropped_simulated{0}; // LinkProfile drops (Unreliable) - Loopback only
    uint64_t retransmissions_simulated{0}; // LinkProfile Reliable re-sends - Loopback only
    uint64_t send_failures{0};
    double rtt_ms{0.0};                    // backend-reported mean RTT, 0 when unknown
};

struct BridgeMetrics {
    uint64_t outbound_enqueued{0};       // messages accepted by enqueue_send/enqueue_broadcast
    uint64_t outbound_dropped{0};        // rejected: outbound queue full / invalid
    uint64_t outbound_sent{0};           // handed to ITransport successfully
    uint64_t outbound_send_failed{0};    // ITransport::send/broadcast returned an error
    uint64_t outbound_bytes_enqueued{0};
    uint64_t inbound_delivered{0};       // events handed to the game thread by drain_events
    uint64_t inbound_dropped{0};         // inbound queue + backlog full
    uint64_t inbound_bytes_delivered{0};
    uint64_t outbound_high_watermark{0}; // max observed game_to_net queue depth
    uint64_t inbound_high_watermark{0};  // max observed net_to_game queue depth
    LatencySummary game_drain_latency;       // cost of each drain_events() call (game thread)
    LatencySummary game_enqueue_latency;     // cost of each enqueue_* call (game thread)
    LatencySummary enqueue_to_send_latency;  // enqueue -> ITransport::send (queue residence)
    LatencySummary recv_to_game_latency;     // transport receive -> drain_events
};

} // namespace vespera::net

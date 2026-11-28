#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "vespera/net/net_bridge.hpp"

#include <algorithm>
#include <utility>

namespace vespera::net {
namespace {

constexpr int kSpinsBeforeSleep = 64;

void update_max(std::atomic<uint64_t>& hwm, uint64_t value) noexcept {
    // Single writer: a relaxed load/store pair is enough.
    if (value > hwm.load(std::memory_order_relaxed)) hwm.store(value, std::memory_order_relaxed);
}

} // namespace

NetBridge::NetBridge(ITransport& transport, NetBridgeConfig config, Logger* logger)
    : config_(config),
      logger_(logger),
      transport_(&transport),
      game_to_net_(config.outbound_capacity),
      net_to_game_(config.inbound_capacity),
      game_drain_latency_(config.latency_sample_capacity),
      game_enqueue_latency_(config.latency_sample_capacity),
      enqueue_to_send_latency_(config.latency_sample_capacity),
      recv_to_game_latency_(config.latency_sample_capacity) {
    if (config_.max_sends_per_iteration == 0) config_.max_sends_per_iteration = 1;
}

NetBridge::NetBridge(std::unique_ptr<ITransport> transport, NetBridgeConfig config, Logger* logger)
    : config_(config),
      logger_(logger),
      owned_(std::move(transport)),
      transport_(owned_.get()),
      game_to_net_(config.outbound_capacity),
      net_to_game_(config.inbound_capacity),
      game_drain_latency_(config.latency_sample_capacity),
      game_enqueue_latency_(config.latency_sample_capacity),
      enqueue_to_send_latency_(config.latency_sample_capacity),
      recv_to_game_latency_(config.latency_sample_capacity) {
    if (config_.max_sends_per_iteration == 0) config_.max_sends_per_iteration = 1;
}

NetBridge::~NetBridge() {
    stop();
    if (wake_event_ != nullptr) ::CloseHandle(static_cast<HANDLE>(wake_event_));
    if (idle_timer_ != nullptr) ::CloseHandle(static_cast<HANDLE>(idle_timer_));
}

Result<void> NetBridge::start() {
    if (transport_ == nullptr) return make_error(ErrorCode::InvalidArgument, "NetBridge has no transport");
    if (config_.pump_on_game_thread) return ok(); // driven by pump_sync()
    if (running()) return make_error(ErrorCode::InvalidArgument, "NetBridge network thread already running");

    if (wake_event_ == nullptr) {
        wake_event_ = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (wake_event_ == nullptr) {
            return make_error(ErrorCode::InternalError, "CreateEventW failed: " + std::to_string(::GetLastError()));
        }
    }
    if (idle_timer_ == nullptr) {
        idle_timer_ = ::CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                               TIMER_ALL_ACCESS);
        if (idle_timer_ == nullptr) { // pre-1803 Windows: coarse timer
            idle_timer_ = ::CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
        }
    }

    running_.store(true, std::memory_order_release);
    try {
        network_thread_ = std::jthread([this](std::stop_token st) { network_main(st); });
    } catch (const std::exception& e) {
        running_.store(false, std::memory_order_release);
        return make_error(ErrorCode::InternalError, std::string("failed to start network thread: ") + e.what());
    }
    if (logger_) logger_->info("NetBridge: network thread started");
    return ok();
}

void NetBridge::stop() noexcept {
    if (!network_thread_.joinable()) return;
    network_thread_.request_stop();
    wake_network();
    if (wake_event_ != nullptr) ::SetEvent(static_cast<HANDLE>(wake_event_));
    try {
        network_thread_.join();
    } catch (...) {
    }
    running_.store(false, std::memory_order_release);
    if (logger_) logger_->info("NetBridge: network thread stopped");
}

// ---------------------------------------------------------------------------
// Game thread
// ---------------------------------------------------------------------------
Result<void> NetBridge::enqueue(OutboundMessage&& msg) noexcept {
    const std::size_t bytes = msg.payload.size();
    if (!game_to_net_.try_push(std::move(msg))) {
        outbound_dropped_.fetch_add(1, std::memory_order_relaxed);
        return make_error(ErrorCode::NetSendFailed, "NetBridge outbound queue full");
    }
    outbound_enqueued_.fetch_add(1, std::memory_order_relaxed);
    outbound_bytes_enqueued_.fetch_add(bytes, std::memory_order_relaxed);
    update_max(outbound_hwm_, game_to_net_.size_approx());
    wake_network();
    return ok();
}

Result<void> NetBridge::enqueue_send(PeerId peer, ChannelId channel, std::span<const std::byte> data,
                                     SendFlags flags) noexcept {
    const uint64_t t0 = monotonic_us();
    Result<void> result;
    if (data.size() > kMaxPayloadBytes) {
        outbound_dropped_.fetch_add(1, std::memory_order_relaxed);
        result = make_error(ErrorCode::InvalidArgument, "payload too large");
    } else {
        try {
            OutboundMessage msg;
            msg.peer = peer;
            msg.channel = channel;
            msg.flags = flags;
            msg.enqueue_us = t0;
            msg.payload.assign(data.begin(), data.end());
            result = enqueue(std::move(msg));
        } catch (...) {
            outbound_dropped_.fetch_add(1, std::memory_order_relaxed);
            result = make_error(ErrorCode::InternalError, "out of memory copying payload");
        }
    }
    game_enqueue_latency_.record_us(monotonic_us() - t0);
    return result;
}

Result<void> NetBridge::enqueue_broadcast(ChannelId channel, std::span<const std::byte> data,
                                          SendFlags flags) noexcept {
    const uint64_t t0 = monotonic_us();
    Result<void> result;
    if (data.size() > kMaxPayloadBytes) {
        outbound_dropped_.fetch_add(1, std::memory_order_relaxed);
        result = make_error(ErrorCode::InvalidArgument, "payload too large");
    } else {
        try {
            OutboundMessage msg;
            msg.broadcast = true;
            msg.channel = channel;
            msg.flags = flags;
            msg.enqueue_us = t0;
            msg.payload.assign(data.begin(), data.end());
            result = enqueue(std::move(msg));
        } catch (...) {
            outbound_dropped_.fetch_add(1, std::memory_order_relaxed);
            result = make_error(ErrorCode::InternalError, "out of memory copying payload");
        }
    }
    game_enqueue_latency_.record_us(monotonic_us() - t0);
    return result;
}

std::size_t NetBridge::drain_events(std::vector<NetEvent>& out, std::size_t max_events) noexcept {
    const uint64_t t0 = monotonic_us();
    std::size_t moved = 0;
    while (moved < max_events) {
        NetEvent* ev = net_to_game_.front();
        if (ev == nullptr) break;
        try {
            out.reserve(out.size() + 1);
        } catch (...) {
            break; // leave it queued
        }
        const uint64_t now = monotonic_us();
        if (ev->timestamp_us != 0 && now >= ev->timestamp_us) {
            recv_to_game_latency_.record_us(now - ev->timestamp_us);
        }
        inbound_bytes_delivered_.fetch_add(ev->payload.size(), std::memory_order_relaxed);
        out.push_back(std::move(*ev)); // capacity reserved: cannot throw
        net_to_game_.pop();
        ++moved;
    }
    inbound_delivered_.fetch_add(moved, std::memory_order_relaxed);
    game_drain_latency_.record_us(monotonic_us() - t0);
    return moved;
}

Result<void> NetBridge::pump_sync() noexcept {
    if (!config_.pump_on_game_thread) {
        return make_error(ErrorCode::NetNotInitialized, "pump_sync() requires pump_on_game_thread mode");
    }
    if (transport_ == nullptr) return make_error(ErrorCode::InvalidArgument, "NetBridge has no transport");
    (void)pump_once();
    return ok();
}

// ---------------------------------------------------------------------------
// Network role
// ---------------------------------------------------------------------------
void NetBridge::flush_outbound() noexcept {
    for (std::size_t n = 0; n < config_.max_sends_per_iteration; ++n) {
        OutboundMessage* msg = game_to_net_.front();
        if (msg == nullptr) break;
        const std::span<const std::byte> data(msg->payload.data(), msg->payload.size());
        bool sent = false;
        try {
            const Result<void> r = msg->broadcast ? transport_->broadcast(msg->channel, data, msg->flags)
                                                  : transport_->send(msg->peer, msg->channel, data, msg->flags);
            sent = r.has_value();
            if (!sent && logger_) logger_->debug("NetBridge: send failed: {}", r.error().message);
        } catch (...) {
            sent = false;
        }
        const uint64_t now = monotonic_us();
        enqueue_to_send_latency_.record_us(now >= msg->enqueue_us ? now - msg->enqueue_us : 0);
        (sent ? outbound_sent_ : outbound_send_failed_).fetch_add(1, std::memory_order_relaxed);
        game_to_net_.pop();
    }
}

void NetBridge::forward_inbound() noexcept {
    while (!backlog_.empty()) {
        if (!net_to_game_.try_push(std::move(backlog_.front()))) break;
        backlog_.pop_front();
    }
    for (NetEvent& ev : poll_scratch_) {
        if (backlog_.empty() && net_to_game_.try_push(std::move(ev))) continue;
        if (backlog_.size() >= config_.inbound_backlog_limit) {
            inbound_dropped_.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        try {
            backlog_.push_back(std::move(ev));
        } catch (...) {
            inbound_dropped_.fetch_add(1, std::memory_order_relaxed);
        }
    }
    poll_scratch_.clear();
    update_max(inbound_hwm_, net_to_game_.size_approx());
}

bool NetBridge::pump_once() noexcept {
    const bool had_outbound = !game_to_net_.empty_approx();
    flush_outbound();
    const std::size_t backlog_before = backlog_.size();
    try {
        transport_->poll(poll_scratch_);
    } catch (...) {
        if (logger_) logger_->error("NetBridge: transport poll threw");
    }
    const bool had_inbound = !poll_scratch_.empty();
    forward_inbound();
    return had_outbound || had_inbound || backlog_.size() != backlog_before;
}

void NetBridge::wake_network() noexcept {
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (network_idle_.load(std::memory_order_relaxed) && wake_event_ != nullptr) {
        ::SetEvent(static_cast<HANDLE>(wake_event_));
    }
}

void NetBridge::network_main(std::stop_token stop) noexcept {
    int idle_spins = 0;
    while (!stop.stop_requested()) {
        if (pump_once()) {
            idle_spins = 0;
            continue;
        }
        if (++idle_spins < kSpinsBeforeSleep) {
            ::SwitchToThread();
            continue;
        }
        // Publish "idle" before the final emptiness check (pairs with the fence
        // in wake_network) so a concurrent enqueue cannot be missed.
        network_idle_.store(true, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_seq_cst);
        if (game_to_net_.empty_approx() && !stop.stop_requested()) {
            HANDLE handles[2] = {static_cast<HANDLE>(wake_event_), static_cast<HANDLE>(idle_timer_)};
            DWORD count = 1;
            if (idle_timer_ != nullptr) {
                LARGE_INTEGER due;
                due.QuadPart = -static_cast<LONGLONG>(config_.idle_wait_us) * 10; // relative, 100 ns units
                if (::SetWaitableTimer(handles[1], &due, 0, nullptr, nullptr, FALSE)) count = 2;
            }
            const DWORD timeout_ms = count == 2 ? INFINITE : std::max<DWORD>(1, config_.idle_wait_us / 1000);
            ::WaitForMultipleObjects(count, handles, FALSE, timeout_ms);
        }
        network_idle_.store(false, std::memory_order_relaxed);
        idle_spins = kSpinsBeforeSleep / 2; // poll again soon, then re-sleep if still idle
    }
    // Final best-effort flush of everything the game thread queued before stop().
    for (int pass = 0; pass < 64 && !game_to_net_.empty_approx(); ++pass) flush_outbound();
    try {
        transport_->poll(poll_scratch_); // lets backends push the flushed datagrams out
    } catch (...) {
    }
    forward_inbound();
}

BridgeMetrics NetBridge::metrics() const noexcept {
    BridgeMetrics m;
    m.outbound_enqueued = outbound_enqueued_.load(std::memory_order_relaxed);
    m.outbound_dropped = outbound_dropped_.load(std::memory_order_relaxed);
    m.outbound_sent = outbound_sent_.load(std::memory_order_relaxed);
    m.outbound_send_failed = outbound_send_failed_.load(std::memory_order_relaxed);
    m.outbound_bytes_enqueued = outbound_bytes_enqueued_.load(std::memory_order_relaxed);
    m.inbound_delivered = inbound_delivered_.load(std::memory_order_relaxed);
    m.inbound_dropped = inbound_dropped_.load(std::memory_order_relaxed);
    m.inbound_bytes_delivered = inbound_bytes_delivered_.load(std::memory_order_relaxed);
    m.outbound_high_watermark = outbound_hwm_.load(std::memory_order_relaxed);
    m.inbound_high_watermark = inbound_hwm_.load(std::memory_order_relaxed);
    m.game_drain_latency = game_drain_latency_.summarize();
    m.game_enqueue_latency = game_enqueue_latency_.summarize();
    m.enqueue_to_send_latency = enqueue_to_send_latency_.summarize();
    m.recv_to_game_latency = recv_to_game_latency_.summarize();
    return m;
}

} // namespace vespera::net

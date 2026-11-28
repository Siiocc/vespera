#include "vespera/net/loopback_transport.hpp"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <mutex>
#include <random>
#include <string>
#include <unordered_map>
#include <utility>

namespace vespera::net {

// ---------------------------------------------------------------------------
// Hub / mailbox internals
// ---------------------------------------------------------------------------
namespace {

struct Mailbox {
    struct Item {
        uint64_t deliver_at;
        uint64_t seq;
        NetEvent event;
    };
    struct Later {
        bool operator()(const Item& a, const Item& b) const noexcept {
            return a.deliver_at != b.deliver_at ? a.deliver_at > b.deliver_at : a.seq > b.seq;
        }
    };

    std::mutex mu;
    PeerId id{kInvalidPeerId};
    bool open{true};
    uint8_t channel_count{4};
    uint32_t max_peers{16};
    std::unordered_map<PeerId, std::weak_ptr<Mailbox>> peers;
    std::vector<Item> heap; // min-heap on (deliver_at, seq)
    uint64_t next_seq{0};
    std::unordered_map<PeerId, uint64_t> last_from; // latest scheduled delivery per sender

    // Caller holds mu.
    void push(uint64_t deliver_at, NetEvent&& ev) {
        const auto it = last_from.find(ev.peer);
        if (it == last_from.end()) {
            last_from.emplace(ev.peer, deliver_at);
        } else if (deliver_at > it->second) {
            it->second = deliver_at;
        }
        heap.push_back(Item{deliver_at, next_seq++, std::move(ev)});
        std::push_heap(heap.begin(), heap.end(), Later{});
    }
};

using MailboxPtr = std::shared_ptr<Mailbox>;

Error net_error(ErrorCode code, std::string msg) { return make_error(code, std::move(msg)); }

bool parse_port(std::string_view endpoint, uint16_t& port) noexcept {
    const auto colon = endpoint.rfind(':');
    std::string_view digits = colon == std::string_view::npos ? endpoint : endpoint.substr(colon + 1);
    if (digits.empty()) return false;
    unsigned value = 0;
    const auto [ptr, ec] = std::from_chars(digits.data(), digits.data() + digits.size(), value);
    if (ec != std::errc{} || ptr != digits.data() + digits.size() || value == 0 || value > 65535) return false;
    port = static_cast<uint16_t>(value);
    return true;
}

} // namespace

struct LoopbackHub::Impl {
    LoopbackClock clock{LoopbackClock::Steady};
    std::atomic<uint64_t> sim_now{1'000'000}; // start at 1 s so "0" never means "now"
    std::mutex mu;
    std::unordered_map<uint16_t, std::weak_ptr<Mailbox>> hosts;
    std::atomic<PeerId> next_id{1};
    uint16_t next_ephemeral{49152};

    uint64_t now() const noexcept {
        return clock == LoopbackClock::Simulated ? sim_now.load(std::memory_order_acquire) : monotonic_us();
    }
};

LoopbackHub::LoopbackHub(LoopbackClock clock) : impl_(std::make_unique<Impl>()) { impl_->clock = clock; }
LoopbackHub::~LoopbackHub() = default;

std::shared_ptr<LoopbackHub> LoopbackHub::create(LoopbackClock clock) {
    return std::shared_ptr<LoopbackHub>(new LoopbackHub(clock));
}

LoopbackClock LoopbackHub::clock() const noexcept { return impl_->clock; }
uint64_t LoopbackHub::now_us() const noexcept { return impl_->now(); }
void LoopbackHub::advance_us(uint64_t delta_us) noexcept {
    if (impl_->clock == LoopbackClock::Simulated) {
        impl_->sim_now.fetch_add(delta_us, std::memory_order_acq_rel);
    }
}

// ---------------------------------------------------------------------------
// Transport
// ---------------------------------------------------------------------------
struct LoopbackTransport::Impl {
    static constexpr int kMaxReliableAttempts = 32;
    static constexpr double kMaxLoss = 0.95;

    std::shared_ptr<LoopbackHub> hub;
    Logger* logger{nullptr};
    LinkProfile profile;
    std::mt19937_64 rng;
    std::uniform_real_distribution<double> unit{0.0, 1.0};

    MailboxPtr self;                 // null when not running
    bool hosting{false};
    uint16_t port{0};
    uint8_t channel_count{4};
    std::atomic<PeerId> local_id{kInvalidPeerId};
    std::atomic<bool> host_flag{false};
    std::atomic<double> expected_rtt_ms{0.0}; // readable from stats() on any thread

    // Reliable ordering per (peer, channel): last scheduled delivery time.
    std::unordered_map<uint64_t, uint64_t> reliable_tail;

    std::atomic<uint64_t> packets_sent{0}, packets_received{0}, bytes_sent{0}, bytes_received{0};
    std::atomic<uint64_t> payload_sent{0}, payload_received{0}, dropped{0}, retransmits{0}, send_failures{0};

    uint64_t now() const noexcept { return hub->impl_->now(); }

    static LinkProfile sanitize(LinkProfile p) noexcept {
        auto clamp01 = [](double v, double hi) { return !(v >= 0.0) ? 0.0 : std::min(v, hi); };
        p.loss_rate = clamp01(p.loss_rate, 1.0);
        p.reorder_rate = clamp01(p.reorder_rate, 1.0);
        return p;
    }

    void apply_profile(const LinkProfile& p) noexcept {
        profile = sanitize(p);
        rng.seed(profile.seed);
        expected_rtt_ms.store(2.0 * (profile.base_oneway_ms + profile.jitter_ms / 2.0), std::memory_order_relaxed);
        reliable_tail.clear();
    }

    bool chance(double p) noexcept { return p > 0.0 && unit(rng) < p; }

    uint64_t sample_oneway() noexcept {
        const uint64_t base = uint64_t{profile.base_oneway_ms} * 1000;
        const uint64_t jitter = uint64_t{profile.jitter_ms} * 1000;
        uint64_t d = base;
        if (jitter > 0) {
            d += std::uniform_int_distribution<uint64_t>{0, jitter}(rng);
        }
        if (chance(profile.reorder_rate)) {
            d += std::max<uint64_t>({jitter, base / 2, 1000});
        }
        return d;
    }

    // Schedules one datagram towards `target`. Returns false if target closed.
    bool transmit(const MailboxPtr& target, PeerId target_id, ChannelId channel,
                  std::span<const std::byte> data, SendFlags flags) {
        const uint64_t wire = data.size() + kSimulatedHeaderBytes;
        const uint64_t t0 = now();
        uint64_t deliver_at = 0;
        if (flags == SendFlags::Reliable) {
            const double loss = std::min(profile.loss_rate, kMaxLoss);
            const uint64_t rto = 2ull * profile.base_oneway_ms * 1000 + 4ull * profile.jitter_ms * 1000 + 1000;
            uint64_t t = t0;
            int attempts = 1;
            while (attempts < kMaxReliableAttempts && chance(loss)) {
                retransmits.fetch_add(1, std::memory_order_relaxed);
                bytes_sent.fetch_add(wire, std::memory_order_relaxed); // lost attempt still hit the wire
                t += rto;
                ++attempts;
            }
            deliver_at = t + sample_oneway();
            uint64_t& tail = reliable_tail[(target_id << 8) | channel];
            deliver_at = std::max(deliver_at, tail);
            tail = deliver_at;
        } else {
            bytes_sent.fetch_add(wire, std::memory_order_relaxed);
            packets_sent.fetch_add(1, std::memory_order_relaxed);
            payload_sent.fetch_add(data.size(), std::memory_order_relaxed);
            if (chance(profile.loss_rate)) {
                dropped.fetch_add(1, std::memory_order_relaxed);
                return true; // silently lost, like a real datagram
            }
            deliver_at = t0 + sample_oneway();
        }

        NetEvent ev;
        ev.type = NetEventType::PacketReceived;
        ev.peer = local_id.load(std::memory_order_relaxed);
        ev.channel = channel;
        ev.payload.assign(data.begin(), data.end());
        {
            std::lock_guard lock(target->mu);
            if (!target->open) return false;
            target->push(deliver_at, std::move(ev));
        }
        if (flags == SendFlags::Reliable) {
            bytes_sent.fetch_add(wire, std::memory_order_relaxed);
            packets_sent.fetch_add(1, std::memory_order_relaxed);
            payload_sent.fetch_add(data.size(), std::memory_order_relaxed);
        }
        return true;
    }

    Result<void> validate(ChannelId channel, std::span<const std::byte> data) const {
        if (!self) return net_error(ErrorCode::NetNotInitialized, "loopback transport is not running");
        if (channel >= channel_count) {
            return net_error(ErrorCode::InvalidArgument, "channel " + std::to_string(channel) + " out of range");
        }
        if (data.size() > kMaxPayloadBytes) return net_error(ErrorCode::InvalidArgument, "payload too large");
        return ok();
    }

    Result<void> open_mailbox(uint8_t channels, uint32_t max_peers) {
        try {
            auto box = std::make_shared<Mailbox>();
            box->id = hub->impl_->next_id.fetch_add(1, std::memory_order_relaxed);
            box->channel_count = channels;
            box->max_peers = max_peers;
            self = std::move(box);
            local_id.store(self->id, std::memory_order_release);
            channel_count = channels;
            return ok();
        } catch (...) {
            return net_error(ErrorCode::InternalError, "out of memory creating loopback endpoint");
        }
    }
};

LoopbackTransport::LoopbackTransport(std::shared_ptr<LoopbackHub> hub, LinkProfile profile, Logger* logger)
    : impl_(std::make_unique<Impl>()) {
    impl_->hub = hub ? std::move(hub) : LoopbackHub::create();
    impl_->logger = logger;
    impl_->apply_profile(profile);
}

LoopbackTransport::~LoopbackTransport() { shutdown(); }

Result<void> LoopbackTransport::start_host(const TransportConfig& cfg) {
    try {
        if (impl_->self) return net_error(ErrorCode::InvalidArgument, "loopback transport already running");
        if (cfg.channel_count == 0) return net_error(ErrorCode::InvalidArgument, "channel_count must be >= 1");
        if (cfg.max_peers == 0) return net_error(ErrorCode::InvalidArgument, "max_peers must be >= 1");

        auto& hub = *impl_->hub->impl_;
        std::lock_guard lock(hub.mu);
        uint16_t port = cfg.port;
        auto taken = [&](uint16_t p) {
            const auto it = hub.hosts.find(p);
            return it != hub.hosts.end() && !it->second.expired();
        };
        if (port == 0) {
            for (int i = 0; i < 16384 && (port == 0 || taken(port)); ++i) {
                port = hub.next_ephemeral;
                hub.next_ephemeral = hub.next_ephemeral == 65535 ? 49152 : static_cast<uint16_t>(hub.next_ephemeral + 1);
            }
            if (taken(port)) return net_error(ErrorCode::InternalError, "no free loopback port");
        } else if (taken(port)) {
            return net_error(ErrorCode::AccessDenied, "loopback port " + std::to_string(port) + " already in use");
        }
        if (auto r = impl_->open_mailbox(cfg.channel_count, cfg.max_peers); !r) return r;
        hub.hosts[port] = impl_->self;
        impl_->hosting = true;
        impl_->host_flag.store(true, std::memory_order_release);
        impl_->port = port;
        if (impl_->logger) impl_->logger->info("loopback: hosting on port {}", port);
        return ok();
    } catch (...) {
        impl_->self.reset();
        return net_error(ErrorCode::InternalError, "loopback start_host failed");
    }
}

Result<void> LoopbackTransport::connect(std::string_view endpoint) {
    try {
        if (impl_->self) return net_error(ErrorCode::InvalidArgument, "loopback transport already running");
        uint16_t port = 0;
        if (!parse_port(endpoint, port)) {
            return net_error(ErrorCode::InvalidArgument, "bad loopback endpoint '" + std::string(endpoint) + "'");
        }
        MailboxPtr host;
        {
            auto& hub = *impl_->hub->impl_;
            std::lock_guard lock(hub.mu);
            const auto it = hub.hosts.find(port);
            if (it != hub.hosts.end()) host = it->second.lock();
        }
        if (!host) return net_error(ErrorCode::NotFound, "no loopback host on port " + std::to_string(port));

        uint8_t channels = 0;
        PeerId host_id = kInvalidPeerId;
        {
            std::lock_guard lock(host->mu);
            if (!host->open) return net_error(ErrorCode::NotFound, "loopback host is shutting down");
            if (host->peers.size() >= host->max_peers) return net_error(ErrorCode::OutOfBounds, "loopback host is full");
            channels = host->channel_count;
            host_id = host->id;
        }
        if (auto r = impl_->open_mailbox(channels, 1); !r) return r;
        const uint64_t now = impl_->now();
        const PeerId me = impl_->self->id;
        {
            std::lock_guard lock(host->mu);
            if (!host->open) {
                impl_->self.reset();
                return net_error(ErrorCode::NotFound, "loopback host is shutting down");
            }
            host->peers.emplace(me, impl_->self);
            NetEvent ev;
            ev.type = NetEventType::PeerConnected;
            ev.peer = me;
            host->push(now, std::move(ev));
        }
        {
            std::lock_guard lock(impl_->self->mu);
            impl_->self->peers.emplace(host_id, host);
            NetEvent ev;
            ev.type = NetEventType::PeerConnected;
            ev.peer = host_id;
            impl_->self->push(now, std::move(ev));
        }
        impl_->hosting = false;
        impl_->host_flag.store(false, std::memory_order_release);
        impl_->port = 0;
        return ok();
    } catch (...) {
        impl_->self.reset();
        return net_error(ErrorCode::InternalError, "loopback connect failed");
    }
}

void LoopbackTransport::shutdown() {
    MailboxPtr self = std::move(impl_->self);
    if (!self) return;
    try {
        if (impl_->hosting) {
            auto& hub = *impl_->hub->impl_;
            std::lock_guard lock(hub.mu);
            const auto it = hub.hosts.find(impl_->port);
            if (it != hub.hosts.end() && it->second.lock() == self) hub.hosts.erase(it);
        }
        std::unordered_map<PeerId, std::weak_ptr<Mailbox>> peers;
        {
            std::lock_guard lock(self->mu);
            self->open = false;
            peers.swap(self->peers);
            self->heap.clear();
        }
        const uint64_t now = impl_->now();
        for (auto& [id, weak] : peers) {
            MailboxPtr peer = weak.lock();
            if (!peer) continue;
            std::lock_guard lock(peer->mu);
            peer->peers.erase(self->id);
            if (!peer->open) continue;
            uint64_t at = now;
            if (const auto it = peer->last_from.find(self->id); it != peer->last_from.end()) {
                at = std::max(at, it->second); // in-flight data from us is delivered first
            }
            NetEvent ev;
            ev.type = NetEventType::PeerDisconnected;
            ev.peer = self->id;
            peer->push(at, std::move(ev));
        }
    } catch (...) {
        // Best effort: peers may miss the disconnect notification.
    }
    impl_->hosting = false;
    impl_->host_flag.store(false, std::memory_order_release);
    impl_->port = 0;
    impl_->reliable_tail.clear();
}

Result<void> LoopbackTransport::send(PeerId peer, ChannelId channel, std::span<const std::byte> data,
                                     SendFlags flags) {
    if (auto r = impl_->validate(channel, data); !r) {
        impl_->send_failures.fetch_add(1, std::memory_order_relaxed);
        return r;
    }
    try {
        MailboxPtr target;
        {
            std::lock_guard lock(impl_->self->mu);
            const auto it = impl_->self->peers.find(peer);
            if (it != impl_->self->peers.end()) target = it->second.lock();
        }
        if (!target || !impl_->transmit(target, peer, channel, data, flags)) {
            impl_->send_failures.fetch_add(1, std::memory_order_relaxed);
            return net_error(ErrorCode::NetPeerNotFound, "loopback peer " + std::to_string(peer) + " not connected");
        }
        return ok();
    } catch (...) {
        impl_->send_failures.fetch_add(1, std::memory_order_relaxed);
        return net_error(ErrorCode::NetSendFailed, "loopback send failed (out of memory)");
    }
}

Result<void> LoopbackTransport::broadcast(ChannelId channel, std::span<const std::byte> data, SendFlags flags) {
    if (auto r = impl_->validate(channel, data); !r) {
        impl_->send_failures.fetch_add(1, std::memory_order_relaxed);
        return r;
    }
    try {
        std::vector<std::pair<PeerId, MailboxPtr>> targets;
        {
            std::lock_guard lock(impl_->self->mu);
            targets.reserve(impl_->self->peers.size());
            for (auto& [id, weak] : impl_->self->peers) {
                if (auto p = weak.lock()) targets.emplace_back(id, std::move(p));
            }
        }
        std::sort(targets.begin(), targets.end(),
                  [](const auto& a, const auto& b) { return a.first < b.first; }); // deterministic RNG order
        for (auto& [id, box] : targets) {
            (void)impl_->transmit(box, id, channel, data, flags);
        }
        return ok();
    } catch (...) {
        impl_->send_failures.fetch_add(1, std::memory_order_relaxed);
        return net_error(ErrorCode::NetSendFailed, "loopback broadcast failed (out of memory)");
    }
}

void LoopbackTransport::poll(std::vector<NetEvent>& out_events) {
    const MailboxPtr& self = impl_->self;
    if (!self) return;
    const uint64_t now = impl_->now();
    const uint64_t stamp = monotonic_us();
    std::lock_guard lock(self->mu);
    auto& heap = self->heap;
    while (!heap.empty() && heap.front().deliver_at <= now) {
        try {
            out_events.reserve(out_events.size() + 1);
        } catch (...) {
            return; // keep the event queued; caller can retry
        }
        std::pop_heap(heap.begin(), heap.end(), Mailbox::Later{});
        NetEvent ev = std::move(heap.back().event);
        heap.pop_back();
        ev.timestamp_us = stamp;
        if (ev.type == NetEventType::PacketReceived) {
            impl_->packets_received.fetch_add(1, std::memory_order_relaxed);
            impl_->payload_received.fetch_add(ev.payload.size(), std::memory_order_relaxed);
            impl_->bytes_received.fetch_add(ev.payload.size() + kSimulatedHeaderBytes, std::memory_order_relaxed);
        }
        out_events.push_back(std::move(ev)); // capacity reserved: cannot throw
    }
}

PeerId LoopbackTransport::local_peer_id() const noexcept { return impl_->local_id.load(std::memory_order_acquire); }
bool LoopbackTransport::is_host() const noexcept { return impl_->host_flag.load(std::memory_order_acquire); }

TransportStats LoopbackTransport::stats() const noexcept {
    TransportStats s;
    s.packets_sent = impl_->packets_sent.load(std::memory_order_relaxed);
    s.packets_received = impl_->packets_received.load(std::memory_order_relaxed);
    s.bytes_sent = impl_->bytes_sent.load(std::memory_order_relaxed);
    s.bytes_received = impl_->bytes_received.load(std::memory_order_relaxed);
    s.payload_bytes_sent = impl_->payload_sent.load(std::memory_order_relaxed);
    s.payload_bytes_received = impl_->payload_received.load(std::memory_order_relaxed);
    s.packets_dropped_simulated = impl_->dropped.load(std::memory_order_relaxed);
    s.retransmissions_simulated = impl_->retransmits.load(std::memory_order_relaxed);
    s.send_failures = impl_->send_failures.load(std::memory_order_relaxed);
    // Expected RTT of the configured link (2 x mean one-way delay).
    s.rtt_ms = impl_->expected_rtt_ms.load(std::memory_order_relaxed);
    return s;
}

void LoopbackTransport::set_link_profile(const LinkProfile& profile) noexcept { impl_->apply_profile(profile); }
LinkProfile LoopbackTransport::link_profile() const noexcept { return impl_->profile; }
uint16_t LoopbackTransport::bound_port() const noexcept { return impl_->hosting ? impl_->port : 0; }

std::size_t LoopbackTransport::pending_inbound() const noexcept {
    const MailboxPtr& self = impl_->self;
    if (!self) return 0;
    std::lock_guard lock(self->mu);
    return self->heap.size();
}

} // namespace vespera::net

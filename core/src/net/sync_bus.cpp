#include "vespera/net/sync_bus.hpp"

#include <algorithm>
#include <utility>

namespace vespera::net {
namespace {

void put_u32(std::byte* p, uint32_t v) noexcept {
    p[0] = static_cast<std::byte>(v & 0xFF);
    p[1] = static_cast<std::byte>((v >> 8) & 0xFF);
    p[2] = static_cast<std::byte>((v >> 16) & 0xFF);
    p[3] = static_cast<std::byte>((v >> 24) & 0xFF);
}

uint32_t get_u32(const std::byte* p) noexcept {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) | (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

bool is_control(SyncMsgType t) noexcept { return t != SyncMsgType::StateUpdate; }

} // namespace

// ---------------------------------------------------------------------------
// Codec
// ---------------------------------------------------------------------------
Result<void> encode_sync_frame(SyncMsgType type, uint32_t epoch, uint32_t key, std::span<const std::byte> payload,
                               std::vector<std::byte>& out) {
    if (payload.size() > kMaxPayloadBytes - kSyncHeaderBytes) {
        return make_error(ErrorCode::InvalidArgument, "sync payload too large");
    }
    try {
        const std::size_t at = out.size();
        out.resize(at + kSyncHeaderBytes + payload.size());
        std::byte* p = out.data() + at;
        p[0] = static_cast<std::byte>(type);
        put_u32(p + 1, epoch);
        put_u32(p + 5, key);
        put_u32(p + 9, static_cast<uint32_t>(payload.size()));
        if (!payload.empty()) std::copy(payload.begin(), payload.end(), p + kSyncHeaderBytes);
        return ok();
    } catch (...) {
        return make_error(ErrorCode::InternalError, "out of memory encoding sync frame");
    }
}

Result<SyncFrame> decode_sync_frame(std::span<const std::byte> datagram) noexcept {
    try {
        if (datagram.size() < kSyncHeaderBytes) return make_error(ErrorCode::OutOfBounds, "sync frame too short");
        const auto raw_type = static_cast<uint8_t>(datagram[0]);
        if (raw_type < 1 || raw_type > 5) return make_error(ErrorCode::InvalidArgument, "unknown sync message type");
        SyncFrame f;
        f.type = static_cast<SyncMsgType>(raw_type);
        f.epoch = get_u32(datagram.data() + 1);
        f.key = get_u32(datagram.data() + 5);
        const uint32_t len = get_u32(datagram.data() + 9);
        if (len != datagram.size() - kSyncHeaderBytes) {
            return make_error(ErrorCode::OutOfBounds, "sync frame PayloadLen mismatch");
        }
        f.payload = datagram.subspan(kSyncHeaderBytes);
        return f;
    } catch (...) {
        return Error{ErrorCode::InternalError, {}};
    }
}

std::string_view to_string(SceneSyncState state) noexcept {
    switch (state) {
    case SceneSyncState::InWorld: return "InWorld";
    case SceneSyncState::Transitioning: return "Transitioning";
    case SceneSyncState::WaitingForPeers: return "WaitingForPeers";
    }
    return "Unknown";
}

// ---------------------------------------------------------------------------
// StateSyncBus
// ---------------------------------------------------------------------------
StateSyncBus::StateSyncBus(NetBridge& bridge, StateSyncConfig config, Logger* logger)
    : bridge_(bridge), config_(std::move(config)), logger_(logger), convergence_(config_.latency_sample_capacity) {
    events_.reserve(256);
    scratch_.reserve(256);
}

StateSyncBus::~StateSyncBus() = default;

uint64_t StateSyncBus::now() const noexcept {
    if (config_.clock) {
        try {
            return config_.clock();
        } catch (...) {
        }
    }
    return monotonic_us();
}

bool StateSyncBus::is_host() const noexcept { return bridge_.transport().is_host(); }

void StateSyncBus::register_property(PropertyKey key, StateApplyCallback on_remote_update) {
    properties_[key] = std::move(on_remote_update);
}

bool StateSyncBus::unregister_property(PropertyKey key) noexcept { return properties_.erase(key) > 0; }

StateSyncBus::ListenerId StateSyncBus::add_scene_listener(SceneChangeCallback cb) {
    const ListenerId id = next_listener_++;
    listeners_.emplace_back(id, std::move(cb));
    return id;
}

bool StateSyncBus::remove_scene_listener(ListenerId id) noexcept {
    const auto it = std::find_if(listeners_.begin(), listeners_.end(), [&](const auto& p) { return p.first == id; });
    if (it == listeners_.end()) return false;
    listeners_.erase(it);
    return true;
}

Result<void> StateSyncBus::publish_local_state(PropertyKey key, std::span<const std::byte> data, SendFlags flags) {
    scratch_.clear();
    if (auto r = encode_sync_frame(SyncMsgType::StateUpdate, epoch_, key, data, scratch_); !r) return r;
    const std::span<const std::byte> frame(scratch_.data(), scratch_.size());
    Result<void> r = (is_host() || host_peer_ == kInvalidPeerId)
                         ? bridge_.enqueue_broadcast(kSyncStateChannel, frame, flags)
                         : bridge_.enqueue_send(host_peer_, kSyncStateChannel, frame, flags);
    if (r) {
        auto& c = metrics_.by_type[static_cast<std::size_t>(SyncMsgType::StateUpdate)];
        ++c.sent;
        c.bytes_sent += frame.size();
    }
    return r;
}

Result<void> StateSyncBus::send_control(SyncMsgType type, uint32_t key, PeerId to, bool to_all) {
    // Client begin requests carry epoch 0.
    const uint32_t epoch = (type == SyncMsgType::SceneBegin && !is_host()) ? 0 : epoch_;
    scratch_.clear();
    if (auto r = encode_sync_frame(type, epoch, key, {}, scratch_); !r) return r;
    const std::span<const std::byte> frame(scratch_.data(), scratch_.size());
    Result<void> r = to_all ? bridge_.enqueue_broadcast(kSyncControlChannel, frame, SendFlags::Reliable)
                            : bridge_.enqueue_send(to, kSyncControlChannel, frame, SendFlags::Reliable);
    if (r) {
        auto& c = metrics_.by_type[static_cast<std::size_t>(type)];
        c.sent += to_all ? std::max<std::size_t>(peers_.size(), 1) : 1;
        c.bytes_sent += frame.size() * (to_all ? std::max<std::size_t>(peers_.size(), 1) : 1);
    } else if (logger_) {
        logger_->warn("sync: failed to send control frame: {}", r.error().message);
    }
    return r;
}

void StateSyncBus::notify(const SceneChangeEvent& ev) {
    // Copy ids first: a listener may remove itself (or others) while running.
    std::vector<ListenerId> ids;
    ids.reserve(listeners_.size());
    for (const auto& [id, cb] : listeners_) ids.push_back(id);
    for (ListenerId id : ids) {
        const auto it = std::find_if(listeners_.begin(), listeners_.end(), [&](const auto& p) { return p.first == id; });
        if (it == listeners_.end() || !it->second) continue;
        const SceneChangeCallback cb = it->second; // keep alive if the listener unregisters itself
        try {
            cb(ev);
        } catch (...) {
            if (logger_) logger_->error("sync: scene listener threw");
        }
    }
}

void StateSyncBus::enter_transition(uint32_t epoch, uint32_t scene_id) {
    epoch_ = epoch;
    target_scene_ = scene_id;
    state_ = SceneSyncState::Transitioning;
    transition_started_us_ = now();
    local_loaded_ = false;
    ready_.clear();
    waiting_.clear();
    if (is_host()) waiting_ = peers_;
    ++metrics_.transitions_started;
    // Listeners are notified by the caller, AFTER SceneBegin went out: a
    // listener may mark the scene loaded synchronously, and a Commit must
    // never overtake its Begin.
}

void StateSyncBus::finish(SceneChangeEvent::Kind kind, std::string_view reason) {
    const uint64_t duration = now() - transition_started_us_;
    state_ = SceneSyncState::InWorld;
    waiting_.clear();
    ready_.clear();
    local_loaded_ = false;
    if (kind == SceneChangeEvent::Kind::Committed) {
        current_scene_ = target_scene_;
        ++metrics_.transitions_committed;
        convergence_.record_us(duration);
    } else {
        ++metrics_.transitions_aborted;
    }
    if (logger_) {
        logger_->info("sync: transition epoch {} scene {} {} after {} us{}{}", epoch_, target_scene_,
                      kind == SceneChangeEvent::Kind::Committed ? "committed" : "aborted", duration,
                      reason.empty() ? "" : " - ", reason);
    }
    notify(SceneChangeEvent{kind, epoch_, target_scene_, duration, reason});
}

Result<void> StateSyncBus::begin_scene_transition(uint32_t target_scene_id) {
    if (state_ != SceneSyncState::InWorld) {
        return make_error(ErrorCode::InvalidArgument, "a scene transition is already in progress");
    }
    if (!is_host()) {
        if (host_peer_ == kInvalidPeerId) return make_error(ErrorCode::NetPeerNotFound, "not connected to a host");
        return send_control(SyncMsgType::SceneBegin, target_scene_id, host_peer_, false); // request
    }
    enter_transition(epoch_ + 1, target_scene_id);
    if (!peers_.empty()) {
        if (auto r = send_control(SyncMsgType::SceneBegin, target_scene_id, kInvalidPeerId, true); !r) {
            finish(SceneChangeEvent::Kind::Aborted, "send_failed");
            return r;
        }
    }
    const uint32_t epoch = epoch_;
    notify(SceneChangeEvent{SceneChangeEvent::Kind::Begin, epoch, target_scene_id, 0, {}});
    return ok();
}

Result<void> StateSyncBus::mark_local_scene_loaded(uint32_t loaded_scene_id) {
    if (state_ != SceneSyncState::Transitioning) {
        return make_error(ErrorCode::InvalidArgument, "no scene transition is waiting for a local load");
    }
    if (loaded_scene_id != target_scene_) {
        return make_error(ErrorCode::InvalidArgument, "loaded scene does not match the transition target");
    }
    local_loaded_ = true;
    state_ = SceneSyncState::WaitingForPeers;
    if (is_host()) {
        host_check_quorum();
        return ok();
    }
    return send_control(SyncMsgType::SceneReady, loaded_scene_id, host_peer_, false);
}

void StateSyncBus::host_check_quorum() {
    if (!is_host() || state_ == SceneSyncState::InWorld || !local_loaded_) return;
    for (PeerId p : waiting_) {
        if (!ready_.contains(p)) return;
    }
    if (!peers_.empty()) (void)send_control(SyncMsgType::SceneCommit, target_scene_, kInvalidPeerId, true);
    finish(SceneChangeEvent::Kind::Committed, {});
}

void StateSyncBus::on_peer_connected(PeerId peer) {
    peers_.insert(peer);
    if (!is_host() && host_peer_ == kInvalidPeerId) host_peer_ = peer;
}

void StateSyncBus::on_peer_disconnected(PeerId peer) {
    peers_.erase(peer);
    if (state_ == SceneSyncState::InWorld) {
        if (peer == host_peer_) host_peer_ = kInvalidPeerId;
        return;
    }
    if (is_host()) {
        if (waiting_.erase(peer) > 0) {
            ready_.erase(peer);
            ++metrics_.peers_lost_during_transition;
            host_check_quorum(); // re-evaluate with the remaining peers
        }
    } else if (peer == host_peer_) {
        host_peer_ = kInvalidPeerId;
        ++metrics_.peers_lost_during_transition;
        finish(SceneChangeEvent::Kind::Aborted, "host_lost");
    }
}

void StateSyncBus::handle_frame(PeerId from, const SyncFrame& f, std::size_t wire_bytes) {
    auto& c = metrics_.by_type[static_cast<std::size_t>(f.type)];
    ++c.received;
    c.bytes_received += wire_bytes;

    if (f.type == SyncMsgType::StateUpdate) {
        const auto it = properties_.find(f.key);
        if (it == properties_.end() || !it->second) {
            ++metrics_.unknown_property_dropped;
            return;
        }
        const StateApplyCallback cb = it->second; // callback may unregister itself
        try {
            cb(from, f.key, f.payload);
        } catch (...) {
            if (logger_) logger_->error("sync: property callback {:#x} threw", f.key);
        }
        return;
    }

    const bool host = is_host();
    switch (f.type) {
    case SyncMsgType::SceneBegin:
        if (host) {
            // Client request (epoch 0): start a transition if idle.
            if (f.epoch != 0) {
                count_stale();
            } else if (state_ == SceneSyncState::InWorld) {
                (void)begin_scene_transition(f.key);
            }
            return;
        }
        if (from != host_peer_ || f.epoch <= epoch_) {
            count_stale();
            return;
        }
        if (state_ != SceneSyncState::InWorld) finish(SceneChangeEvent::Kind::Aborted, "superseded");
        enter_transition(f.epoch, f.key);
        notify(SceneChangeEvent{SceneChangeEvent::Kind::Begin, f.epoch, f.key, 0, {}});
        return;

    case SyncMsgType::SceneReady:
        if (!host || f.epoch != epoch_ || state_ == SceneSyncState::InWorld || f.key != target_scene_ ||
            !waiting_.contains(from)) {
            count_stale();
            return;
        }
        ready_.insert(from);
        host_check_quorum();
        return;

    case SyncMsgType::SceneCommit:
    case SyncMsgType::SceneAbort:
        if (host || from != host_peer_ || f.epoch != epoch_ || state_ == SceneSyncState::InWorld) {
            count_stale();
            return;
        }
        if (f.type == SyncMsgType::SceneCommit) {
            finish(SceneChangeEvent::Kind::Committed, {});
        } else {
            finish(SceneChangeEvent::Kind::Aborted, "host_abort");
        }
        return;

    case SyncMsgType::StateUpdate: return; // handled above
    }
}

void StateSyncBus::handle_event(NetEvent& ev) {
    switch (ev.type) {
    case NetEventType::PeerConnected: on_peer_connected(ev.peer); break;
    case NetEventType::PeerDisconnected: on_peer_disconnected(ev.peer); break;
    case NetEventType::PacketReceived:
        if (ev.channel == kSyncControlChannel || ev.channel == kSyncStateChannel) {
            const auto frame = decode_sync_frame(ev.payload);
            if (!frame || (ev.channel == kSyncControlChannel) != is_control(frame->type)) {
                ++metrics_.malformed_dropped;
                break;
            }
            handle_frame(ev.peer, *frame, ev.payload.size());
            return;
        }
        break;
    default: break;
    }
    if (raw_callback_) {
        try {
            raw_callback_(ev);
        } catch (...) {
            if (logger_) logger_->error("sync: raw event callback threw");
        }
    }
}

void StateSyncBus::check_timeouts() {
    if (state_ == SceneSyncState::InWorld || config_.transition_timeout_ms == 0) return;
    const uint64_t elapsed = now() - transition_started_us_;
    const uint64_t limit = uint64_t{config_.transition_timeout_ms} * 1000;
    if (is_host()) {
        if (elapsed > limit) {
            if (!peers_.empty()) (void)send_control(SyncMsgType::SceneAbort, target_scene_, kInvalidPeerId, true);
            finish(SceneChangeEvent::Kind::Aborted, "timeout");
        }
    } else if (elapsed > 2 * limit) {
        finish(SceneChangeEvent::Kind::Aborted, "timeout");
    }
}

void StateSyncBus::tick_game_thread() {
    if (bridge_.sync_mode()) (void)bridge_.pump_sync();
    events_.clear();
    bridge_.drain_events(events_);
    for (NetEvent& ev : events_) handle_event(ev);
    check_timeouts();
    if (bridge_.sync_mode()) (void)bridge_.pump_sync(); // flush what this tick queued
}

SyncBusMetrics StateSyncBus::metrics() const noexcept {
    SyncBusMetrics m = metrics_;
    m.barrier_convergence = convergence_.summarize();
    return m;
}

} // namespace vespera::net

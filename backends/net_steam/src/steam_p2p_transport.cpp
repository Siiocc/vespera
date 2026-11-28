#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include "vespera/net/steam_p2p_transport.hpp"

#include <steam/isteamnetworkingmessages.h>
#include <steam/steam_api.h>

#include <algorithm>
#include <atomic>
#include <charconv>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <system_error>
#include <unordered_set>
#include <utility>
#include <vector>

namespace vespera::net {
namespace {

constexpr int kReceiveBatch = 64;
constexpr uint64_t kRttRefreshUs = 500'000;

Error steam_error(ErrorCode code, std::string msg) { return make_error(code, std::move(msg)); }

// SteamAPI_Init/Shutdown reference count (process-wide by necessity, like ENet).
struct SteamApiState {
    std::mutex mu;
    int refs{0};
};
SteamApiState& steam_api_state() noexcept {
    static SteamApiState state;
    return state;
}

bool acquire_steam_api() noexcept {
    auto& st = steam_api_state();
    std::lock_guard lock(st.mu);
    if (st.refs == 0 && !SteamAPI_Init()) return false;
    ++st.refs;
    return true;
}

void release_steam_api() noexcept {
    auto& st = steam_api_state();
    std::lock_guard lock(st.mu);
    if (st.refs > 0 && --st.refs == 0) SteamAPI_Shutdown();
}

int to_steam_flags(SendFlags flags) noexcept {
    int f = k_nSteamNetworkingSend_AutoRestartBrokenSession;
    switch (flags) {
    case SendFlags::Reliable: f |= k_nSteamNetworkingSend_Reliable; break;
    case SendFlags::Unreliable: f |= k_nSteamNetworkingSend_Unreliable; break;
    case SendFlags::UnreliableNoDelay: f |= k_nSteamNetworkingSend_UnreliableNoDelay; break;
    }
    return f;
}

bool parse_lobby(std::string_view text, uint64_t& id) noexcept {
    if (text.starts_with("lobby:")) text.remove_prefix(6);
    const auto [ptr, ec] = std::from_chars(text.data(), text.data() + text.size(), id);
    return !text.empty() && ec == std::errc{} && ptr == text.data() + text.size() && id != 0;
}

SteamNetworkingIdentity identity_of(PeerId peer) noexcept {
    SteamNetworkingIdentity identity;
    identity.Clear();
    identity.SetSteamID64(peer);
    return identity;
}

} // namespace

// Steam callback holder: constructed only after SteamAPI is available, so the
// STEAM_CALLBACK registrations happen against an initialised client.
class SteamCallbacks {
public:
    explicit SteamCallbacks(SteamP2PTransport::Impl& owner) : owner_(owner) {}

    void watch_lobby_created(SteamAPICall_t call) { lobby_created_.Set(call, this, &SteamCallbacks::on_lobby_created); }
    void watch_lobby_enter(SteamAPICall_t call) { lobby_enter_.Set(call, this, &SteamCallbacks::on_lobby_enter); }

private:
    STEAM_CALLBACK(SteamCallbacks, on_chat_update, LobbyChatUpdate_t);
    STEAM_CALLBACK(SteamCallbacks, on_session_request, SteamNetworkingMessagesSessionRequest_t);
    STEAM_CALLBACK(SteamCallbacks, on_session_failed, SteamNetworkingMessagesSessionFailed_t);
    void on_lobby_created(LobbyCreated_t* result, bool io_failure);
    void on_lobby_enter(LobbyEnter_t* result, bool io_failure);

    SteamP2PTransport::Impl& owner_;
    CCallResult<SteamCallbacks, LobbyCreated_t> lobby_created_;
    CCallResult<SteamCallbacks, LobbyEnter_t> lobby_enter_;
};

struct SteamP2PTransport::Impl {
    Logger* logger{nullptr};
    TransportConfig client_config;
    TransportConfig cfg;
    bool api_owned{false};
    bool running{false};
    std::unique_ptr<SteamCallbacks> callbacks;
    std::unordered_set<PeerId> peers;
    std::vector<NetEvent> pending; // produced by callbacks during RunCallbacks
    uint64_t last_rtt_refresh{0};

    std::atomic<bool> hosting{false};
    std::atomic<uint64_t> lobby{0};
    std::atomic<PeerId> local_id{kInvalidPeerId};
    std::atomic<uint64_t> packets_sent{0}, packets_received{0}, payload_sent{0}, payload_received{0},
        send_failures{0};
    std::atomic<double> rtt_ms{0.0};

    void emit(NetEventType type, PeerId peer, uint64_t lobby_id = 0) noexcept {
        try {
            NetEvent ev;
            ev.type = type;
            ev.peer = peer;
            ev.lobby_id = lobby_id;
            ev.timestamp_us = monotonic_us();
            pending.push_back(std::move(ev));
        } catch (...) {
            if (logger) logger->error("steam: out of memory queueing event");
        }
    }

    void add_peer(PeerId id) noexcept {
        if (id == kInvalidPeerId || id == local_id.load(std::memory_order_relaxed)) return;
        try {
            if (peers.insert(id).second) emit(NetEventType::PeerConnected, id);
        } catch (...) {
        }
    }

    void remove_peer(PeerId id) noexcept {
        if (peers.erase(id) == 0) return;
        if (SteamNetworkingMessages() != nullptr) {
            SteamNetworkingMessages()->CloseSessionWithUser(identity_of(id));
        }
        emit(NetEventType::PeerDisconnected, id);
    }

    bool is_lobby_member(PeerId id) const noexcept {
        const uint64_t l = lobby.load(std::memory_order_relaxed);
        if (l == 0 || SteamMatchmaking() == nullptr) return false;
        const CSteamID lobby_id(l);
        const int n = SteamMatchmaking()->GetNumLobbyMembers(lobby_id);
        for (int i = 0; i < n; ++i) {
            if (SteamMatchmaking()->GetLobbyMemberByIndex(lobby_id, i).ConvertToUint64() == id) return true;
        }
        return false;
    }

    Result<void> bring_up(const TransportConfig& config) {
        if (running) return steam_error(ErrorCode::InvalidArgument, "steam transport already running");
        if (config.channel_count == 0) return steam_error(ErrorCode::InvalidArgument, "channel_count must be >= 1");
        cfg = config;
        if (cfg.steam_write_appid_file) {
            if (auto r = SteamP2PTransport::ensure_steam_appid_file(cfg.steam_app_id); !r) return std::move(r).error();
        }
        if (cfg.steam_init_api) {
            if (!acquire_steam_api()) {
                return steam_error(ErrorCode::NetNotInitialized,
                                   "SteamAPI_Init failed (is Steam running and logged in? AppID " +
                                       std::to_string(cfg.steam_app_id) + ")");
            }
            api_owned = true;
        }
        if (SteamUser() == nullptr || SteamMatchmaking() == nullptr || SteamNetworkingMessages() == nullptr) {
            tear_down();
            return steam_error(ErrorCode::NetNotInitialized, "SteamAPI interfaces unavailable");
        }
        callbacks = std::make_unique<SteamCallbacks>(*this);
        local_id.store(SteamUser()->GetSteamID().ConvertToUint64(), std::memory_order_release);
        running = true;
        return ok();
    }

    void tear_down() noexcept {
        if (running) {
            const uint64_t l = lobby.load(std::memory_order_relaxed);
            if (SteamNetworkingMessages() != nullptr) {
                for (PeerId p : peers) SteamNetworkingMessages()->CloseSessionWithUser(identity_of(p));
            }
            if (l != 0 && SteamMatchmaking() != nullptr) SteamMatchmaking()->LeaveLobby(CSteamID(l));
        }
        callbacks.reset();
        peers.clear();
        pending.clear();
        running = false;
        hosting.store(false, std::memory_order_release);
        lobby.store(0, std::memory_order_relaxed);
        if (api_owned) {
            api_owned = false;
            release_steam_api();
        }
    }

    Result<void> validate(ChannelId channel, std::span<const std::byte> data) const {
        if (!running) return steam_error(ErrorCode::NetNotInitialized, "steam transport is not running");
        if (channel >= cfg.channel_count) {
            return steam_error(ErrorCode::InvalidArgument, "channel " + std::to_string(channel) + " out of range");
        }
        if (data.size() > kMaxPayloadBytes) return steam_error(ErrorCode::InvalidArgument, "payload too large");
        return ok();
    }

    bool send_one(PeerId peer, ChannelId channel, std::span<const std::byte> data, SendFlags flags) noexcept {
        const EResult r = SteamNetworkingMessages()->SendMessageToUser(
            identity_of(peer), data.data(), static_cast<uint32>(data.size()), to_steam_flags(flags), channel);
        if (r != k_EResultOK) {
            send_failures.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        packets_sent.fetch_add(1, std::memory_order_relaxed);
        payload_sent.fetch_add(data.size(), std::memory_order_relaxed);
        return true;
    }

    void refresh_rtt() noexcept {
        const uint64_t now = monotonic_us();
        if (now - last_rtt_refresh < kRttRefreshUs) return;
        last_rtt_refresh = now;
        double sum = 0.0;
        int n = 0;
        for (PeerId p : peers) {
            SteamNetConnectionRealTimeStatus_t status{};
            const auto state = SteamNetworkingMessages()->GetSessionConnectionInfo(identity_of(p), nullptr, &status);
            if (state == k_ESteamNetworkingConnectionState_Connected && status.m_nPing >= 0) {
                sum += status.m_nPing;
                ++n;
            }
        }
        rtt_ms.store(n ? sum / n : 0.0, std::memory_order_relaxed);
    }
};

// ---- callbacks ---------------------------------------------------------------
void SteamCallbacks::on_lobby_created(LobbyCreated_t* result, bool io_failure) {
    if (io_failure || result == nullptr || result->m_eResult != k_EResultOK) {
        if (owner_.logger) owner_.logger->error("steam: lobby creation failed");
        return;
    }
    owner_.lobby.store(result->m_ulSteamIDLobby, std::memory_order_release);
    SteamMatchmaking()->SetLobbyData(CSteamID(result->m_ulSteamIDLobby), "vespera", "1");
    if (owner_.logger) owner_.logger->info("steam: lobby {} created", result->m_ulSteamIDLobby);
    owner_.emit(NetEventType::LobbyCreated, owner_.local_id.load(std::memory_order_relaxed), result->m_ulSteamIDLobby);
}

void SteamCallbacks::on_lobby_enter(LobbyEnter_t* result, bool io_failure) {
    if (io_failure || result == nullptr || result->m_EChatRoomEnterResponse != k_EChatRoomEnterResponseSuccess) {
        if (owner_.logger) owner_.logger->error("steam: joining lobby failed");
        return;
    }
    owner_.lobby.store(result->m_ulSteamIDLobby, std::memory_order_release);
    const CSteamID lobby_id(result->m_ulSteamIDLobby);
    owner_.emit(NetEventType::LobbyJoined, SteamMatchmaking()->GetLobbyOwner(lobby_id).ConvertToUint64(),
                result->m_ulSteamIDLobby);
    const int n = SteamMatchmaking()->GetNumLobbyMembers(lobby_id);
    for (int i = 0; i < n; ++i) {
        owner_.add_peer(SteamMatchmaking()->GetLobbyMemberByIndex(lobby_id, i).ConvertToUint64());
    }
}

void SteamCallbacks::on_chat_update(LobbyChatUpdate_t* update) {
    if (update == nullptr || update->m_ulSteamIDLobby != owner_.lobby.load(std::memory_order_relaxed)) return;
    const uint32 change = update->m_rgfChatMemberStateChange;
    if (change & k_EChatMemberStateChangeEntered) {
        owner_.add_peer(update->m_ulSteamIDUserChanged);
    } else if (change & (k_EChatMemberStateChangeLeft | k_EChatMemberStateChangeDisconnected |
                         k_EChatMemberStateChangeKicked | k_EChatMemberStateChangeBanned)) {
        owner_.remove_peer(update->m_ulSteamIDUserChanged);
    }
}

void SteamCallbacks::on_session_request(SteamNetworkingMessagesSessionRequest_t* request) {
    if (request == nullptr) return;
    const PeerId from = request->m_identityRemote.GetSteamID64();
    if (owner_.peers.contains(from) || owner_.is_lobby_member(from)) {
        SteamNetworkingMessages()->AcceptSessionWithUser(request->m_identityRemote);
        owner_.add_peer(from);
    } else if (owner_.logger) {
        owner_.logger->warn("steam: rejected P2P session from non-member {}", from);
    }
}

void SteamCallbacks::on_session_failed(SteamNetworkingMessagesSessionFailed_t* failure) {
    if (failure == nullptr) return;
    owner_.remove_peer(failure->m_info.m_identityRemote.GetSteamID64());
}

// ---- transport -----------------------------------------------------------------
SteamP2PTransport::SteamP2PTransport(Logger* logger, TransportConfig client_config)
    : impl_(std::make_unique<Impl>()) {
    impl_->logger = logger;
    impl_->client_config = std::move(client_config);
}

SteamP2PTransport::~SteamP2PTransport() { shutdown(); }

Result<bool> SteamP2PTransport::ensure_steam_appid_file(uint32_t app_id) noexcept {
    try {
        const std::filesystem::path path = std::filesystem::current_path() / "steam_appid.txt";
        std::error_code ec;
        if (std::filesystem::exists(path, ec)) return false;
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        out << app_id;
        if (!out) return steam_error(ErrorCode::AccessDenied, "cannot write " + path.string());
        return true;
    } catch (const std::exception& e) {
        return steam_error(ErrorCode::InternalError, std::string("steam_appid.txt: ") + e.what());
    }
}

Result<void> SteamP2PTransport::start_host(const TransportConfig& cfg) {
    try {
        if (auto r = impl_->bring_up(cfg); !r) return r;
        const int max_members = static_cast<int>(std::clamp<uint32_t>(cfg.max_peers + 1, 2, 250));
        const SteamAPICall_t call = SteamMatchmaking()->CreateLobby(k_ELobbyTypeFriendsOnly, max_members);
        if (call == k_uAPICallInvalid) {
            impl_->tear_down();
            return steam_error(ErrorCode::NetSendFailed, "CreateLobby failed");
        }
        impl_->callbacks->watch_lobby_created(call);
        impl_->hosting.store(true, std::memory_order_release);
        return ok();
    } catch (...) {
        impl_->tear_down();
        return steam_error(ErrorCode::InternalError, "steam start_host failed");
    }
}

Result<void> SteamP2PTransport::connect(std::string_view lobby_text) {
    try {
        uint64_t lobby_id = 0;
        if (!parse_lobby(lobby_text, lobby_id)) {
            return steam_error(ErrorCode::InvalidArgument, "bad lobby id '" + std::string(lobby_text) + "'");
        }
        if (auto r = impl_->bring_up(impl_->client_config); !r) return r;
        const SteamAPICall_t call = SteamMatchmaking()->JoinLobby(CSteamID(lobby_id));
        if (call == k_uAPICallInvalid) {
            impl_->tear_down();
            return steam_error(ErrorCode::NotFound, "JoinLobby failed");
        }
        impl_->callbacks->watch_lobby_enter(call);
        impl_->hosting.store(false, std::memory_order_release);
        return ok();
    } catch (...) {
        impl_->tear_down();
        return steam_error(ErrorCode::InternalError, "steam connect failed");
    }
}

void SteamP2PTransport::shutdown() { impl_->tear_down(); }

Result<void> SteamP2PTransport::send(PeerId peer, ChannelId channel, std::span<const std::byte> data,
                                     SendFlags flags) {
    if (auto r = impl_->validate(channel, data); !r) {
        impl_->send_failures.fetch_add(1, std::memory_order_relaxed);
        return r;
    }
    if (!impl_->peers.contains(peer)) {
        impl_->send_failures.fetch_add(1, std::memory_order_relaxed);
        return steam_error(ErrorCode::NetPeerNotFound, "steam peer " + std::to_string(peer) + " not in lobby");
    }
    if (!impl_->send_one(peer, channel, data, flags)) {
        return steam_error(ErrorCode::NetSendFailed, "SendMessageToUser failed");
    }
    return ok();
}

Result<void> SteamP2PTransport::broadcast(ChannelId channel, std::span<const std::byte> data, SendFlags flags) {
    if (auto r = impl_->validate(channel, data); !r) {
        impl_->send_failures.fetch_add(1, std::memory_order_relaxed);
        return r;
    }
    bool all_ok = true;
    for (PeerId p : impl_->peers) all_ok = impl_->send_one(p, channel, data, flags) && all_ok;
    if (!all_ok) return steam_error(ErrorCode::NetSendFailed, "SendMessageToUser failed for at least one peer");
    return ok();
}

void SteamP2PTransport::poll(std::vector<NetEvent>& out_events) {
    Impl& im = *impl_;
    if (!im.running) return;
    if (im.api_owned) SteamAPI_RunCallbacks();
    try {
        for (NetEvent& ev : im.pending) out_events.push_back(std::move(ev));
    } catch (...) {
    }
    im.pending.clear();

    SteamNetworkingMessage_t* batch[kReceiveBatch];
    for (int channel = 0; channel < im.cfg.channel_count; ++channel) {
        for (;;) {
            const int n = SteamNetworkingMessages()->ReceiveMessagesOnChannel(channel, batch, kReceiveBatch);
            for (int i = 0; i < n; ++i) {
                SteamNetworkingMessage_t* msg = batch[i];
                try {
                    NetEvent ev;
                    ev.type = NetEventType::PacketReceived;
                    ev.peer = msg->m_identityPeer.GetSteamID64();
                    ev.channel = static_cast<ChannelId>(channel);
                    ev.timestamp_us = monotonic_us();
                    const auto* bytes = static_cast<const std::byte*>(msg->m_pData);
                    ev.payload.assign(bytes, bytes + msg->m_cbSize);
                    im.packets_received.fetch_add(1, std::memory_order_relaxed);
                    im.payload_received.fetch_add(static_cast<uint64_t>(msg->m_cbSize), std::memory_order_relaxed);
                    out_events.push_back(std::move(ev));
                } catch (...) {
                    if (im.logger) im.logger->error("steam: out of memory; message dropped");
                }
                msg->Release();
            }
            if (n < kReceiveBatch) break;
        }
    }
    im.refresh_rtt();
}

PeerId SteamP2PTransport::local_peer_id() const noexcept { return impl_->local_id.load(std::memory_order_acquire); }
bool SteamP2PTransport::is_host() const noexcept { return impl_->hosting.load(std::memory_order_acquire); }
uint64_t SteamP2PTransport::lobby_id() const noexcept { return impl_->lobby.load(std::memory_order_acquire); }

TransportStats SteamP2PTransport::stats() const noexcept {
    TransportStats s;
    s.packets_sent = impl_->packets_sent.load(std::memory_order_relaxed);
    s.packets_received = impl_->packets_received.load(std::memory_order_relaxed);
    s.payload_bytes_sent = impl_->payload_sent.load(std::memory_order_relaxed);
    s.payload_bytes_received = impl_->payload_received.load(std::memory_order_relaxed);
    s.bytes_sent = s.payload_bytes_sent;
    s.bytes_received = s.payload_bytes_received;
    s.send_failures = impl_->send_failures.load(std::memory_order_relaxed);
    s.rtt_ms = impl_->rtt_ms.load(std::memory_order_relaxed);
    return s;
}

} // namespace vespera::net

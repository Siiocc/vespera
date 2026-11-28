// dummy_coop.dll - native co-op adapter for examples/dummy_game (M4).
// Equivalent to dummy_coop.lua; both:
//   * locate the game's anchor by signature (no hard-coded addresses) and
//     build two 3-level PointerChains to local_player / remote_player;
//   * watch local_player (MemoryWatcher) and publish it on the StateSyncBus
//     on every change, plus a keep-alive every 15 frames;
//   * write the peer's PlayerState into remote_player;
//   * scene sync: a local scene change starts (host) or requests (client) a
//     barrier transition; on SceneBegin the target scene is written into
//     local_player.scene_id (the game then "loads" it) and the node reports
//     mark_local_scene_loaded();
//   * on_detach() removes the property, scene listener and watch.

#include "vespera/memory/pointer_chain.hpp"
#include "vespera/memory/scanner.hpp"
#include "vespera/script/game_adapter.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>

namespace {

using namespace vespera;

// Layout knowledge of dummy_game (offsets, not addresses).
constexpr const char* kModule = "dummy_game.exe";
constexpr const char* kAnchorSignature = "56 53 50 2D 44 55 4D 4D 59 2D 41 4E 43 48 A5 5A";
constexpr std::ptrdiff_t kAnchorWorld = 0x10;
constexpr std::ptrdiff_t kWorldScene = 0x18;
constexpr std::ptrdiff_t kSceneSlots = 0x10;
constexpr std::ptrdiff_t kSlotsLocal = 0x08;
constexpr std::ptrdiff_t kSlotsRemote = 0x1C;
constexpr std::ptrdiff_t kPlayerScene = 0x0C;
constexpr uint32_t kKeepAliveFrames = 15;
constexpr uint32_t kStateKey = net::fnv1a_32("dummy.player_state");

struct PlayerState {
    float x, y, z;
    uint32_t scene_id;
    uint32_t seq;
};
static_assert(sizeof(PlayerState) == 20);

class DummyCoopAdapter final : public script::IGameAdapter {
public:
    std::string_view name() const noexcept override { return "dummy_coop (C++)"; }

    Result<void> on_attach(script::AdapterContext& ctx) override {
        if (ctx.watcher == nullptr) return make_error(ErrorCode::InvalidArgument, "dummy_coop needs a MemoryWatcher");
        ctx_ = &ctx;
        auto pattern = memory::Pattern::compile(kAnchorSignature);
        if (!pattern) return pattern.error();
        auto anchor = memory::PatternScanner(ctx.memory).scan_module_first(kModule, *pattern);
        if (!anchor) return make_error(anchor.code(), "anchor signature not found: " + anchor.error().message);
        const memory::Address base = *anchor + kAnchorWorld;
        local_.emplace(base, std::vector<std::ptrdiff_t>{kWorldScene, kSceneSlots, kSlotsLocal});
        remote_.emplace(base, std::vector<std::ptrdiff_t>{kWorldScene, kSceneSlots, kSlotsRemote});
        if (auto r = local_->resolve(ctx.memory); !r) return r.error();

        ctx.sync_bus.register_property(kStateKey, [this](net::PeerId, uint32_t, std::span<const std::byte> data) {
            if (data.size() != sizeof(PlayerState)) return;
            if (auto addr = remote_->resolve(ctx_->memory)) (void)ctx_->memory.write_bytes(*addr, data);
        });
        listener_ = ctx.sync_bus.add_scene_listener([this](const net::SceneChangeEvent& ev) { on_scene(ev); });
        watch_ = ctx.watcher->add_watch(*local_, sizeof(PlayerState),
                                        [this](memory::WatchId, std::span<const std::byte> old_bytes,
                                               std::span<const std::byte> new_bytes) {
                                            on_local_change(old_bytes, new_bytes);
                                        });
        if (watch_ == memory::kInvalidWatchId) return make_error(ErrorCode::InternalError, "add_watch failed");
        log("dummy_coop (C++) attached: anchor {:#x}", *anchor);
        return ok();
    }

    void on_game_tick(const hook::FrameContext&) override {
        if (++frames_ % kKeepAliveFrames != 0) return;
        if (auto state = read_local()) publish(*state);
    }

    void on_detach() override {
        if (ctx_ == nullptr) return;
        if (watch_ != memory::kInvalidWatchId) ctx_->watcher->remove_watch(watch_);
        if (listener_ != 0) ctx_->sync_bus.remove_scene_listener(listener_);
        ctx_->sync_bus.unregister_property(kStateKey);
        watch_ = memory::kInvalidWatchId;
        listener_ = 0;
        log("dummy_coop (C++) detached after {} frames", frames_);
        ctx_ = nullptr;
    }

private:
    template <typename... Args>
    void log(spdlog::format_string_t<Args...> fmt, Args&&... args) {
        if (ctx_ && ctx_->logger) ctx_->logger->info(fmt, std::forward<Args>(args)...);
    }

    std::optional<PlayerState> read_local() const {
        auto addr = local_->resolve(ctx_->memory);
        if (!addr) return std::nullopt;
        auto state = ctx_->memory.read<PlayerState>(*addr);
        if (!state) return std::nullopt;
        return *state;
    }

    void publish(const PlayerState& s) {
        (void)ctx_->sync_bus.publish_local_state(kStateKey, std::as_bytes(std::span<const PlayerState, 1>(&s, 1)));
    }

    void on_local_change(std::span<const std::byte> old_bytes, std::span<const std::byte> new_bytes) {
        PlayerState before{}, now{};
        std::memcpy(&before, old_bytes.data(), sizeof(before));
        std::memcpy(&now, new_bytes.data(), sizeof(now));
        publish(now);
        if (now.scene_id == before.scene_id) return;
        net::StateSyncBus& bus = ctx_->sync_bus;
        const bool in_progress = bus.scene_state() != net::SceneSyncState::InWorld && bus.target_scene() == now.scene_id;
        if (in_progress || bus.current_scene() == now.scene_id) return; // caused by the barrier itself
        if (auto r = bus.begin_scene_transition(now.scene_id); !r) {
            log("dummy_coop: begin_scene_transition({}) failed: {}", now.scene_id, r.error().message);
        } else {
            log("dummy_coop: local scene {} -> {}, transition requested", before.scene_id, now.scene_id);
        }
    }

    void on_scene(const net::SceneChangeEvent& ev) {
        if (ev.kind != net::SceneChangeEvent::Kind::Begin) {
            log("dummy_coop: scene {} epoch {} {}", ev.scene_id, ev.epoch,
                ev.kind == net::SceneChangeEvent::Kind::Committed ? "committed" : "aborted");
            return;
        }
        if (auto addr = local_->resolve(ctx_->memory)) {
            auto current = ctx_->memory.read<uint32_t>(*addr + kPlayerScene);
            if (current && *current != ev.scene_id) (void)ctx_->memory.write<uint32_t>(*addr + kPlayerScene, ev.scene_id);
        }
        (void)ctx_->sync_bus.mark_local_scene_loaded(ev.scene_id);
        log("dummy_coop: scene begin epoch {} -> scene {}, marked loaded", ev.epoch, ev.scene_id);
    }

    script::AdapterContext* ctx_{nullptr};
    std::optional<memory::PointerChain> local_;
    std::optional<memory::PointerChain> remote_;
    memory::WatchId watch_{memory::kInvalidWatchId};
    net::StateSyncBus::ListenerId listener_{0};
    uint64_t frames_{0};
};

} // namespace

VESPERA_EXPORT_ADAPTER(DummyCoopAdapter)

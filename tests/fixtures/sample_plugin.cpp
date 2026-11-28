// Sample IGameAdapter plugin DLL (M3 fixture, also the native adapter of
// script_sync_bench). Build variants:
//   VESPERA_SAMPLE_VERSION=<n>   reported in name() and SampleHostBlock::version
//   VESPERA_SAMPLE_BAD_ABI       exports a wrong ABI version (loader must refuse it)
//
// Per tick: resolve a 4-offset pointer chain, read the int32 it points to,
// optionally poll the MemoryWatcher, publish the value on the StateSyncBus.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "sample_host_block.hpp"

#include "vespera/memory/pointer_chain.hpp"
#include "vespera/script/game_adapter.hpp"

#include <cstring>
#include <optional>
#include <string>
#include <vector>

#ifndef VESPERA_SAMPLE_VERSION
#define VESPERA_SAMPLE_VERSION 1
#endif

namespace {

using namespace vespera;

class SampleAdapter final : public script::IGameAdapter {
public:
    SampleAdapter() : name_("sample_plugin v" + std::to_string(VESPERA_SAMPLE_VERSION)) {}

    std::string_view name() const noexcept override { return name_; }

    Result<void> on_attach(script::AdapterContext& ctx) override {
        ctx_ = &ctx;
        const auto get = reinterpret_cast<SampleHostBlockFn>(
            ::GetProcAddress(::GetModuleHandleW(nullptr), kSampleHostBlockExport));
        if (get == nullptr) return make_error(ErrorCode::NotFound, "host does not export vespera_sample_host_block");
        block_ = get();
        if (block_ == nullptr) return make_error(ErrorCode::NullPointerDereference, "host block is null");
        block_->version = VESPERA_SAMPLE_VERSION;
        ++block_->attach_count;

        std::vector<std::ptrdiff_t> offs(block_->offsets, block_->offsets + block_->offset_count);
        chain_.emplace(static_cast<memory::Address>(block_->chain_base), std::move(offs));

        SampleHostBlock* b = block_;
        if (b->remote_key != 0) {
            ctx.sync_bus.register_property(b->remote_key, [b](net::PeerId, uint32_t, std::span<const std::byte> d) {
                if (d.size() >= sizeof(int32_t)) std::memcpy(&b->remote_value, d.data(), sizeof(int32_t));
                ++b->remote_updates;
            });
        }
        if (ctx.watcher != nullptr && b->chain_base != 0) {
            watch_ = ctx.watcher->add_watch(*chain_, sizeof(int32_t),
                                            [b](memory::WatchId, std::span<const std::byte>,
                                                std::span<const std::byte>) { ++b->watch_hits; });
        }
        if (ctx.logger) ctx.logger->info("{} attached", name_);
        return ok();
    }

    void on_game_tick(const hook::FrameContext&) override {
        if (block_ == nullptr || ctx_ == nullptr) return;
        ++block_->ticks;
        if (block_->chain_base != 0) {
            const auto addr = chain_->resolve(ctx_->memory);
            if (!addr) {
                ++block_->resolve_failures;
            } else if (const auto value = ctx_->memory.read<int32_t>(*addr)) {
                block_->last_value = *value;
            }
        }
        if (block_->poll_watcher != 0 && ctx_->watcher != nullptr) ctx_->watcher->poll();
        if (block_->publish_key != 0) {
            int32_t v = block_->last_value;
            std::byte bytes[sizeof(v)];
            std::memcpy(bytes, &v, sizeof(v));
            (void)ctx_->sync_bus.publish_local_state(block_->publish_key, bytes);
        }
    }

    void on_detach() override {
        // Everything registered must go before the DLL is unmapped.
        if (ctx_ != nullptr && block_ != nullptr) {
            if (block_->remote_key != 0) ctx_->sync_bus.unregister_property(block_->remote_key);
            if (watch_ != memory::kInvalidWatchId && ctx_->watcher != nullptr) ctx_->watcher->remove_watch(watch_);
            ++block_->detach_count;
        }
        watch_ = memory::kInvalidWatchId;
        ctx_ = nullptr;
    }

private:
    std::string name_;
    script::AdapterContext* ctx_{nullptr};
    SampleHostBlock* block_{nullptr};
    std::optional<memory::PointerChain> chain_;
    memory::WatchId watch_{memory::kInvalidWatchId};
};

} // namespace

#if defined(VESPERA_SAMPLE_BAD_ABI)
extern "C" __declspec(dllexport) uint32_t vespera_adapter_abi_version() {
    return vespera::script::kGameAdapterAbiVersion + 100;
}
extern "C" __declspec(dllexport) vespera::script::IGameAdapter* vespera_create_adapter() {
    return new SampleAdapter();
}
extern "C" __declspec(dllexport) void vespera_destroy_adapter(vespera::script::IGameAdapter* a) { delete a; }
#else
VESPERA_EXPORT_ADAPTER(SampleAdapter)
#endif

#pragma once
// Vespera - IGameAdapter: per-game C++ plugin interface (SPEC.md section 3.4).
//
// A plugin DLL exports three extern "C" functions (use VESPERA_EXPORT_ADAPTER):
//   uint32_t                      vespera_adapter_abi_version();
//   vespera::script::IGameAdapter* vespera_create_adapter();
//   void                          vespera_destroy_adapter(vespera::script::IGameAdapter*);
// The loader refuses a DLL whose ABI version differs from kGameAdapterAbiVersion.
//
// ABI scope: the interface passes C++ types (Result, std::string_view,
// references to Vespera objects), so plugins must be built with the same
// compiler, CRT (/MD) and Vespera headers as the host. Bump
// kGameAdapterAbiVersion whenever AdapterContext / IGameAdapter change.
//
// Unload rule: before on_detach() returns, a plugin must remove everything it
// registered (StateSyncBus properties/listeners, MemoryWatcher watches, hooks),
// because its code is unmapped right after vespera_destroy_adapter().

#include "vespera/core/log.hpp"
#include "vespera/core/result.hpp"
#include "vespera/hook/frame_loop.hpp"
#include "vespera/hook/hook_manager.hpp"
#include "vespera/memory/accessor.hpp"
#include "vespera/memory/watcher.hpp"
#include "vespera/net/sync_bus.hpp"

#include <cstdint>
#include <string_view>

namespace vespera::script {

inline constexpr uint32_t kGameAdapterAbiVersion = 2; // 2: [memory] tuning fields

struct AdapterContext {
    memory::IMemoryAccessor& memory;
    hook::HookManager& hooks;
    net::StateSyncBus& sync_bus;
    memory::MemoryWatcher* watcher{nullptr}; // optional; game thread only
    Logger* logger{nullptr};                 // optional
    // [memory] settings, for adapters that own extra LocalMemoryAccessors /
    // AddressProbeSets (ctx.memory already has the TTL applied).
    uint32_t negative_cache_ttl_ms{memory::LocalMemoryAccessor::kDefaultNegativeCacheTtlMs};
    uint32_t max_consecutive_failures{3};
};

class IGameAdapter {
public:
    virtual ~IGameAdapter() = default;
    [[nodiscard]] virtual std::string_view name() const noexcept = 0;
    [[nodiscard]] virtual Result<void> on_attach(AdapterContext& ctx) = 0;
    virtual void on_game_tick(const hook::FrameContext& frame) = 0;
    virtual void on_detach() = 0;
};

using AdapterAbiVersionFn = uint32_t (*)();
using CreateAdapterFn = IGameAdapter* (*)();
using DestroyAdapterFn = void (*)(IGameAdapter*);

inline constexpr const char* kAbiVersionExport = "vespera_adapter_abi_version";
inline constexpr const char* kCreateAdapterExport = "vespera_create_adapter";
inline constexpr const char* kDestroyAdapterExport = "vespera_destroy_adapter";

} // namespace vespera::script

// Defines the three plugin exports for a default-constructible adapter type.
#define VESPERA_EXPORT_ADAPTER(AdapterType)                                                              \
    extern "C" __declspec(dllexport) uint32_t vespera_adapter_abi_version() {                           \
        return ::vespera::script::kGameAdapterAbiVersion;                                               \
    }                                                                                                    \
    extern "C" __declspec(dllexport) ::vespera::script::IGameAdapter* vespera_create_adapter() {        \
        try {                                                                                            \
            return new AdapterType();                                                                    \
        } catch (...) {                                                                                  \
            return nullptr;                                                                              \
        }                                                                                                \
    }                                                                                                    \
    extern "C" __declspec(dllexport) void vespera_destroy_adapter(::vespera::script::IGameAdapter* a) { \
        delete a;                                                                                        \
    }

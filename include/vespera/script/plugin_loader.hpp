#pragma once
// Vespera - HotReloadPluginLoader: Shadow-Copy loading of IGameAdapter DLLs.
//
// load(dll) copies the DLL (and a same-named .pdb next to it, if present) into
// a fresh private directory  <shadow_root>\<pid>_<seq>_<nonce>\  and loads the
// copy, so the original file is never locked and can be rebuilt / overwritten
// while the game runs. The default shadow_root is %TEMP%\vespera_shadow.
//
// reload(): on_detach() -> vespera_destroy_adapter -> FreeLibrary -> delete
// the old copy (retried later if Windows still holds it) -> new Shadow-Copy
// of the same source path -> LoadLibraryW -> ABI check -> create ->
// on_attach(). If any step of the new load fails the loader is left empty and
// the error is returned. The destructor unloads and removes all copies.
//
// Threading: game thread only (load/reload/unload/dispatch_tick).

#include "vespera/core/result.hpp"
#include "vespera/script/game_adapter.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string_view>

namespace vespera::script {

struct PluginLoaderConfig {
    std::filesystem::path shadow_root{}; // empty -> %TEMP%\vespera_shadow
    bool copy_pdb{true};
};

class HotReloadPluginLoader {
public:
    explicit HotReloadPluginLoader(AdapterContext& ctx, PluginLoaderConfig config = {});
    ~HotReloadPluginLoader();

    HotReloadPluginLoader(const HotReloadPluginLoader&) = delete;
    HotReloadPluginLoader& operator=(const HotReloadPluginLoader&) = delete;

    [[nodiscard]] Result<void> load(const std::filesystem::path& dll_path);
    [[nodiscard]] Result<void> reload();
    void unload() noexcept;
    // Calls on_game_tick; exceptions thrown by the plugin are contained.
    void dispatch_tick(const hook::FrameContext& frame) noexcept;

    [[nodiscard]] bool loaded() const noexcept;
    [[nodiscard]] IGameAdapter* adapter() const noexcept;
    [[nodiscard]] std::string_view adapter_name() const noexcept;
    [[nodiscard]] const std::filesystem::path& source_path() const noexcept;
    [[nodiscard]] const std::filesystem::path& shadow_path() const noexcept; // loaded copy, empty if none
    [[nodiscard]] uint64_t generation() const noexcept;      // successful loads so far
    [[nodiscard]] std::size_t pending_cleanups() const noexcept; // shadow dirs not yet deleted

private:
    AdapterContext& ctx_;
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace vespera::script

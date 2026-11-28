#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "vespera/script/plugin_loader.hpp"

#include <random>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace vespera::script {
namespace fs = std::filesystem;

namespace {

Error loader_error(ErrorCode code, std::string msg) { return make_error(code, std::move(msg)); }

std::string narrow(const fs::path& p) {
    try {
        return p.string();
    } catch (...) {
        return "<path>";
    }
}

std::string last_error_text(DWORD code) {
    return "win32 error " + std::to_string(code);
}

} // namespace

struct HotReloadPluginLoader::Impl {
    PluginLoaderConfig config;
    Logger* logger{nullptr};
    fs::path source;      // original DLL path (never loaded directly)
    fs::path shadow_dir;  // current private copy directory
    fs::path shadow_dll;  // current loaded copy
    HMODULE module{nullptr};
    IGameAdapter* adapter{nullptr};
    DestroyAdapterFn destroy{nullptr};
    std::string name;
    uint64_t generation{0};
    uint32_t seq{0};
    uint32_t nonce{0};
    std::vector<fs::path> pending_cleanup;

    fs::path shadow_root() const {
        if (!config.shadow_root.empty()) return config.shadow_root;
        return fs::temp_directory_path() / "vespera_shadow";
    }

    void try_cleanup() noexcept {
        std::vector<fs::path> still;
        for (const fs::path& dir : pending_cleanup) {
            std::error_code ec;
            fs::remove_all(dir, ec);
            if (ec && fs::exists(dir, ec)) {
                try {
                    still.push_back(dir);
                } catch (...) {
                }
            }
        }
        pending_cleanup.swap(still);
    }

    void discard_dir(const fs::path& dir) noexcept {
        if (dir.empty()) return;
        std::error_code ec;
        fs::remove_all(dir, ec);
        if (ec) {
            try {
                pending_cleanup.push_back(dir);
            } catch (...) {
            }
            if (logger) logger->warn("plugin: could not delete shadow copy {} yet ({})", narrow(dir), ec.message());
        }
    }

    // Returns the module/adapter to an empty state. Never throws.
    void unload_current() noexcept {
        if (adapter != nullptr) {
            try {
                adapter->on_detach();
            } catch (...) {
                if (logger) logger->error("plugin: on_detach threw");
            }
            try {
                destroy(adapter);
            } catch (...) {
                if (logger) logger->error("plugin: vespera_destroy_adapter threw");
            }
            adapter = nullptr;
        }
        destroy = nullptr;
        if (module != nullptr) {
            ::FreeLibrary(module);
            module = nullptr;
        }
        discard_dir(shadow_dir);
        shadow_dir.clear();
        shadow_dll.clear();
        name.clear();
        try_cleanup();
    }

    Result<void> make_shadow_copy() {
        const fs::path root = shadow_root();
        std::error_code ec;
        fs::create_directories(root, ec);
        if (ec) return loader_error(ErrorCode::AccessDenied, "cannot create shadow root " + narrow(root) + ": " + ec.message());
        // <pid>_<seq>_<nonce>: unique per loader instance and per load.
        wchar_t leaf[64];
        swprintf_s(leaf, L"%lu_%u_%08x", ::GetCurrentProcessId(), ++seq, nonce);
        fs::path dir = root / leaf;
        fs::remove_all(dir, ec); // leftover from a crashed process with a recycled pid
        if (!fs::create_directory(dir, ec) || ec) {
            return loader_error(ErrorCode::AccessDenied, "cannot create shadow dir " + narrow(dir) + ": " + ec.message());
        }
        const fs::path dll = dir / source.filename();
        if (!fs::copy_file(source, dll, fs::copy_options::overwrite_existing, ec) || ec) {
            fs::remove_all(dir, ec);
            return loader_error(ErrorCode::AccessDenied, "cannot shadow-copy " + narrow(source) + ": " + ec.message());
        }
        if (config.copy_pdb) {
            fs::path pdb = source;
            pdb.replace_extension(".pdb");
            if (fs::exists(pdb, ec)) {
                fs::path pdb_copy = dir / pdb.filename();
                fs::copy_file(pdb, pdb_copy, fs::copy_options::overwrite_existing, ec);
                if (ec && logger) logger->warn("plugin: pdb copy failed: {}", ec.message());
            }
        }
        shadow_dir = std::move(dir);
        shadow_dll = dll;
        return ok();
    }

    Result<void> load_copy(AdapterContext& ctx) {
        if (auto r = make_shadow_copy(); !r) return r;
        auto fail = [&](ErrorCode code, std::string msg) -> Result<void> {
            if (module != nullptr) {
                ::FreeLibrary(module);
                module = nullptr;
            }
            discard_dir(shadow_dir);
            shadow_dir.clear();
            shadow_dll.clear();
            if (logger) logger->error("plugin: {}", msg);
            return loader_error(code, std::move(msg));
        };

        module = ::LoadLibraryExW(shadow_dll.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        if (module == nullptr) {
            return fail(ErrorCode::ScriptLoadFailed,
                        "LoadLibrary(" + narrow(shadow_dll) + ") failed: " + last_error_text(::GetLastError()));
        }
        auto abi = reinterpret_cast<AdapterAbiVersionFn>(::GetProcAddress(module, kAbiVersionExport));
        auto create = reinterpret_cast<CreateAdapterFn>(::GetProcAddress(module, kCreateAdapterExport));
        auto destroy_fn = reinterpret_cast<DestroyAdapterFn>(::GetProcAddress(module, kDestroyAdapterExport));
        if (abi == nullptr || create == nullptr || destroy_fn == nullptr) {
            return fail(ErrorCode::NotFound, narrow(source.filename()) + " lacks the vespera adapter exports");
        }
        uint32_t version = 0;
        try {
            version = abi();
        } catch (...) {
            return fail(ErrorCode::ScriptLoadFailed, "vespera_adapter_abi_version threw");
        }
        if (version != kGameAdapterAbiVersion) {
            return fail(ErrorCode::InvalidArgument, "adapter ABI version " + std::to_string(version) +
                                                        " does not match host ABI " +
                                                        std::to_string(kGameAdapterAbiVersion));
        }
        IGameAdapter* created = nullptr;
        try {
            created = create();
        } catch (...) {
            created = nullptr;
        }
        if (created == nullptr) return fail(ErrorCode::ScriptLoadFailed, "vespera_create_adapter returned null");

        Result<void> attached = make_error(ErrorCode::ScriptLoadFailed, "on_attach threw");
        try {
            attached = created->on_attach(ctx);
        } catch (...) {
        }
        if (!attached) {
            try {
                destroy_fn(created);
            } catch (...) {
            }
            return fail(attached.code(), "on_attach failed: " + attached.error().message);
        }
        adapter = created;
        destroy = destroy_fn;
        try {
            name = std::string(adapter->name());
        } catch (...) {
            name.clear();
        }
        ++generation;
        if (logger) logger->info("plugin: loaded '{}' (generation {}) from {}", name, generation, narrow(shadow_dll));
        return ok();
    }
};

HotReloadPluginLoader::HotReloadPluginLoader(AdapterContext& ctx, PluginLoaderConfig config)
    : ctx_(ctx), impl_(std::make_unique<Impl>()) {
    impl_->config = std::move(config);
    impl_->logger = ctx.logger;
    std::random_device rd;
    impl_->nonce = rd();
}

HotReloadPluginLoader::~HotReloadPluginLoader() {
    unload();
    impl_->try_cleanup();
}

Result<void> HotReloadPluginLoader::load(const fs::path& dll_path) {
    try {
        std::error_code ec;
        if (!fs::is_regular_file(dll_path, ec)) {
            return loader_error(ErrorCode::NotFound, "plugin not found: " + narrow(dll_path));
        }
        unload();
        impl_->source = fs::absolute(dll_path, ec);
        if (ec) impl_->source = dll_path;
        return impl_->load_copy(ctx_);
    } catch (const std::exception& e) {
        impl_->unload_current();
        return loader_error(ErrorCode::InternalError, std::string("plugin load failed: ") + e.what());
    }
}

Result<void> HotReloadPluginLoader::reload() {
    try {
        if (impl_->source.empty()) return loader_error(ErrorCode::InvalidArgument, "reload() before load()");
        impl_->unload_current();
        std::error_code ec;
        if (!fs::is_regular_file(impl_->source, ec)) {
            return loader_error(ErrorCode::NotFound, "plugin source vanished: " + narrow(impl_->source));
        }
        return impl_->load_copy(ctx_);
    } catch (const std::exception& e) {
        impl_->unload_current();
        return loader_error(ErrorCode::InternalError, std::string("plugin reload failed: ") + e.what());
    }
}

void HotReloadPluginLoader::unload() noexcept { impl_->unload_current(); }

void HotReloadPluginLoader::dispatch_tick(const hook::FrameContext& frame) noexcept {
    if (impl_->adapter == nullptr) return;
    try {
        impl_->adapter->on_game_tick(frame);
    } catch (...) {
        if (impl_->logger) impl_->logger->error("plugin: on_game_tick threw");
    }
}

bool HotReloadPluginLoader::loaded() const noexcept { return impl_->adapter != nullptr; }
IGameAdapter* HotReloadPluginLoader::adapter() const noexcept { return impl_->adapter; }
std::string_view HotReloadPluginLoader::adapter_name() const noexcept { return impl_->name; }
const fs::path& HotReloadPluginLoader::source_path() const noexcept { return impl_->source; }
const fs::path& HotReloadPluginLoader::shadow_path() const noexcept { return impl_->shadow_dll; }
uint64_t HotReloadPluginLoader::generation() const noexcept { return impl_->generation; }
std::size_t HotReloadPluginLoader::pending_cleanups() const noexcept { return impl_->pending_cleanup.size(); }

} // namespace vespera::script

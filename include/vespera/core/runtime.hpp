#pragma once
// Vespera - RuntimeContext: owner of every subsystem of an injected runtime
// (SPEC.md section 4), plus the lightweight INI configuration it is built from.
//
// Configuration (no third-party parser). Lookup order used by the runtime DLL:
//   1. the file named by the environment variable VESPERA_CONFIG
//   2. vespera.ini next to vespera_runtime.dll
// Syntax: "[section]" headers, "key = value" lines, full-line comments
// starting with ';' or '#', and inline comments introduced by " ;" or " #".
// Values may be wrapped in double quotes. Keys / sections are case-insensitive.
//
//   [net]     backend=enet|steam  role=host|client  bind_address  port
//             connect  steam_app_id=480  pump_on_game_thread=false
//             transition_timeout_ms=5000
//   [hook]    hook_mode=generic_tick|dx11|opengl  hook_module  hook_symbol  hook_pattern
//             (opengl: hook_symbol = wglSwapBuffers (default) | SwapBuffers)
//   [script]  plugin_dll  lua_script
//   [runtime] log_file  enable_hotkey=true
//   [memory]  negative_cache_ttl_ms=100 (0 = off)  max_consecutive_failures=3 (0 = off)
//
// Relative paths (plugin_dll, lua_script, log_file) are resolved against the
// directory of the INI file; "{pid}" in log_file expands to the process id.
// Unknown keys / sections only produce warnings; malformed lines, invalid
// values and inconsistent settings are InvalidArgument errors ("line N: ...").
//
// RuntimeContext composition (create()):
//   Logger -> LocalMemoryAccessor -> MemoryWatcher -> HookManager ->
//   ITransport (factory; start_host / connect) -> NetBridge -> StateSyncBus ->
//   HotReloadPluginLoader / LuaScriptHost (adapters attached) ->
//   NetBridge::start() -> IFrameLoopHost (factory) ::attach(on_frame).
// The frame hook is attached last, so the game thread never sees a partially
// built runtime; everything before it runs on the owning (bootstrap) thread.
//
// on_frame (game thread): shutdown check -> StateSyncBus::tick_game_thread ->
// MemoryWatcher::poll -> plugin dispatch_tick -> Lua dispatch_tick; the cost
// of each callback is sampled (microseconds) and summarised at shutdown.
//
// shutdown() performs steps 1-5 of the SPEC 4.2 Clean Unload sequence (flag,
// network stop, extension unload, hook detach, quiescent barrier + Sleep(50));
// destroying the context is step 6; the runtime DLL performs step 7
// (FreeLibraryAndExitThread) only when shutdown() reported quiescence.
//
// Lua scripts see the global integer VESPERA_IS_HOST (1 = role host, 0 = client).
//
// Transports and frame hosts live in backend libraries that depend on
// vespera_core, so they are supplied through RuntimeFactories.

#include "vespera/core/log.hpp"
#include "vespera/core/result.hpp"
#include "vespera/hook/frame_loop.hpp"
#include "vespera/memory/accessor.hpp"
#include "vespera/net/metrics.hpp"
#include "vespera/net/transport.hpp"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace vespera {

enum class NetBackendKind : uint8_t { Enet, Steam };
enum class NetRole : uint8_t { Host, Client };
enum class HookMode : uint8_t { GenericTick, Dx11, OpenGl };

[[nodiscard]] std::string_view to_string(NetBackendKind v) noexcept;
[[nodiscard]] std::string_view to_string(NetRole v) noexcept;
[[nodiscard]] std::string_view to_string(HookMode v) noexcept;

struct RuntimeConfig {
    // [net]
    NetBackendKind backend{NetBackendKind::Enet};
    NetRole role{NetRole::Host};
    std::string bind_address{"0.0.0.0"};
    uint16_t port{7777};
    std::string connect{"127.0.0.1:7777"}; // client: "host:port" (ENet) or lobby id (Steam)
    uint32_t steam_app_id{480};
    bool pump_on_game_thread{false};
    uint32_t transition_timeout_ms{5000};
    // [hook]
    HookMode hook_mode{HookMode::GenericTick};
    std::string hook_module;  // UTF-8, empty = main executable
    std::string hook_symbol;  // generic_tick: exported void(__cdecl*)() loop; opengl: swap function
    std::string hook_pattern; // IDA-style signature of that function
    // [script]
    std::filesystem::path plugin_dll;
    std::filesystem::path lua_script;
    // [runtime]
    std::filesystem::path log_file; // empty -> no file log
    bool enable_hotkey{true};       // VK_END triggers Clean Unload
    // [memory]
    uint32_t negative_cache_ttl_ms{100};    // LocalMemoryAccessor negative cache; 0 = off
    uint32_t max_consecutive_failures{3};   // adapter probe circuit breaker; 0 = off

    std::filesystem::path source_path;  // INI file it was read from (may be empty)
    std::vector<std::string> warnings;  // unknown keys / sections
};

// Parses INI text. Relative paths are resolved against base_dir (if non-empty).
[[nodiscard]] Result<RuntimeConfig> parse_runtime_config(std::string_view ini_text,
                                                         const std::filesystem::path& base_dir = {});
// Reads and parses a file (NotFound when it cannot be opened).
[[nodiscard]] Result<RuntimeConfig> load_runtime_config(const std::filesystem::path& ini_path);
// Checks cross-field consistency (called by parse_runtime_config too).
[[nodiscard]] Result<void> validate_runtime_config(const RuntimeConfig& config);
// %VESPERA_CONFIG% when set and non-empty, otherwise <module_dir>/vespera.ini.
[[nodiscard]] std::filesystem::path resolve_runtime_config_path(const std::filesystem::path& module_dir);

struct RuntimeFactories {
    using TransportFactory =
        std::function<Result<std::unique_ptr<net::ITransport>>(const RuntimeConfig&, Logger&)>;
    using FrameHostFactory = std::function<Result<std::unique_ptr<hook::IFrameLoopHost>>(
        const RuntimeConfig&, memory::IMemoryAccessor&, Logger&)>;
    TransportFactory make_transport;
    FrameHostFactory make_frame_host;
};

struct RuntimeFrameStats {
    uint64_t frames{0};          // callbacks that executed the Vespera pipeline
    uint64_t frames_skipped{0};  // callbacks that saw shutdown_requested and returned
    net::LatencySummary callback_us; // pipeline cost per frame (retained window)
    double mean_us{0.0};         // over all executed frames
};

class RuntimeContext {
public:
    // Builds and starts every subsystem (see header comment). On failure the
    // partially built runtime is torn down before the error is returned.
    [[nodiscard]] static Result<std::unique_ptr<RuntimeContext>> create(RuntimeConfig config,
                                                                        RuntimeFactories factories);
    ~RuntimeContext(); // shutdown() if still needed, then step 6 (destroy + flush)

    RuntimeContext(const RuntimeContext&) = delete;
    RuntimeContext& operator=(const RuntimeContext&) = delete;

    // Step 1 only: game-thread callbacks skip business logic from now on.
    void request_shutdown() noexcept;
    [[nodiscard]] bool shutdown_requested() const noexcept;
    // Steps 1-5. Idempotent. Returns true when the hook quiescent barrier was
    // reached (safe to unmap the module), false on timeout.
    bool shutdown() noexcept;

    [[nodiscard]] RuntimeFrameStats frame_stats() const noexcept;
    [[nodiscard]] const RuntimeConfig& config() const noexcept;
    [[nodiscard]] Logger& logger() noexcept;

    struct Impl;

private:
    explicit RuntimeContext(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_;
};

} // namespace vespera

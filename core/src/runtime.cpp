#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "vespera/core/runtime.hpp"

#include "vespera/hook/hook_manager.hpp"
#include "vespera/memory/accessor.hpp"
#include "vespera/memory/scanner.hpp"
#include "vespera/memory/watcher.hpp"
#include "vespera/net/net_bridge.hpp"
#include "vespera/net/sync_bus.hpp"
#include "vespera/script/game_adapter.hpp"
#include "vespera/script/lua_host.hpp"
#include "vespera/script/plugin_loader.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <chrono>
#include <fstream>
#include <iterator>
#include <limits>
#include <sstream>
#include <system_error>
#include <utility>

namespace vespera {
namespace fs = std::filesystem;

std::string_view to_string(NetBackendKind v) noexcept {
    return v == NetBackendKind::Steam ? "steam" : "enet";
}
std::string_view to_string(NetRole v) noexcept {
    return v == NetRole::Client ? "client" : "host";
}
std::string_view to_string(HookMode v) noexcept {
    switch (v) {
    case HookMode::Dx11: return "dx11";
    case HookMode::OpenGl: return "opengl";
    case HookMode::GenericTick: break;
    }
    return "generic_tick";
}

// ===========================================================================
// INI parsing
// ===========================================================================
namespace {

std::string_view trim(std::string_view s) noexcept {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.remove_suffix(1);
    return s;
}

std::string lower(std::string_view s) {
    std::string out(s);
    std::transform(out.begin(), out.end(), out.begin(),
                   [](char c) { return static_cast<char>(std::tolower(static_cast<unsigned char>(c))); });
    return out;
}

Error line_error(std::size_t line, std::string msg) {
    return make_error(ErrorCode::InvalidArgument, "line " + std::to_string(line) + ": " + std::move(msg));
}

// Removes an inline comment introduced by whitespace + ';' or '#'
// (outside double quotes).
std::string_view strip_inline_comment(std::string_view v) noexcept {
    bool quoted = false;
    for (std::size_t i = 0; i < v.size(); ++i) {
        const char c = v[i];
        if (c == '"') quoted = !quoted;
        if (!quoted && (c == ';' || c == '#') && i > 0 && (v[i - 1] == ' ' || v[i - 1] == '\t')) {
            return v.substr(0, i);
        }
    }
    return v;
}

Result<std::string> unquote(std::string_view v, std::size_t line) {
    v = trim(v);
    if (!v.empty() && v.front() == '"') {
        if (v.size() < 2 || v.back() != '"') return line_error(line, "unterminated quoted value");
        return std::string(v.substr(1, v.size() - 2));
    }
    return std::string(v);
}

Result<bool> parse_bool(std::string_view v, std::size_t line, std::string_view key) {
    const std::string s = lower(v);
    if (s == "true" || s == "1" || s == "yes" || s == "on") return true;
    if (s == "false" || s == "0" || s == "no" || s == "off") return false;
    return line_error(line, std::string(key) + ": expected a boolean, got '" + std::string(v) + "'");
}

Result<uint64_t> parse_uint(std::string_view v, std::size_t line, std::string_view key, uint64_t min_v,
                            uint64_t max_v) {
    uint64_t out = 0;
    const char* first = v.data();
    const char* last = v.data() + v.size();
    const auto [ptr, ec] = std::from_chars(first, last, out);
    if (v.empty() || ec != std::errc{} || ptr != last) {
        return line_error(line, std::string(key) + ": expected an unsigned integer, got '" + std::string(v) + "'");
    }
    if (out < min_v || out > max_v) {
        return line_error(line, std::string(key) + ": value " + std::to_string(out) + " out of range [" +
                                    std::to_string(min_v) + ", " + std::to_string(max_v) + "]");
    }
    return out;
}

fs::path utf8_path(const std::string& s) {
    return fs::path(std::u8string(s.begin(), s.end()));
}

fs::path resolve_path(const std::string& value, const fs::path& base_dir) {
    if (value.empty()) return {};
    fs::path p = utf8_path(value);
    if (p.is_relative() && !base_dir.empty()) p = base_dir / p;
    return p.lexically_normal();
}

std::string expand_pid(std::string value) {
    const std::string token = "{pid}";
    const std::string pid = std::to_string(::GetCurrentProcessId());
    for (std::size_t pos = value.find(token); pos != std::string::npos; pos = value.find(token, pos + pid.size())) {
        value.replace(pos, token.size(), pid);
    }
    return value;
}

enum class Section : uint8_t { None, Net, Hook, Script, Runtime, Memory, Unknown };

Section section_of(std::string_view name) {
    const std::string s = lower(name);
    if (s == "net") return Section::Net;
    if (s == "hook") return Section::Hook;
    if (s == "script") return Section::Script;
    if (s == "runtime") return Section::Runtime;
    if (s == "memory") return Section::Memory;
    return Section::Unknown;
}

// Section a key belongs to (None = unknown key).
Section home_of(std::string_view key) {
    static constexpr std::string_view kNet[] = {"backend", "role", "bind_address", "port", "connect",
                                                "steam_app_id", "pump_on_game_thread", "transition_timeout_ms"};
    static constexpr std::string_view kHook[] = {"hook_mode", "hook_module", "hook_symbol", "hook_pattern"};
    static constexpr std::string_view kScript[] = {"plugin_dll", "lua_script"};
    static constexpr std::string_view kRuntime[] = {"log_file", "enable_hotkey"};
    static constexpr std::string_view kMemory[] = {"negative_cache_ttl_ms", "max_consecutive_failures"};
    for (auto k : kNet) if (k == key) return Section::Net;
    for (auto k : kHook) if (k == key) return Section::Hook;
    for (auto k : kScript) if (k == key) return Section::Script;
    for (auto k : kRuntime) if (k == key) return Section::Runtime;
    for (auto k : kMemory) if (k == key) return Section::Memory;
    return Section::None;
}

Result<void> apply_key(RuntimeConfig& c, const std::string& key, const std::string& value, std::size_t line,
                       const fs::path& base_dir) {
    if (key == "backend") {
        const std::string v = lower(value);
        if (v == "enet") c.backend = NetBackendKind::Enet;
        else if (v == "steam") c.backend = NetBackendKind::Steam;
        else return line_error(line, "backend: expected enet|steam, got '" + value + "'");
    } else if (key == "role") {
        const std::string v = lower(value);
        if (v == "host") c.role = NetRole::Host;
        else if (v == "client") c.role = NetRole::Client;
        else return line_error(line, "role: expected host|client, got '" + value + "'");
    } else if (key == "bind_address") {
        if (value.empty()) return line_error(line, "bind_address must not be empty");
        c.bind_address = value;
    } else if (key == "port") {
        auto v = parse_uint(value, line, key, 0, 65535);
        if (!v) return v.error();
        c.port = static_cast<uint16_t>(*v);
    } else if (key == "connect") {
        c.connect = value;
    } else if (key == "steam_app_id") {
        auto v = parse_uint(value, line, key, 1, std::numeric_limits<uint32_t>::max());
        if (!v) return v.error();
        c.steam_app_id = static_cast<uint32_t>(*v);
    } else if (key == "pump_on_game_thread") {
        auto v = parse_bool(value, line, key);
        if (!v) return v.error();
        c.pump_on_game_thread = *v;
    } else if (key == "transition_timeout_ms") {
        auto v = parse_uint(value, line, key, 100, 600'000);
        if (!v) return v.error();
        c.transition_timeout_ms = static_cast<uint32_t>(*v);
    } else if (key == "hook_mode") {
        const std::string v = lower(value);
        if (v == "generic_tick") c.hook_mode = HookMode::GenericTick;
        else if (v == "dx11") c.hook_mode = HookMode::Dx11;
        else if (v == "opengl") c.hook_mode = HookMode::OpenGl;
        else return line_error(line, "hook_mode: expected generic_tick|dx11|opengl, got '" + value + "'");
    } else if (key == "hook_module") {
        c.hook_module = value;
    } else if (key == "hook_symbol") {
        c.hook_symbol = value;
    } else if (key == "hook_pattern") {
        if (!value.empty()) {
            auto p = memory::Pattern::compile(value);
            if (!p) return line_error(line, "hook_pattern: " + p.error().message);
        }
        c.hook_pattern = value;
    } else if (key == "plugin_dll") {
        c.plugin_dll = resolve_path(value, base_dir);
    } else if (key == "lua_script") {
        c.lua_script = resolve_path(value, base_dir);
    } else if (key == "log_file") {
        c.log_file = resolve_path(expand_pid(value), base_dir);
    } else if (key == "enable_hotkey") {
        auto v = parse_bool(value, line, key);
        if (!v) return v.error();
        c.enable_hotkey = *v;
    } else if (key == "negative_cache_ttl_ms") {
        auto v = parse_uint(value, line, key, 0, 600'000);
        if (!v) return v.error();
        c.negative_cache_ttl_ms = static_cast<uint32_t>(*v);
    } else if (key == "max_consecutive_failures") {
        auto v = parse_uint(value, line, key, 0, 1'000'000);
        if (!v) return v.error();
        c.max_consecutive_failures = static_cast<uint32_t>(*v);
    }
    return ok();
}

} // namespace

Result<void> validate_runtime_config(const RuntimeConfig& c) {
    if (c.role == NetRole::Client && c.connect.empty()) {
        return make_error(ErrorCode::InvalidArgument, "role=client requires 'connect'");
    }
    if (c.role == NetRole::Client && c.backend == NetBackendKind::Enet && c.connect.find(':') == std::string::npos) {
        return make_error(ErrorCode::InvalidArgument, "enet client 'connect' must be host:port");
    }
    if (c.hook_mode == HookMode::GenericTick && c.hook_symbol.empty() && c.hook_pattern.empty()) {
        return make_error(ErrorCode::InvalidArgument, "hook_mode=generic_tick requires hook_symbol or hook_pattern");
    }
    if (c.hook_mode == HookMode::OpenGl && !c.hook_symbol.empty() && c.hook_symbol != "wglSwapBuffers" &&
        c.hook_symbol != "SwapBuffers") {
        return make_error(ErrorCode::InvalidArgument,
                          "hook_mode=opengl: hook_symbol must be wglSwapBuffers or SwapBuffers, got '" +
                              c.hook_symbol + "'");
    }
    return ok();
}

Result<RuntimeConfig> parse_runtime_config(std::string_view text, const fs::path& base_dir) {
    try {
        RuntimeConfig c;
        Section section = Section::None;
        std::string section_name;
        // Skip a UTF-8 BOM.
        if (text.size() >= 3 && static_cast<unsigned char>(text[0]) == 0xEF &&
            static_cast<unsigned char>(text[1]) == 0xBB && static_cast<unsigned char>(text[2]) == 0xBF) {
            text.remove_prefix(3);
        }
        std::size_t line_no = 0;
        while (!text.empty()) {
            ++line_no;
            const std::size_t nl = text.find('\n');
            std::string_view raw = text.substr(0, nl);
            text = nl == std::string_view::npos ? std::string_view{} : text.substr(nl + 1);

            std::string_view line = trim(raw);
            if (line.empty() || line.front() == ';' || line.front() == '#') continue;

            if (line.front() == '[') {
                line = trim(strip_inline_comment(line));
                if (line.size() < 3 || line.back() != ']') return line_error(line_no, "malformed section header");
                section_name = lower(trim(line.substr(1, line.size() - 2)));
                if (section_name.empty()) return line_error(line_no, "empty section name");
                section = section_of(section_name);
                if (section == Section::Unknown) {
                    c.warnings.push_back("line " + std::to_string(line_no) + ": unknown section [" + section_name + "]");
                }
                continue;
            }

            const std::size_t eq = line.find('=');
            if (eq == std::string_view::npos) return line_error(line_no, "expected 'key = value'");
            const std::string key = lower(trim(line.substr(0, eq)));
            if (key.empty()) return line_error(line_no, "empty key");
            auto value = unquote(strip_inline_comment(line.substr(eq + 1)), line_no);
            if (!value) return value.error();

            if (section == Section::Unknown) continue; // already warned for the section
            const Section home = home_of(key);
            if (home == Section::None) {
                c.warnings.push_back("line " + std::to_string(line_no) + ": unknown key '" + key + "'");
                continue;
            }
            if (section != Section::None && section != home) {
                return line_error(line_no, "key '" + key + "' does not belong to section [" + section_name + "]");
            }
            if (auto r = apply_key(c, key, *value, line_no, base_dir); !r) return r.error();
        }
        if (auto r = validate_runtime_config(c); !r) return r.error();
        return c;
    } catch (const std::exception& e) {
        return make_error(ErrorCode::InternalError, std::string("config parse failed: ") + e.what());
    } catch (...) {
        return make_error(ErrorCode::InternalError, "config parse failed");
    }
}

Result<RuntimeConfig> load_runtime_config(const fs::path& ini_path) {
    try {
        std::ifstream in(ini_path, std::ios::binary);
        if (!in) return make_error(ErrorCode::NotFound, "cannot open config file " + ini_path.string());
        std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        fs::path base = ini_path.parent_path();
        if (base.empty()) base = fs::current_path();
        auto cfg = parse_runtime_config(text, base);
        if (!cfg) {
            return make_error(cfg.code(), ini_path.string() + ": " + cfg.error().message);
        }
        cfg->source_path = ini_path;
        return cfg;
    } catch (const std::exception& e) {
        return make_error(ErrorCode::InternalError, std::string("config load failed: ") + e.what());
    } catch (...) {
        return make_error(ErrorCode::InternalError, "config load failed");
    }
}

fs::path resolve_runtime_config_path(const fs::path& module_dir) {
    wchar_t buffer[32768];
    const DWORD n = ::GetEnvironmentVariableW(L"VESPERA_CONFIG", buffer, static_cast<DWORD>(std::size(buffer)));
    if (n > 0 && n < std::size(buffer)) return fs::path(std::wstring(buffer, n));
    return module_dir / L"vespera.ini";
}

// ===========================================================================
// RuntimeContext
// ===========================================================================
struct RuntimeContext::Impl {
    RuntimeConfig config;
    RuntimeFactories factories;
    Logger logger;

    // Declaration order = construction order; teardown is explicit (destroy()).
    std::unique_ptr<memory::LocalMemoryAccessor> memory;
    std::unique_ptr<memory::MemoryWatcher> watcher;
    std::unique_ptr<hook::HookManager> hooks;
    std::unique_ptr<net::NetBridge> bridge;
    std::unique_ptr<net::StateSyncBus> bus;
    std::unique_ptr<script::AdapterContext> adapter_ctx;
    std::unique_ptr<script::HotReloadPluginLoader> plugins;
    std::unique_ptr<script::LuaScriptHost> lua;
    std::unique_ptr<hook::IFrameLoopHost> frame_host;

    bool frame_attached{false};
    bool shutdown_done{false};
    bool quiescent{true};

    std::atomic<bool> shutdown_requested{false};
    std::atomic<uint32_t> busy{0};
    std::atomic<uint64_t> frames{0};
    std::atomic<uint64_t> frames_skipped{0};
    std::atomic<uint64_t> total_ns{0};
    std::atomic<bool> first_frame_logged{false};
    net::LatencySampler callback_us{16384};

    Result<void> build();
    void on_frame(const hook::FrameContext& frame) noexcept;
    bool shutdown_steps() noexcept;
    void destroy() noexcept;
    RuntimeFrameStats stats() const noexcept;
};

Result<void> RuntimeContext::Impl::build() {
    logger.info("[init] Vespera runtime pid={} config='{}' backend={} role={} hook_mode={}", ::GetCurrentProcessId(),
                config.source_path.string(), to_string(config.backend), to_string(config.role),
                to_string(config.hook_mode));
    for (const std::string& w : config.warnings) logger.warn("[init] config warning: {}", w);
    logger.info("[init] memory: negative_cache_ttl_ms={} max_consecutive_failures={}", config.negative_cache_ttl_ms,
                config.max_consecutive_failures);

    if (!factories.make_transport || !factories.make_frame_host) {
        return make_error(ErrorCode::InvalidArgument, "RuntimeFactories must provide transport and frame host factories");
    }

    memory = std::make_unique<memory::LocalMemoryAccessor>();
    memory->set_negative_cache_ttl_ms(config.negative_cache_ttl_ms);
    watcher = std::make_unique<memory::MemoryWatcher>(*memory);
    hooks = std::make_unique<hook::HookManager>(logger);

    // --- transport ---------------------------------------------------------
    auto transport = factories.make_transport(config, logger);
    if (!transport) return transport.error();
    net::TransportConfig tc;
    tc.bind_address = config.bind_address;
    tc.port = config.port;
    tc.steam_app_id = config.steam_app_id;
    tc.pump_on_game_thread = config.pump_on_game_thread;
    if (config.role == NetRole::Host) {
        if (auto r = (*transport)->start_host(tc); !r) return r.error();
        logger.info("[init] transport hosting on {}:{}", config.bind_address, config.port);
    } else {
        if (auto r = (*transport)->connect(config.connect); !r) return r.error();
        logger.info("[init] transport connecting to {}", config.connect);
    }

    net::NetBridgeConfig bc;
    bc.pump_on_game_thread = config.pump_on_game_thread;
    bridge = std::make_unique<net::NetBridge>(std::move(*transport), bc, &logger);

    net::StateSyncConfig sc;
    sc.transition_timeout_ms = config.transition_timeout_ms;
    bus = std::make_unique<net::StateSyncBus>(*bridge, std::move(sc), &logger);

    // --- adapters (before the frame hook: no game-thread concurrency yet) --
    adapter_ctx = std::make_unique<script::AdapterContext>(
        script::AdapterContext{*memory, *hooks, *bus, watcher.get(), &logger, config.negative_cache_ttl_ms,
                               config.max_consecutive_failures});
    if (!config.plugin_dll.empty()) {
        plugins = std::make_unique<script::HotReloadPluginLoader>(*adapter_ctx);
        if (auto r = plugins->load(config.plugin_dll); !r) {
            return make_error(r.code(), "plugin load failed: " + r.error().message);
        }
        logger.info("[init] plugin '{}' loaded from {}", plugins->adapter_name(), config.plugin_dll.string());
    }
    if (!config.lua_script.empty()) {
        lua = std::make_unique<script::LuaScriptHost>(*adapter_ctx);
        lua->define_constant("VESPERA_IS_HOST", config.role == NetRole::Host ? 1 : 0);
        if (auto r = lua->load_file(config.lua_script); !r) {
            return make_error(r.code(), "lua script load failed: " + r.error().message);
        }
        logger.info("[init] lua script loaded from {}", config.lua_script.string());
    }

    if (auto r = bridge->start(); !r) return r.error();
    logger.info("[init] net bridge started ({} mode)", bridge->sync_mode() ? "sync" : "async");

    // --- frame hook (last) --------------------------------------------------
    auto host = factories.make_frame_host(config, *memory, logger);
    if (!host) return host.error();
    frame_host = std::move(*host);
    if (auto r = frame_host->attach(*hooks, [this](const hook::FrameContext& f) { on_frame(f); }); !r) {
        return make_error(r.code(), "frame host attach failed: " + r.error().message);
    }
    frame_attached = true;
    logger.info("[init] frame hook attached ({}); runtime ready", to_string(config.hook_mode));
    return ok();
}

void RuntimeContext::Impl::on_frame(const hook::FrameContext& frame) noexcept {
    // Step-1 contract: check the flag first, then announce, then re-check
    // (seq_cst pairs with the store + busy wait in shutdown_steps()).
    if (shutdown_requested.load(std::memory_order_seq_cst)) {
        frames_skipped.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    busy.fetch_add(1, std::memory_order_seq_cst);
    if (shutdown_requested.load(std::memory_order_seq_cst)) {
        busy.fetch_sub(1, std::memory_order_seq_cst);
        frames_skipped.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    const auto t0 = std::chrono::steady_clock::now();
    try {
        bus->tick_game_thread();
        watcher->poll();
        if (plugins) plugins->dispatch_tick(frame);
        if (lua) lua->dispatch_tick(frame);
    } catch (...) {
        // Never let an exception unwind into the hooked game function.
    }
    const auto ns = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
    callback_us.record(static_cast<double>(ns) / 1000.0);
    total_ns.fetch_add(ns, std::memory_order_relaxed);
    frames.fetch_add(1, std::memory_order_relaxed);
    if (!first_frame_logged.exchange(true, std::memory_order_relaxed)) {
        logger.info("[frame] first frame callback (frame_index={}, tid={})", frame.frame_index, ::GetCurrentThreadId());
    }
    busy.fetch_sub(1, std::memory_order_seq_cst);
}

RuntimeFrameStats RuntimeContext::Impl::stats() const noexcept {
    RuntimeFrameStats s;
    s.frames = frames.load(std::memory_order_relaxed);
    s.frames_skipped = frames_skipped.load(std::memory_order_relaxed);
    s.callback_us = callback_us.summarize();
    s.mean_us = s.frames ? static_cast<double>(total_ns.load(std::memory_order_relaxed)) / 1000.0 /
                               static_cast<double>(s.frames)
                         : 0.0;
    return s;
}

bool RuntimeContext::Impl::shutdown_steps() noexcept {
    if (shutdown_done) return quiescent;
    shutdown_done = true;

    // 1. flag + wait for a callback already inside the business section.
    shutdown_requested.store(true, std::memory_order_seq_cst);
    const ULONGLONG busy_deadline = ::GetTickCount64() + 2000;
    while (busy.load(std::memory_order_seq_cst) != 0 && ::GetTickCount64() < busy_deadline) ::Sleep(1);
    const bool busy_clear = busy.load(std::memory_order_seq_cst) == 0;
    logger.info("[unload 1/7] shutdown_requested set; in-progress frame callbacks drained={}", busy_clear);
    if (!busy_clear) {
        // A game thread is stuck inside Vespera code: nothing below is safe.
        logger.critical("[unload] frame callback did not finish within 2000 ms; aborting unload, module stays mapped");
        quiescent = false;
        return false;
    }

    // 2. network.
    if (bridge) {
        bridge->stop();
        bridge->transport().shutdown();
    }
    logger.info("[unload 2/7] net bridge stopped, transport shut down");

    // 3. extensions (on_detach -> plugins remove properties / listeners / watches).
    lua.reset();
    if (plugins) plugins->unload();
    plugins.reset();
    logger.info("[unload 3/7] lua host and plugin loader unloaded; watches left={}", watcher ? watcher->size() : 0);

    // 4. hooks.
    if (frame_host) frame_host->detach();
    frame_attached = false;
    logger.info("[unload 4/7] frame host detached; active hooks={}", hooks ? hooks->active_hook_count() : 0);

    // 5. quiescent barrier.
    const bool idle = hooks ? hooks->wait_until_quiescent(2000) : true;
    ::Sleep(50);
    quiescent = idle;
    const RuntimeFrameStats s = stats();
    logger.info("[unload 5/7] quiescent={} (in_flight={}); frames={} skipped={} callback_us p50={:.2f} p95={:.2f} "
                "p99={:.2f} max={:.2f} mean={:.2f}",
                idle, hooks ? hooks->in_flight() : 0, s.frames, s.frames_skipped, s.callback_us.p50_us,
                s.callback_us.p95_us, s.callback_us.p99_us, s.callback_us.max_us, s.mean_us);
    if (bus) {
        const net::SyncBusMetrics m = bus->metrics();
        logger.info("[unload] sync bus: state_sent={} state_recv={} transitions started={} committed={} aborted={} "
                    "stale={}",
                    m.of(net::SyncMsgType::StateUpdate).sent, m.of(net::SyncMsgType::StateUpdate).received,
                    m.transitions_started, m.transitions_committed, m.transitions_aborted, m.stale_epoch_dropped);
    }
    return idle;
}

void RuntimeContext::Impl::destroy() noexcept {
    try {
        logger.info("[unload 6/7] destroying RuntimeContext subsystems");
        frame_host.reset();
        lua.reset();
        plugins.reset();
        adapter_ctx.reset();
        bus.reset();
        bridge.reset();
        watcher.reset();
        hooks.reset();
        memory.reset();
        logger.info("[unload 6/7] subsystems destroyed; [7/7] FreeLibraryAndExitThread follows");
        logger.flush();
    } catch (...) {
    }
}

RuntimeContext::RuntimeContext(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

RuntimeContext::~RuntimeContext() {
    if (!impl_) return;
    if (!impl_->shutdown_done) impl_->shutdown_steps();
    if (impl_->quiescent) {
        impl_->destroy();
    } else {
        // Unsafe to free hook trampolines / callbacks while a thread may still
        // run them: intentionally leak the subsystems.
        impl_->logger.critical("[unload 6/7] not quiescent - leaking subsystems");
        (void)impl_->frame_host.release();
        (void)impl_->hooks.release();
        (void)impl_->plugins.release();
        (void)impl_->lua.release();
        (void)impl_->bus.release();
        (void)impl_->bridge.release();
        (void)impl_->watcher.release();
        (void)impl_->memory.release();
        (void)impl_->adapter_ctx.release();
        impl_->logger.flush();
    }
}

Result<std::unique_ptr<RuntimeContext>> RuntimeContext::create(RuntimeConfig config, RuntimeFactories factories) {
    try {
        auto impl = std::make_unique<Impl>();
        impl->config = std::move(config);
        impl->factories = std::move(factories);
        if (auto v = validate_runtime_config(impl->config); !v) return v.error();

        if (!impl->config.log_file.empty()) {
            std::error_code ec;
            if (impl->config.log_file.has_parent_path()) fs::create_directories(impl->config.log_file.parent_path(), ec);
            LogConfig lc;
            lc.name = "vespera";
            lc.file_path = impl->config.log_file;
            lc.truncate_file = true;
            lc.debugger_output = false;
            lc.flush_level = LogLevel::Info;
            auto logger = Logger::create(lc);
            if (!logger) return make_error(logger.code(), "log file: " + logger.error().message);
            impl->logger = std::move(*logger);
        }

        std::unique_ptr<RuntimeContext> ctx(new RuntimeContext(std::move(impl)));
        if (auto r = ctx->impl_->build(); !r) {
            ctx->impl_->logger.error("[init] failed: {} ({})", r.error().message, to_string(r.code()));
            Error err = r.error();
            ctx.reset(); // full shutdown + teardown of the partial runtime
            return err;
        }
        return ctx;
    } catch (const std::exception& e) {
        return make_error(ErrorCode::InternalError, std::string("runtime create failed: ") + e.what());
    } catch (...) {
        return make_error(ErrorCode::InternalError, "runtime create failed");
    }
}

void RuntimeContext::request_shutdown() noexcept {
    impl_->shutdown_requested.store(true, std::memory_order_seq_cst);
}
bool RuntimeContext::shutdown_requested() const noexcept {
    return impl_->shutdown_requested.load(std::memory_order_seq_cst);
}
bool RuntimeContext::shutdown() noexcept { return impl_->shutdown_steps(); }
RuntimeFrameStats RuntimeContext::frame_stats() const noexcept { return impl_->stats(); }
const RuntimeConfig& RuntimeContext::config() const noexcept { return impl_->config; }
Logger& RuntimeContext::logger() noexcept { return impl_->logger; }

} // namespace vespera

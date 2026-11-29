// M4 tests: INI configuration, Dx11FrameHost on a real WARP swap chain,
// GenericTickHost and the RuntimeContext start / Clean Unload cycle.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <d3d11.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <dxgi.h>

#include "vespera/core/runtime.hpp"
#include "vespera/hook/dx11_frame_host.hpp"
#include "vespera/hook/generic_tick_host.hpp"
#include "vespera/hook/hook_manager.hpp"
#include "vespera/hook/opengl_frame_host.hpp"
#include "vespera/memory/accessor.hpp"
#include "vespera/net/enet_transport.hpp"

#include <catch2/catch_test_macros.hpp>

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

extern "C" __declspec(dllimport) void vsp_target_tick();
extern "C" __declspec(dllimport) long vsp_target_tick_calls();

using namespace vespera;
namespace fs = std::filesystem;

namespace {

constexpr const char* kTargetsModule = "vespera_test_targets.dll";

bool contains(const std::string& haystack, const std::string& needle) {
    return haystack.find(needle) != std::string::npos;
}

fs::path temp_dir(const std::string& name) {
    fs::path dir = fs::temp_directory_path() / ("vespera_test_runtime_" + std::to_string(::GetCurrentProcessId())) / name;
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir);
    return dir;
}

std::string read_file(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

void write_file(const fs::path& p, const std::string& text) {
    std::ofstream out(p, std::ios::binary);
    out << text;
}

std::string generic_tick_ini(const fs::path& dir, const std::string& script_line) {
    return "[net]\nbackend = enet\nrole = host\nbind_address = 127.0.0.1\nport = 0\n"
           "[hook]\nhook_mode = generic_tick\nhook_module = vespera_test_targets.dll\nhook_symbol = vsp_target_tick\n"
           "[script]\n" + script_line + "\n"
           "[runtime]\nlog_file = " + (dir / "runtime_{pid}.log").string() + "\nenable_hotkey = false\n";
}

RuntimeFactories test_factories() {
    RuntimeFactories f;
    f.make_transport = [](const RuntimeConfig&, Logger& logger) -> Result<std::unique_ptr<net::ITransport>> {
        return std::unique_ptr<net::ITransport>(std::make_unique<net::EnetTransport>(&logger));
    };
    f.make_frame_host = [](const RuntimeConfig& c, memory::IMemoryAccessor& mem,
                           Logger& logger) -> Result<std::unique_ptr<hook::IFrameLoopHost>> {
        return std::unique_ptr<hook::IFrameLoopHost>(std::make_unique<hook::GenericTickHost>(
            hook::GenericTickConfig{c.hook_module, c.hook_symbol, c.hook_pattern}, mem, &logger));
    };
    return f;
}

// Hidden window + WARP device/swap chain used to drive real Present calls.
struct WarpSwapChain {
    std::wstring cls;
    HWND hwnd{nullptr};
    ID3D11Device* device{nullptr};
    ID3D11DeviceContext* context{nullptr};
    IDXGISwapChain* swap{nullptr};

    WarpSwapChain() {
        cls = L"VesperaTestWarp_" + std::to_wstring(::GetCurrentProcessId());
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = ::DefWindowProcW;
        wc.hInstance = ::GetModuleHandleW(nullptr);
        wc.lpszClassName = cls.c_str();
        ::RegisterClassExW(&wc);
        hwnd = ::CreateWindowExW(0, cls.c_str(), L"warp", WS_OVERLAPPEDWINDOW, 0, 0, 64, 64, nullptr, nullptr,
                                 wc.hInstance, nullptr);
        DXGI_SWAP_CHAIN_DESC d{};
        d.BufferCount = 1;
        d.BufferDesc.Width = 64;
        d.BufferDesc.Height = 64;
        d.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        d.OutputWindow = hwnd;
        d.SampleDesc.Count = 1;
        d.Windowed = TRUE;
        d.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
        const D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
        ::D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, &fl, 1, D3D11_SDK_VERSION, &d,
                                        &swap, &device, nullptr, &context);
    }
    ~WarpSwapChain() {
        if (swap) swap->Release();
        if (context) context->Release();
        if (device) device->Release();
        if (hwnd) ::DestroyWindow(hwnd);
        ::UnregisterClassW(cls.c_str(), ::GetModuleHandleW(nullptr));
    }
    WarpSwapChain(const WarpSwapChain&) = delete;
    WarpSwapChain& operator=(const WarpSwapChain&) = delete;
    [[nodiscard]] bool ok() const { return swap != nullptr; }
};

} // namespace

// ---------------------------------------------------------------------------
// Configuration
// ---------------------------------------------------------------------------
TEST_CASE("INI config parses every key, comments, quoting and relative paths", "[runtime][config]") {
    const std::string text =
        "\xEF\xBB\xBF; Vespera config\n"
        "# full-line comment\n"
        "[NET]\n"
        "Backend = ENet\n"
        "role = client\n"
        "bind_address = 127.0.0.1   ; inline comment\n"
        "port = 7900\n"
        "connect = 192.168.1.5:7901\n"
        "steam_app_id = 480\n"
        "pump_on_game_thread = yes\n"
        "transition_timeout_ms = 2500\n"
        "\n"
        "[hook]\r\n"
        "hook_mode = generic_tick\r\n"
        "hook_module = \"game.exe\"\r\n"
        "hook_symbol = game_tick\r\n"
        "hook_pattern = 48 8B ?? ?? 89\r\n"
        "[script]\n"
        "plugin_dll = plugins\\coop.dll\n"
        "lua_script = \"scripts/co op.lua\"\n"
        "[runtime]\n"
        "log_file = logs\\rt_{pid}.log\n"
        "enable_hotkey = off\n"
        "future_option = 1\n"
        "[memory]\n"
        "negative_cache_ttl_ms = 0\n"
        "max_consecutive_failures = 7\n"
        "[experimental]\n"
        "anything = goes\n";
    const fs::path base = fs::path("C:\\cfgdir");
    auto cfg = parse_runtime_config(text, base);
    REQUIRE(cfg);
    CHECK(cfg->backend == NetBackendKind::Enet);
    CHECK(cfg->role == NetRole::Client);
    CHECK(cfg->bind_address == "127.0.0.1");
    CHECK(cfg->port == 7900);
    CHECK(cfg->connect == "192.168.1.5:7901");
    CHECK(cfg->steam_app_id == 480);
    CHECK(cfg->pump_on_game_thread);
    CHECK(cfg->transition_timeout_ms == 2500);
    CHECK(cfg->hook_mode == HookMode::GenericTick);
    CHECK(cfg->hook_module == "game.exe");
    CHECK(cfg->hook_symbol == "game_tick");
    CHECK(cfg->hook_pattern == "48 8B ?? ?? 89");
    CHECK(cfg->plugin_dll == fs::path("C:\\cfgdir\\plugins\\coop.dll"));
    CHECK(cfg->lua_script == fs::path("C:\\cfgdir\\scripts\\co op.lua"));
    CHECK(cfg->log_file ==
          fs::path("C:\\cfgdir\\logs\\rt_" + std::to_string(::GetCurrentProcessId()) + ".log"));
    CHECK_FALSE(cfg->enable_hotkey);
    CHECK(cfg->negative_cache_ttl_ms == 0);
    CHECK(cfg->max_consecutive_failures == 7);
    REQUIRE(cfg->warnings.size() == 2);
    CHECK(contains(cfg->warnings[0], "future_option"));
    CHECK(contains(cfg->warnings[1], "[experimental]"));
}

TEST_CASE("INI config defaults and dx11 mode", "[runtime][config]") {
    auto cfg = parse_runtime_config("[hook]\nhook_mode = dx11\n");
    REQUIRE(cfg);
    CHECK(cfg->backend == NetBackendKind::Enet);
    CHECK(cfg->role == NetRole::Host);
    CHECK(cfg->port == 7777);
    CHECK(cfg->steam_app_id == 480);
    CHECK_FALSE(cfg->pump_on_game_thread);
    CHECK(cfg->transition_timeout_ms == 5000);
    CHECK(cfg->hook_mode == HookMode::Dx11);
    CHECK(cfg->enable_hotkey);
    CHECK(cfg->negative_cache_ttl_ms == 100);
    CHECK(cfg->max_consecutive_failures == 3);
    CHECK(cfg->plugin_dll.empty());
    CHECK(cfg->lua_script.empty());
    CHECK(cfg->warnings.empty());
}

TEST_CASE("INI config reports malformed lines and invalid values with line numbers", "[runtime][config]") {
    struct Case {
        const char* text;
        const char* needle;
    };
    const Case cases[] = {
        {"[hook]\nhook_mode = dx11\njust words\n", "line 3"},
        {"[net\nport=1\n", "malformed section header"},
        {"[]\n", "line 1"},
        {"[net]\nport = 70000\n[hook]\nhook_mode=dx11\n", "out of range"},
        {"[net]\nport = 12ab\n[hook]\nhook_mode=dx11\n", "unsigned integer"},
        {"[net]\nbackend = udp\n", "enet|steam"},
        {"[net]\nrole = server\n", "host|client"},
        {"[net]\npump_on_game_thread = maybe\n", "boolean"},
        {"[net]\ntransition_timeout_ms = 5\n", "out of range"},
        {"[hook]\nhook_mode = vulkan\n", "generic_tick|dx11"},
        {"[hook]\nhook_mode = generic_tick\nhook_pattern = 4G 8B\n", "hook_pattern"},
        {"[hook]\nhook_mode=dx11\nhook_symbol = \"tick\n", "unterminated"},
        {"[runtime]\nport = 1\n", "does not belong"},
        {"[hook]\nhook_mode = generic_tick\n", "hook_symbol or hook_pattern"},
        {"[net]\nrole = client\nconnect = localhost\n[hook]\nhook_mode=dx11\n", "host:port"},
        {"[net]\nrole = client\nconnect =\n[hook]\nhook_mode=dx11\n", "requires 'connect'"},
    };
    for (const Case& c : cases) {
        INFO(c.text);
        auto cfg = parse_runtime_config(c.text);
        REQUIRE_FALSE(cfg);
        CHECK(cfg.code() == ErrorCode::InvalidArgument);
        CHECK(contains(cfg.error().message, c.needle));
    }
}

TEST_CASE("Config file loading and VESPERA_CONFIG resolution", "[runtime][config]") {
    const fs::path dir = temp_dir("config");
    CHECK(load_runtime_config(dir / "missing.ini").code() == ErrorCode::NotFound);

    write_file(dir / "vespera.ini", "[hook]\nhook_mode = dx11\n[script]\nlua_script = a.lua\n");
    auto cfg = load_runtime_config(dir / "vespera.ini");
    REQUIRE(cfg);
    CHECK(cfg->source_path == dir / "vespera.ini");
    CHECK(cfg->lua_script == (dir / "a.lua").lexically_normal());

    write_file(dir / "broken.ini", "[net]\nport = -1\n");
    auto broken = load_runtime_config(dir / "broken.ini");
    REQUIRE_FALSE(broken);
    CHECK(contains(broken.error().message, "broken.ini"));
    CHECK(contains(broken.error().message, "line 2"));

    ::SetEnvironmentVariableW(L"VESPERA_CONFIG", nullptr);
    CHECK(resolve_runtime_config_path(dir) == dir / "vespera.ini");
    ::SetEnvironmentVariableW(L"VESPERA_CONFIG", L"D:\\elsewhere\\host.ini");
    CHECK(resolve_runtime_config_path(dir) == fs::path("D:\\elsewhere\\host.ini"));
    ::SetEnvironmentVariableW(L"VESPERA_CONFIG", L"");
    CHECK(resolve_runtime_config_path(dir) == dir / "vespera.ini");
    ::SetEnvironmentVariableW(L"VESPERA_CONFIG", nullptr);
}

// ---------------------------------------------------------------------------
// Dx11FrameHost
// ---------------------------------------------------------------------------
TEST_CASE("Dx11FrameHost probes Present without leaving objects behind", "[runtime][dx11]") {
    auto probe = hook::Dx11FrameHost::probe_present(true);
    REQUIRE(probe);
    CHECK(probe->used_warp);
    CHECK(probe->present != 0);
    // A second probe yields the same implementation (shared dxgi code).
    auto again = hook::Dx11FrameHost::probe_present(true);
    REQUIRE(again);
    CHECK(again->present == probe->present);
}

TEST_CASE("Dx11FrameHost hooks IDXGISwapChain::Present on a WARP swap chain and detaches", "[runtime][dx11]") {
    WarpSwapChain warp;
    REQUIRE(warp.ok());
    hook::HookManager hooks;
    hook::Dx11FrameHost host(hook::Dx11FrameHostConfig{true});

    uint64_t calls = 0;
    void* last_device = nullptr;
    double max_delta = 0.0;
    uint64_t last_index = 0;
    bool in_flight_seen = false;
    REQUIRE(host.attach(hooks, [&](const hook::FrameContext& f) {
        ++calls;
        last_device = f.native_device;
        last_index = f.frame_index;
        if (f.delta_seconds > max_delta) max_delta = f.delta_seconds;
        in_flight_seen = in_flight_seen || hooks.in_flight() == 1;
    }));
    CHECK(host.attached());
    CHECK(host.used_warp());
    CHECK(hooks.active_hook_count() == 1);

    // Only one Present host per process.
    hook::Dx11FrameHost second(hook::Dx11FrameHostConfig{true});
    CHECK(second.attach(hooks, [](const hook::FrameContext&) {}).code() == ErrorCode::HookAlreadyActive);

    for (int i = 0; i < 12; ++i) {
        const HRESULT hr = warp.swap->Present(0, 0);
        CHECK(SUCCEEDED(hr));
        ::Sleep(2);
    }
    CHECK(calls == 12);
    CHECK(host.frames() == 12);
    CHECK(last_index == 11);
    CHECK(last_device == static_cast<void*>(warp.device));
    CHECK(max_delta > 0.0);
    CHECK(in_flight_seen);
    CHECK(hooks.in_flight() == 0);

    host.detach();
    CHECK_FALSE(host.attached());
    CHECK(hooks.active_hook_count() == 0);
    for (int i = 0; i < 5; ++i) CHECK(SUCCEEDED(warp.swap->Present(0, 0)));
    CHECK(calls == 12); // original Present restored

    // Re-attach after a clean detach works (dispatch slot was released).
    uint64_t calls2 = 0;
    REQUIRE(second.attach(hooks, [&](const hook::FrameContext&) { ++calls2; }));
    CHECK(SUCCEEDED(warp.swap->Present(0, 0)));
    CHECK(calls2 == 1);
    second.detach();
    host.detach(); // idempotent
}

// ---------------------------------------------------------------------------
// OpenGlFrameHost
// ---------------------------------------------------------------------------
namespace {

// Hidden window with a double-buffered WGL context made current.
struct WglWindow {
    std::wstring cls;
    HWND hwnd{nullptr};
    HDC dc{nullptr};
    HGLRC rc{nullptr};

    WglWindow() {
        cls = L"VesperaTestWgl_" + std::to_wstring(::GetCurrentProcessId());
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.style = CS_OWNDC;
        wc.lpfnWndProc = ::DefWindowProcW;
        wc.hInstance = ::GetModuleHandleW(nullptr);
        wc.lpszClassName = cls.c_str();
        ::RegisterClassExW(&wc);
        hwnd = ::CreateWindowExW(0, cls.c_str(), L"wgl", WS_OVERLAPPEDWINDOW, 0, 0, 64, 64, nullptr, nullptr,
                                 wc.hInstance, nullptr);
        if (!hwnd) return;
        dc = ::GetDC(hwnd);
        PIXELFORMATDESCRIPTOR pfd{};
        pfd.nSize = sizeof(pfd);
        pfd.nVersion = 1;
        pfd.dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER;
        pfd.iPixelType = PFD_TYPE_RGBA;
        pfd.cColorBits = 32;
        pfd.cDepthBits = 24;
        const int format = ::ChoosePixelFormat(dc, &pfd);
        if (format == 0 || !::SetPixelFormat(dc, format, &pfd)) return;
        rc = ::wglCreateContext(dc);
        if (rc) ::wglMakeCurrent(dc, rc);
    }
    ~WglWindow() {
        if (rc) {
            ::wglMakeCurrent(nullptr, nullptr);
            ::wglDeleteContext(rc);
        }
        if (dc) ::ReleaseDC(hwnd, dc);
        if (hwnd) ::DestroyWindow(hwnd);
        ::UnregisterClassW(cls.c_str(), ::GetModuleHandleW(nullptr));
    }
    WglWindow(const WglWindow&) = delete;
    WglWindow& operator=(const WglWindow&) = delete;
    [[nodiscard]] bool ok() const { return rc != nullptr; }
};

} // namespace

TEST_CASE("INI config accepts hook_mode=opengl and validates its swap symbol", "[runtime][config][opengl]") {
    auto cfg = parse_runtime_config("[hook]\nhook_mode = OpenGL\n");
    REQUIRE(cfg);
    CHECK(cfg->hook_mode == HookMode::OpenGl);
    CHECK(to_string(cfg->hook_mode) == "opengl");
    auto gdi = parse_runtime_config("[hook]\nhook_mode = opengl\nhook_symbol = SwapBuffers\n");
    REQUIRE(gdi);
    CHECK(gdi->hook_symbol == "SwapBuffers");
    CHECK(parse_runtime_config("[hook]\nhook_mode = opengl\nhook_symbol = wglSwapBuffers\n"));
    auto bad = parse_runtime_config("[hook]\nhook_mode = opengl\nhook_symbol = glFinish\n");
    REQUIRE_FALSE(bad);
    CHECK(bad.code() == ErrorCode::InvalidArgument);
    CHECK(contains(bad.error().message, "wglSwapBuffers or SwapBuffers"));
}

TEST_CASE("OpenGlFrameHost hooks wglSwapBuffers on a real WGL context and detaches", "[runtime][opengl]") {
    WglWindow gl;
    REQUIRE(gl.ok());
    auto wgl_addr = hook::OpenGlFrameHost::locate(hook::OpenGlSwapTarget::WglSwapBuffers);
    REQUIRE(wgl_addr);
    CHECK(*wgl_addr == reinterpret_cast<memory::Address>(
                           ::GetProcAddress(::GetModuleHandleW(L"opengl32.dll"), "wglSwapBuffers")));

    // wingdi.h does not declare wglSwapBuffers; call the export directly.
    const auto wgl_swap = reinterpret_cast<BOOL(WINAPI*)(HDC)>(*wgl_addr);

    hook::HookManager hooks;
    hook::OpenGlFrameHost host;
    uint64_t calls = 0;
    void* last_ctx = nullptr;
    double max_delta = 0.0;
    bool in_flight_seen = false;
    REQUIRE(host.attach(hooks, [&](const hook::FrameContext& f) {
        ++calls;
        last_ctx = f.native_device;
        if (f.delta_seconds > max_delta) max_delta = f.delta_seconds;
        in_flight_seen = in_flight_seen || hooks.in_flight() == 1;
    }));
    CHECK(host.attached());
    CHECK(host.swap_address() == *wgl_addr);
    CHECK(hooks.active_hook_count() == 1);

    hook::OpenGlFrameHost second;
    CHECK(second.attach(hooks, [](const hook::FrameContext&) {}).code() == ErrorCode::HookAlreadyActive);

    for (int i = 0; i < 8; ++i) {
        CHECK(wgl_swap(gl.dc));
        ::Sleep(2);
    }
    CHECK(calls == 8);
    // gdi32!SwapBuffers on an OpenGL pixel format dispatches into wglSwapBuffers.
    for (int i = 0; i < 4; ++i) CHECK(::SwapBuffers(gl.dc));
    CHECK(calls == 12);
    CHECK(host.frames() == 12);
    CHECK(last_ctx == static_cast<void*>(gl.rc));
    CHECK(max_delta > 0.0);
    CHECK(in_flight_seen);
    CHECK(hooks.in_flight() == 0);

    host.detach();
    CHECK_FALSE(host.attached());
    CHECK(hooks.active_hook_count() == 0);
    for (int i = 0; i < 3; ++i) CHECK(::SwapBuffers(gl.dc));
    CHECK(calls == 12);
    host.detach(); // idempotent
}

TEST_CASE("OpenGlFrameHost can hook gdi32!SwapBuffers instead", "[runtime][opengl]") {
    WglWindow gl;
    REQUIRE(gl.ok());
    hook::HookManager hooks;
    hook::OpenGlFrameHost host(hook::OpenGlFrameHostConfig{hook::OpenGlSwapTarget::Gdi32SwapBuffers});
    uint64_t calls = 0;
    REQUIRE(host.attach(hooks, [&](const hook::FrameContext&) { ++calls; }));
    CHECK(host.target() == hook::OpenGlSwapTarget::Gdi32SwapBuffers);
    for (int i = 0; i < 5; ++i) CHECK(::SwapBuffers(gl.dc));
    CHECK(calls == 5);
    host.detach();
    CHECK(hooks.active_hook_count() == 0);
    CHECK(::SwapBuffers(gl.dc));
    CHECK(calls == 5);
}

// ---------------------------------------------------------------------------
// GenericTickHost
// ---------------------------------------------------------------------------
TEST_CASE("GenericTickHost locates the loop by export or signature", "[runtime][tick]") {
    memory::LocalMemoryAccessor mem;
    auto by_symbol = hook::GenericTickHost::locate({kTargetsModule, "vsp_target_tick", ""}, mem);
    REQUIRE(by_symbol);
    CHECK(*by_symbol == reinterpret_cast<memory::Address>(
                            ::GetProcAddress(::GetModuleHandleW(L"vespera_test_targets.dll"), "vsp_target_tick")));

    // Signature built from the function's first 24 bytes.
    std::vector<std::byte> bytes(24);
    REQUIRE(mem.read_bytes(*by_symbol, bytes));
    std::string pattern;
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        char hex[4];
        std::snprintf(hex, sizeof(hex), "%02X", static_cast<unsigned>(bytes[i]));
        if (i) pattern += ' ';
        pattern += (i == 3 || i == 4) ? std::string("??") : std::string(hex);
    }
    auto by_pattern = hook::GenericTickHost::locate({kTargetsModule, "", pattern}, mem);
    REQUIRE(by_pattern);
    CHECK(*by_pattern == *by_symbol);

    // Symbol missing -> falls back to the pattern; both missing -> NotFound.
    auto fallback = hook::GenericTickHost::locate({kTargetsModule, "no_such_export", pattern}, mem);
    REQUIRE(fallback);
    CHECK(*fallback == *by_symbol);
    CHECK(hook::GenericTickHost::locate({kTargetsModule, "no_such_export", ""}, mem).code() == ErrorCode::NotFound);
    CHECK_FALSE(hook::GenericTickHost::locate({"no_such_module.dll", "vsp_target_tick", ""}, mem));
    CHECK(hook::GenericTickHost::locate({kTargetsModule, "", ""}, mem).code() == ErrorCode::InvalidArgument);
}

TEST_CASE("GenericTickHost calls the original tick, then the callback, and detaches cleanly", "[runtime][tick]") {
    memory::LocalMemoryAccessor mem;
    hook::HookManager hooks;
    hook::GenericTickHost host({kTargetsModule, "vsp_target_tick", ""}, mem);

    std::vector<long> seen_calls;
    REQUIRE(host.attach(hooks, [&](const hook::FrameContext& f) {
        CHECK(f.native_device == nullptr);
        seen_calls.push_back(vsp_target_tick_calls());
    }));
    CHECK(host.attached());
    CHECK(host.target() != 0);

    hook::GenericTickHost second({kTargetsModule, "vsp_target_tick", ""}, mem);
    CHECK(second.attach(hooks, [](const hook::FrameContext&) {}).code() == ErrorCode::HookAlreadyActive);

    const long before = vsp_target_tick_calls();
    for (int i = 0; i < 25; ++i) vsp_target_tick();
    CHECK(vsp_target_tick_calls() == before + 25);
    REQUIRE(seen_calls.size() == 25);
    // The callback runs after the original body of the same call.
    CHECK(seen_calls.front() == before + 1);
    CHECK(seen_calls.back() == before + 25);
    CHECK(host.frames() == 25);

    host.detach();
    CHECK(hooks.active_hook_count() == 0);
    for (int i = 0; i < 5; ++i) vsp_target_tick();
    CHECK(vsp_target_tick_calls() == before + 30);
    CHECK(seen_calls.size() == 25);
}

// ---------------------------------------------------------------------------
// RuntimeContext
// ---------------------------------------------------------------------------
TEST_CASE("RuntimeContext assembles, runs frames and performs the Clean Unload steps", "[runtime][context]") {
    const fs::path dir = temp_dir("context");
    write_file(dir / "tick.lua",
               "local n = 0\n"
               "vespera.on_tick(function(frame, dt)\n"
               "  n = n + 1\n"
               "  if n == 10 then vespera.log.info('lua saw 10 ticks') end\n"
               "end)\n");
    auto cfg = parse_runtime_config(generic_tick_ini(dir, "lua_script = tick.lua"), dir);
    REQUIRE(cfg);

    const long before = vsp_target_tick_calls();
    auto created = RuntimeContext::create(std::move(*cfg), test_factories());
    REQUIRE(created);
    std::unique_ptr<RuntimeContext> runtime = std::move(*created);
    CHECK_FALSE(runtime->shutdown_requested());

    for (int i = 0; i < 30; ++i) vsp_target_tick();
    RuntimeFrameStats s = runtime->frame_stats();
    CHECK(s.frames == 30);
    CHECK(s.frames_skipped == 0);
    CHECK(s.callback_us.sample_count == 30);
    CHECK(s.mean_us > 0.0);

    runtime->request_shutdown(); // step 1 only: business logic is skipped
    CHECK(runtime->shutdown_requested());
    for (int i = 0; i < 4; ++i) vsp_target_tick();
    s = runtime->frame_stats();
    CHECK(s.frames == 30);
    CHECK(s.frames_skipped == 4);

    CHECK(runtime->shutdown()); // steps 1-5, quiescent
    CHECK(runtime->shutdown()); // idempotent
    const fs::path log_path = runtime->config().log_file;
    runtime.reset(); // step 6

    for (int i = 0; i < 3; ++i) vsp_target_tick(); // unhooked, original intact
    CHECK(vsp_target_tick_calls() == before + 37);

    const std::string log = read_file(log_path);
    CHECK(contains(log, "lua: lua saw 10 ticks"));
    CHECK(contains(log, "[frame] first frame callback"));
    for (const char* step : {"[unload 1/7]", "[unload 2/7]", "[unload 3/7]", "[unload 4/7]", "[unload 5/7] quiescent=true",
                             "[unload 6/7] subsystems destroyed"}) {
        INFO(step);
        CHECK(contains(log, step));
    }
    CHECK(contains(log, "active hooks=0"));
    CHECK(contains(log, "frames=30 skipped=4"));
}

TEST_CASE("RuntimeContext start failure tears everything down and leaves the target unhooked", "[runtime][context]") {
    const fs::path dir = temp_dir("failure");
    write_file(dir / "broken.lua", "this is not lua (");
    auto bad = parse_runtime_config(generic_tick_ini(dir, "lua_script = broken.lua"), dir);
    REQUIRE(bad);
    auto failed = RuntimeContext::create(std::move(*bad), test_factories());
    REQUIRE_FALSE(failed);
    CHECK(failed.code() == ErrorCode::ScriptLoadFailed);

    auto missing_plugin = parse_runtime_config(generic_tick_ini(dir, "plugin_dll = nope.dll"), dir);
    REQUIRE(missing_plugin);
    CHECK_FALSE(RuntimeContext::create(std::move(*missing_plugin), test_factories()));

    RuntimeFactories no_factories;
    auto plain = parse_runtime_config(generic_tick_ini(dir, ""), dir);
    REQUIRE(plain);
    CHECK(RuntimeContext::create(*plain, no_factories).code() == ErrorCode::InvalidArgument);

    // The target was never left hooked: a fresh runtime attaches normally.
    const long before = vsp_target_tick_calls();
    auto ok_rt = RuntimeContext::create(std::move(*plain), test_factories());
    REQUIRE(ok_rt);
    vsp_target_tick();
    CHECK((*ok_rt)->frame_stats().frames == 1);
    CHECK((*ok_rt)->shutdown());
    ok_rt->reset();
    vsp_target_tick();
    CHECK(vsp_target_tick_calls() == before + 2);
}

// ---- M6: ue5_probe adapter (read-only UE5 probe) --------------------------------

namespace {

RuntimeFactories warp_dx11_factories() {
    RuntimeFactories f = test_factories();
    f.make_frame_host = [](const RuntimeConfig&, memory::IMemoryAccessor&,
                           Logger& logger) -> Result<std::unique_ptr<hook::IFrameLoopHost>> {
        return std::unique_ptr<hook::IFrameLoopHost>(
            std::make_unique<hook::Dx11FrameHost>(hook::Dx11FrameHostConfig{true}, &logger));
    };
    return f;
}

std::string dx11_ini(const fs::path& dir, const std::string& script_line) {
    return "[net]\nbackend = enet\nrole = host\nbind_address = 127.0.0.1\nport = 0\n"
           "[hook]\nhook_mode = dx11\n"
           "[script]\n" + script_line + "\n"
           "[runtime]\nlog_file = " + (dir / "runtime_{pid}.log").string() + "\nenable_hotkey = false\n";
}

struct ScopedEnv {
    std::wstring name;
    ScopedEnv(const wchar_t* n, const std::wstring& v) : name(n) { ::SetEnvironmentVariableW(n, v.c_str()); }
    ~ScopedEnv() { ::SetEnvironmentVariableW(name.c_str(), nullptr); }
    ScopedEnv(const ScopedEnv&) = delete;
    ScopedEnv& operator=(const ScopedEnv&) = delete;
};

} // namespace

TEST_CASE("ue5_probe.dll profiles the process, scans, ablates the read cache and probes Present read-only",
          "[runtime][ue5]") {
    WarpSwapChain warp;
    REQUIRE(warp.ok());
    const fs::path dir = temp_dir("ue5_probe");
    const fs::path csv = dir / "ue5_probe.csv";
    ScopedEnv env(L"VESPERA_UE5_PROBE_CSV", csv.wstring());
    auto cfg = parse_runtime_config(dx11_ini(dir, "plugin_dll = " + fs::path(VESPERA_UE5_PROBE_DLL).string()), dir);
    REQUIRE(cfg);
    auto created = RuntimeContext::create(std::move(*cfg), warp_dx11_factories());
    REQUIRE(created);
    std::unique_ptr<RuntimeContext> runtime = std::move(*created);

    // Present frames while the worker measures; the worker writes the CSV when done.
    bool measured = false;
    for (int i = 0; i < 6000 && !measured; ++i) {
        warp.swap->Present(0, 0);
        if (i % 20 == 0) measured = contains(read_file(csv), "read_cache,cached_16slot");
    }
    CHECK(measured);
    for (int i = 0; i < 30; ++i) warp.swap->Present(0, 0);

    REQUIRE(runtime->shutdown());
    const fs::path log_path = runtime->config().log_file;
    runtime.reset();
    warp.swap->Present(0, 0); // unhooked; still presents

    const std::string out = read_file(csv);
    for (const char* row : {"process,vad_region_count", "process,committed_mib", "process,image_mib", "scan,x64_prologue,scalar",
                            "scan,x64_prologue,sse2", "scan,x64_prologue,avx2", "read_cache,uncached_virtualquery",
                            "read_cache,speedup_p50", "frame,native_device_pct,,,,,,,,,,,100.000", "frame,probe_16_reads",
                            "frame,measurements,,,,,,,,,,,1,complete",
                            // module provenance (M7): dxgi from System32, no dinput8 loader in the test process
                            "process,module_dxgi,,,,,,,,,,,1,loaded,system=1 third_party=0 path=",
                            "process,module_d3d11,,,,,,,,,,,1,loaded,system=1 third_party=0",
                            "process,module_dinput8,,,,,,,,,,,0,loaded,system=0 third_party=0 path=-",
                            // negative cache + circuit breaker (M7 follow-up): defaults, nothing retired
                            "config,negative_cache_ttl_ms,,,,,,,,,,,100,ms", "config,max_consecutive_failures,,,,,,,,,,,3,",
                            "frame,cache_hit_valid,", "frame,cache_hit_negative,", "frame,cache_miss_vq,",
                            "frame,retired_addrs,,,,,,,,,,,0,addresses,active=8/8 max_consecutive_failures=3 retired=-"}) {
        INFO(row);
        CHECK(contains(out, row));
    }
    CHECK(contains(out, "consistent=1"));
    CHECK_FALSE(contains(out, "consistent=0"));
    CHECK(contains(out, "failed=0 cache_hits=2000"));
    const std::string log = read_file(log_path);
    CHECK(contains(log, "ue5_probe attached"));
    CHECK(contains(log, "ue5_probe measurements complete"));
    CHECK(contains(log, "ue5_probe detached"));
    CHECK(contains(log, "[unload 5/7] quiescent=true"));
    CHECK(contains(log, "active hooks=0"));
}

TEST_CASE("ue5_dx11_probe.lua runs its read-only Present probe and unloads", "[runtime][ue5]") {
    WarpSwapChain warp;
    REQUIRE(warp.ok());
    const fs::path dir = temp_dir("ue5_lua");
    const fs::path script = fs::path(VESPERA_PLUGINS_SOURCE_DIR) / "ue5_probe" / "ue5_dx11_probe.lua";
    auto cfg = parse_runtime_config(dx11_ini(dir, "lua_script = " + script.string()), dir);
    REQUIRE(cfg);
    auto created = RuntimeContext::create(std::move(*cfg), warp_dx11_factories());
    REQUIRE(created);
    std::unique_ptr<RuntimeContext> runtime = std::move(*created);
    for (int i = 0; i < 310; ++i) warp.swap->Present(0, 0);
    CHECK(runtime->frame_stats().frames == 310);
    REQUIRE(runtime->shutdown());
    const fs::path log_path = runtime->config().log_file;
    runtime.reset();
    const std::string log = read_file(log_path);
    CHECK(contains(log, "ue5_dx11_probe lua attached"));
    CHECK(contains(log, "ue5_dx11_probe lua frames=300"));
    CHECK(contains(log, "failures=0"));
    CHECK_FALSE(contains(log, "script error"));
}

// ---- M6: DX12 frames through the shared DXGI Present ------------------------------

TEST_CASE("Dx11FrameHost's DXGI Present hook also delivers frames from a D3D12 swap chain", "[runtime][dx12]") {
    // WARP D3D12 device + command queue + flip-model swap chain (what UE5's D3D12 RHI creates).
    IDXGIFactory4* factory = nullptr;
    REQUIRE(SUCCEEDED(::CreateDXGIFactory2(0, IID_PPV_ARGS(&factory))));
    IDXGIAdapter* warp_adapter = nullptr;
    ID3D12Device* device = nullptr;
    ID3D12CommandQueue* queue = nullptr;
    IDXGISwapChain1* swap = nullptr;
    const std::wstring cls = L"VesperaTestD3D12_" + std::to_wstring(::GetCurrentProcessId());
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = ::DefWindowProcW;
    wc.hInstance = ::GetModuleHandleW(nullptr);
    wc.lpszClassName = cls.c_str();
    ::RegisterClassExW(&wc);
    HWND hwnd = ::CreateWindowExW(0, cls.c_str(), L"d3d12", WS_OVERLAPPEDWINDOW, 0, 0, 64, 64, nullptr, nullptr,
                                  wc.hInstance, nullptr);
    REQUIRE(hwnd != nullptr);
    bool ready = SUCCEEDED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp_adapter))) &&
                 SUCCEEDED(::D3D12CreateDevice(warp_adapter, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
    if (ready) {
        D3D12_COMMAND_QUEUE_DESC qd{};
        qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        ready = SUCCEEDED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)));
    }
    if (ready) {
        DXGI_SWAP_CHAIN_DESC1 d{};
        d.Width = 64;
        d.Height = 64;
        d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        d.SampleDesc.Count = 1;
        d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        d.BufferCount = 2;
        d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        ready = SUCCEEDED(factory->CreateSwapChainForHwnd(queue, hwnd, &d, nullptr, nullptr, &swap));
    }
    REQUIRE(ready);

    {
        hook::HookManager hooks;
        hook::Dx11FrameHost host(hook::Dx11FrameHostConfig{true});
        uint64_t calls = 0;
        uint64_t with_device = 0;
        REQUIRE(host.attach(hooks, [&](const hook::FrameContext& f) {
            ++calls;
            if (f.native_device != nullptr) ++with_device;
        }));
        for (int i = 0; i < 12; ++i) CHECK(SUCCEEDED(swap->Present(0, 0)));
        CHECK(calls == 12);
        CHECK(with_device == 0); // a D3D12 swap chain has no ID3D11Device
        host.detach();
        CHECK(hooks.active_hook_count() == 0);
        CHECK(SUCCEEDED(swap->Present(0, 0))); // unhooked, still presents
        CHECK(calls == 12);
    }

    swap->Release();
    queue->Release();
    device->Release();
    warp_adapter->Release();
    factory->Release();
    ::DestroyWindow(hwnd);
    ::UnregisterClassW(cls.c_str(), ::GetModuleHandleW(nullptr));
}

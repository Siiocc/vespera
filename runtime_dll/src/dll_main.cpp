// Vespera - vespera_runtime.dll entry point (SPEC.md section 4.2).
//
// DllMain(DLL_PROCESS_ATTACH) does exactly two things under the Loader Lock:
// DisableThreadLibraryCalls and a Win32 CreateThread of bootstrap_thread_proc
// (handle closed immediately). No std::thread, logging, networking, config
// or plugin loading happens there.
//
// The bootstrap thread owns the only RuntimeContext (a std::unique_ptr on its
// stack frame), builds it from the INI configuration, then waits for one of
// two Clean Unload triggers:
//   * named manual-reset event  Local\VesperaShutdown_<pid>
//     (vespera_injector.exe --unload, automation);
//   * VK_END held down, when [runtime] enable_hotkey = true.
// It then runs the 7-step Clean Unload: RuntimeContext::shutdown() (steps
// 1-5), destruction of the context (step 6) and FreeLibraryAndExitThread
// (step 7). If the quiescent barrier was not reached the module is left
// mapped on purpose (ExitThread) - leaking is safe, unmapping code that a
// thread may still execute is not.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "vespera/core/runtime.hpp"
#include "vespera/hook/dx11_frame_host.hpp"
#include "vespera/hook/generic_tick_host.hpp"
#include "vespera/hook/opengl_frame_host.hpp"
#include "vespera/net/enet_transport.hpp"
#if defined(VESPERA_HAS_STEAM)
#include "vespera/net/steam_p2p_transport.hpp"
#endif

#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <utility>

namespace {

namespace fs = std::filesystem;

fs::path module_file(HMODULE module) {
    std::wstring buffer(MAX_PATH, L'\0');
    for (;;) {
        const DWORD n = ::GetModuleFileNameW(module, buffer.data(), static_cast<DWORD>(buffer.size()));
        if (n == 0) return {};
        if (n < buffer.size()) {
            buffer.resize(n);
            return fs::path(buffer);
        }
        buffer.resize(buffer.size() * 2);
    }
}

// Startup failures happen before a log file exists: append them to
// <dll dir>\vespera_bootstrap_<pid>.log and the debugger output.
void report_bootstrap_error(const fs::path& dir, const std::string& message) noexcept {
    try {
        const std::string line = "[vespera bootstrap] pid " + std::to_string(::GetCurrentProcessId()) + ": " + message;
        ::OutputDebugStringA((line + "\n").c_str());
        std::ofstream out(dir / ("vespera_bootstrap_" + std::to_string(::GetCurrentProcessId()) + ".log"),
                          std::ios::app);
        out << line << '\n';
    } catch (...) {
    }
}

vespera::RuntimeFactories make_factories() {
    vespera::RuntimeFactories f;
    f.make_transport = [](const vespera::RuntimeConfig& cfg,
                          vespera::Logger& logger) -> vespera::Result<std::unique_ptr<vespera::net::ITransport>> {
        vespera::net::TransportConfig tc;
        tc.bind_address = cfg.bind_address;
        tc.port = cfg.port;
        tc.steam_app_id = cfg.steam_app_id;
        tc.pump_on_game_thread = cfg.pump_on_game_thread;
        if (cfg.backend == vespera::NetBackendKind::Enet) {
            return std::unique_ptr<vespera::net::ITransport>(
                std::make_unique<vespera::net::EnetTransport>(&logger, tc));
        }
#if defined(VESPERA_HAS_STEAM)
        return std::unique_ptr<vespera::net::ITransport>(
            std::make_unique<vespera::net::SteamP2PTransport>(&logger, tc));
#else
        return vespera::make_error(vespera::ErrorCode::NotFound,
                                   "backend=steam but this vespera_runtime.dll was built without the Steamworks "
                                   "SDK (configure with STEAMWORKS_SDK_DIR)");
#endif
    };
    f.make_frame_host = [](const vespera::RuntimeConfig& cfg, vespera::memory::IMemoryAccessor& memory,
                           vespera::Logger& logger) -> vespera::Result<std::unique_ptr<vespera::hook::IFrameLoopHost>> {
        if (cfg.hook_mode == vespera::HookMode::Dx11) {
            return std::unique_ptr<vespera::hook::IFrameLoopHost>(
                std::make_unique<vespera::hook::Dx11FrameHost>(vespera::hook::Dx11FrameHostConfig{}, &logger));
        }
        if (cfg.hook_mode == vespera::HookMode::OpenGl) {
            vespera::hook::OpenGlFrameHostConfig oc;
            oc.target = cfg.hook_symbol == "SwapBuffers" ? vespera::hook::OpenGlSwapTarget::Gdi32SwapBuffers
                                                         : vespera::hook::OpenGlSwapTarget::WglSwapBuffers;
            return std::unique_ptr<vespera::hook::IFrameLoopHost>(
                std::make_unique<vespera::hook::OpenGlFrameHost>(oc, &logger));
        }
        vespera::hook::GenericTickConfig gc{cfg.hook_module, cfg.hook_symbol, cfg.hook_pattern};
        return std::unique_ptr<vespera::hook::IFrameLoopHost>(
            std::make_unique<vespera::hook::GenericTickHost>(std::move(gc), memory, &logger));
    };
    return f;
}

// Returns true when the module may be unmapped (FreeLibraryAndExitThread).
bool run_runtime(HMODULE self) noexcept {
    fs::path dir;
    HANDLE shutdown_event = nullptr;
    std::unique_ptr<vespera::RuntimeContext> runtime; // the one owner
    bool may_unload = true;
    try {
        dir = module_file(self).parent_path();
        const std::wstring event_name = L"Local\\VesperaShutdown_" + std::to_wstring(::GetCurrentProcessId());
        // Create-or-open: an unload requested before we got here is honoured.
        shutdown_event = ::CreateEventW(nullptr, TRUE, FALSE, event_name.c_str());

        const fs::path config_path = vespera::resolve_runtime_config_path(dir);
        auto config = vespera::load_runtime_config(config_path);
        if (!config) {
            report_bootstrap_error(dir, "config: " + config.error().message);
        } else {
            auto created = vespera::RuntimeContext::create(std::move(*config), make_factories());
            if (!created) {
                report_bootstrap_error(dir, "runtime start failed: " + created.error().message);
            } else {
                runtime = std::move(*created);
            }
        }

        if (runtime) {
            const bool hotkey = runtime->config().enable_hotkey;
            runtime->logger().info("[bootstrap] waiting for Clean Unload trigger (event Local\\VesperaShutdown_{}{})",
                                   ::GetCurrentProcessId(), hotkey ? ", END hotkey" : "");
            const char* trigger = "named event";
            for (;;) {
                const DWORD w = shutdown_event ? ::WaitForSingleObject(shutdown_event, 50) : WAIT_TIMEOUT;
                if (w == WAIT_OBJECT_0) break;
                if (!shutdown_event) ::Sleep(50);
                if (hotkey && (::GetAsyncKeyState(VK_END) & 0x8000) != 0) {
                    trigger = "END hotkey";
                    break;
                }
            }
            runtime->logger().info("[bootstrap] Clean Unload triggered by {}", trigger);
            may_unload = runtime->shutdown(); // steps 1-5
            runtime.reset();                  // step 6 (destroy subsystems, flush log)
        }
    } catch (...) {
        // Only reachable before / around the runtime: if one exists it may be
        // half torn down, so keep the code mapped.
        may_unload = runtime == nullptr;
        if (runtime) (void)runtime.release();
        report_bootstrap_error(dir, "unexpected exception in bootstrap thread");
    }
    if (shutdown_event) ::CloseHandle(shutdown_event);
    return may_unload;
}

DWORD WINAPI bootstrap_thread_proc(LPVOID param) {
    const HMODULE self = static_cast<HMODULE>(param);
    if (run_runtime(self)) {
        ::FreeLibraryAndExitThread(self, 0); // step 7
    }
    ::ExitThread(1); // module intentionally stays loaded
}

} // namespace

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID /*reserved*/) {
    if (reason == DLL_PROCESS_ATTACH) {
        ::DisableThreadLibraryCalls(module);
        HANDLE thread = ::CreateThread(nullptr, 0, &bootstrap_thread_proc, module, 0, nullptr);
        if (thread == nullptr) return FALSE;
        ::CloseHandle(thread);
    }
    return TRUE;
}

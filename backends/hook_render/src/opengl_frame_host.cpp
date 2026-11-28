#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "vespera/hook/opengl_frame_host.hpp"

#include "vespera/hook/hook_manager.hpp"

#include <atomic>
#include <string>
#include <utility>

namespace vespera::hook {

using SwapFn = BOOL(WINAPI*)(HDC);
using GetCurrentContextFn = HGLRC(WINAPI*)();

std::string_view to_string(OpenGlSwapTarget t) noexcept {
    return t == OpenGlSwapTarget::Gdi32SwapBuffers ? "gdi32!SwapBuffers" : "opengl32!wglSwapBuffers";
}

struct OpenGlFrameHost::State {
    HookManager* hooks{nullptr};
    FrameCallback callback;
    InlineHookHandle handle;
    std::atomic<void*> original{nullptr};
    std::atomic<bool> detaching{false};
    std::atomic<uint64_t> frames{0};
    GetCurrentContextFn get_current_context{nullptr};
    HMODULE owned_module{nullptr}; // opengl32 reference taken by locate()
    uint64_t frame_index{0};       // swapping thread only
    int64_t last_qpc{0};
    double qpc_to_seconds{0.0};
};

namespace {

// The single permitted piece of process state: routes the swap detour to the
// attached host.
std::atomic<OpenGlFrameHost::State*> g_swap_dispatch{nullptr};

void* wait_original(const OpenGlFrameHost::State& s) noexcept {
    void* orig = s.original.load(std::memory_order_acquire);
    for (uint32_t spin = 0; orig == nullptr; ++spin) {
        if ((spin & 63u) == 63u) ::SwitchToThread(); else YieldProcessor();
        orig = s.original.load(std::memory_order_acquire);
    }
    return orig;
}

BOOL WINAPI swap_detour(HDC dc) {
    OpenGlFrameHost::State* s = g_swap_dispatch.load(std::memory_order_acquire);
    if (s == nullptr) return TRUE; // unreachable while the hook is installed
    auto guard = s->hooks->enter();
    const auto original = reinterpret_cast<SwapFn>(wait_original(*s));
    if (!s->detaching.load(std::memory_order_acquire)) {
        LARGE_INTEGER now{};
        ::QueryPerformanceCounter(&now);
        FrameContext ctx;
        ctx.frame_index = s->frame_index++;
        ctx.delta_seconds =
            s->last_qpc != 0 ? static_cast<double>(now.QuadPart - s->last_qpc) * s->qpc_to_seconds : 0.0;
        s->last_qpc = now.QuadPart;
        ctx.native_device = s->get_current_context ? static_cast<void*>(s->get_current_context()) : nullptr;
        try {
            if (s->callback) s->callback(ctx);
        } catch (...) {
            // never unwind into the renderer
        }
        s->frames.fetch_add(1, std::memory_order_relaxed);
    }
    return original(dc);
}

} // namespace

OpenGlFrameHost::OpenGlFrameHost(OpenGlFrameHostConfig config, Logger* logger) : config_(config), logger_(logger) {}

OpenGlFrameHost::~OpenGlFrameHost() { detach(); }

Result<memory::Address> OpenGlFrameHost::locate(OpenGlSwapTarget target, void** loaded_module) {
    if (loaded_module) *loaded_module = nullptr;
    const wchar_t* module_name = target == OpenGlSwapTarget::Gdi32SwapBuffers ? L"gdi32.dll" : L"opengl32.dll";
    const char* symbol = target == OpenGlSwapTarget::Gdi32SwapBuffers ? "SwapBuffers" : "wglSwapBuffers";
    HMODULE module = ::GetModuleHandleW(module_name);
    if (module == nullptr) {
        module = ::LoadLibraryW(module_name);
        if (module == nullptr) {
            return make_error(ErrorCode::NotFound, "cannot load " + std::string(to_string(target)) +
                                                       " module (win32 error " + std::to_string(::GetLastError()) + ")");
        }
        if (loaded_module) {
            *loaded_module = module;
        } else {
            ::FreeLibrary(module); // caller only wanted the address of an unmapped module
            return make_error(ErrorCode::NotFound, std::string(to_string(target)) + " module is not loaded");
        }
    }
    const auto proc = ::GetProcAddress(module, symbol);
    if (proc == nullptr) {
        if (loaded_module && *loaded_module) {
            ::FreeLibrary(module);
            *loaded_module = nullptr;
        }
        return make_error(ErrorCode::NotFound, std::string("export ") + symbol + " not found");
    }
    return reinterpret_cast<memory::Address>(proc);
}

Result<void> OpenGlFrameHost::attach(HookManager& hooks, FrameCallback on_frame) {
    if (state_) return make_error(ErrorCode::HookAlreadyActive, "OpenGlFrameHost already attached");
    if (!on_frame) return make_error(ErrorCode::InvalidArgument, "frame callback is empty");

    auto state = std::make_unique<State>();
    void* owned = nullptr;
    auto target = locate(config_.target, &owned);
    if (!target) return target.error();
    state->owned_module = static_cast<HMODULE>(owned);
    state->hooks = &hooks;
    state->callback = std::move(on_frame);
    if (HMODULE gl = ::GetModuleHandleW(L"opengl32.dll")) {
        state->get_current_context =
            reinterpret_cast<GetCurrentContextFn>(reinterpret_cast<void*>(::GetProcAddress(gl, "wglGetCurrentContext")));
    }
    LARGE_INTEGER freq{};
    ::QueryPerformanceFrequency(&freq);
    state->qpc_to_seconds = 1.0 / static_cast<double>(freq.QuadPart);

    auto release_module = [&state] {
        if (state->owned_module) ::FreeLibrary(state->owned_module);
        state->owned_module = nullptr;
    };
    State* expected = nullptr;
    if (!g_swap_dispatch.compare_exchange_strong(expected, state.get(), std::memory_order_acq_rel)) {
        release_module();
        return make_error(ErrorCode::HookAlreadyActive, "another OpenGlFrameHost is attached in this process");
    }
    auto handle = hooks.create_inline(*target, reinterpret_cast<void*>(&swap_detour));
    if (!handle) {
        g_swap_dispatch.store(nullptr, std::memory_order_release);
        release_module();
        return handle.error();
    }
    state->original.store(handle->original_trampoline(), std::memory_order_release);
    state->handle = std::move(*handle);
    state_ = std::move(state);
    if (logger_) logger_->info("OpenGlFrameHost hooked {} at {:#x}", to_string(config_.target), *target);
    return ok();
}

void OpenGlFrameHost::detach() {
    if (!state_) return;
    State& s = *state_;
    if (s.handle.valid()) {
        s.detaching.store(true, std::memory_order_release);
        if (auto r = s.handle.disable(); !r && logger_) {
            logger_->warn("OpenGlFrameHost: disable failed: {}", r.error().message);
        }
        ::Sleep(5);
        if (!s.hooks->wait_until_quiescent(2000)) {
            if (logger_) logger_->critical("OpenGlFrameHost: swap detour still running after 2000 ms; leaking state");
            (void)state_.release();
            return;
        }
    }
    State* expected = &s;
    g_swap_dispatch.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel);
    s.handle.reset();
    if (s.owned_module) ::FreeLibrary(s.owned_module);
    if (logger_) logger_->info("OpenGlFrameHost detached after {} frames", s.frames.load());
    state_.reset();
}

bool OpenGlFrameHost::attached() const noexcept { return state_ != nullptr && state_->handle.active(); }
memory::Address OpenGlFrameHost::swap_address() const noexcept { return state_ ? state_->handle.target() : 0; }
uint64_t OpenGlFrameHost::frames() const noexcept {
    return state_ ? state_->frames.load(std::memory_order_relaxed) : 0;
}

} // namespace vespera::hook

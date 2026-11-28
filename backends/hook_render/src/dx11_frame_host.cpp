#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <d3d11.h>
#include <dxgi.h>

#include "vespera/hook/dx11_frame_host.hpp"

#include "vespera/hook/hook_manager.hpp"

#include <atomic>
#include <string>
#include <utility>

namespace vespera::hook {

using PresentFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
inline constexpr std::size_t kPresentVtableSlot = 8; // IUnknown(3) + IDXGIObject(4) + GetDevice(1) -> Present

struct Dx11FrameHost::State {
    HookManager* hooks{nullptr};
    FrameCallback callback;
    InlineHookHandle handle;
    std::atomic<void*> original{nullptr};
    std::atomic<bool> detaching{false};
    std::atomic<uint64_t> frames{0};
    uint64_t frame_index{0}; // render thread only
    int64_t last_qpc{0};
    double qpc_to_seconds{0.0};
};

namespace {

// The single permitted piece of process state: routes the Present detour to
// the attached host.
std::atomic<Dx11FrameHost::State*> g_present_dispatch{nullptr};

template <typename T>
void safe_release(T*& p) noexcept {
    if (p != nullptr) {
        p->Release();
        p = nullptr;
    }
}

void* wait_original(const Dx11FrameHost::State& s) noexcept {
    void* orig = s.original.load(std::memory_order_acquire);
    for (uint32_t spin = 0; orig == nullptr; ++spin) {
        if ((spin & 63u) == 63u) ::SwitchToThread(); else YieldProcessor();
        orig = s.original.load(std::memory_order_acquire);
    }
    return orig;
}

HRESULT STDMETHODCALLTYPE present_detour(IDXGISwapChain* swap_chain, UINT sync_interval, UINT flags) {
    Dx11FrameHost::State* s = g_present_dispatch.load(std::memory_order_acquire);
    if (s == nullptr) return S_OK; // unreachable while the hook is installed
    auto guard = s->hooks->enter();
    const auto original = reinterpret_cast<PresentFn>(wait_original(*s));

    if (!s->detaching.load(std::memory_order_acquire)) {
        LARGE_INTEGER now{};
        ::QueryPerformanceCounter(&now);
        FrameContext ctx;
        ctx.frame_index = s->frame_index++;
        ctx.delta_seconds =
            s->last_qpc != 0 ? static_cast<double>(now.QuadPart - s->last_qpc) * s->qpc_to_seconds : 0.0;
        s->last_qpc = now.QuadPart;
        ID3D11Device* device = nullptr;
        if (swap_chain != nullptr &&
            SUCCEEDED(swap_chain->GetDevice(__uuidof(ID3D11Device), reinterpret_cast<void**>(&device))) &&
            device != nullptr) {
            device->Release(); // the swap chain keeps the device alive for this call
        }
        ctx.native_device = device;
        try {
            if (s->callback) s->callback(ctx);
        } catch (...) {
            // never unwind into the renderer
        }
        s->frames.fetch_add(1, std::memory_order_relaxed);
    }
    return original(swap_chain, sync_interval, flags);
}

// RAII for the temporary probe window + class.
class ProbeWindow {
public:
    ProbeWindow() {
        instance_ = ::GetModuleHandleW(nullptr);
        LARGE_INTEGER qpc{};
        ::QueryPerformanceCounter(&qpc);
        class_name_ = L"VesperaDx11Probe_" + std::to_wstring(::GetCurrentProcessId()) + L"_" +
                      std::to_wstring(::GetCurrentThreadId()) + L"_" + std::to_wstring(qpc.QuadPart);
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.style = CS_HREDRAW | CS_VREDRAW;
        wc.lpfnWndProc = ::DefWindowProcW;
        wc.hInstance = instance_;
        wc.lpszClassName = class_name_.c_str();
        if (::RegisterClassExW(&wc) == 0) return;
        registered_ = true;
        hwnd_ = ::CreateWindowExW(0, class_name_.c_str(), L"Vespera DX11 probe", WS_OVERLAPPEDWINDOW, 0, 0, 64, 64,
                                  nullptr, nullptr, instance_, nullptr); // never shown
    }
    ~ProbeWindow() { close(); }
    ProbeWindow(const ProbeWindow&) = delete;
    ProbeWindow& operator=(const ProbeWindow&) = delete;

    void close() noexcept {
        if (hwnd_ != nullptr) {
            ::DestroyWindow(hwnd_);
            hwnd_ = nullptr;
        }
        if (registered_) {
            ::UnregisterClassW(class_name_.c_str(), instance_);
            registered_ = false;
        }
    }
    [[nodiscard]] HWND hwnd() const noexcept { return hwnd_; }

private:
    HINSTANCE instance_{nullptr};
    std::wstring class_name_;
    bool registered_{false};
    HWND hwnd_{nullptr};
};

} // namespace

Dx11FrameHost::Dx11FrameHost(Dx11FrameHostConfig config, Logger* logger) : config_(config), logger_(logger) {}

Dx11FrameHost::~Dx11FrameHost() { detach(); }

Result<Dx11PresentProbe> Dx11FrameHost::probe_present(bool force_warp) {
    try {
        ProbeWindow window;
        if (window.hwnd() == nullptr) {
            return make_error(ErrorCode::InternalError,
                              "probe window creation failed (win32 error " + std::to_string(::GetLastError()) + ")");
        }
        DXGI_SWAP_CHAIN_DESC desc{};
        desc.BufferCount = 1;
        desc.BufferDesc.Width = 64;
        desc.BufferDesc.Height = 64;
        desc.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        desc.OutputWindow = window.hwnd();
        desc.SampleDesc.Count = 1;
        desc.Windowed = TRUE;
        desc.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

        const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0};
        IDXGISwapChain* swap_chain = nullptr;
        ID3D11Device* device = nullptr;
        ID3D11DeviceContext* context = nullptr;
        HRESULT hr = E_FAIL;
        bool warp = force_warp;
        if (!force_warp) {
            hr = ::D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, levels,
                                                 static_cast<UINT>(std::size(levels)), D3D11_SDK_VERSION, &desc,
                                                 &swap_chain, &device, nullptr, &context);
        }
        if (FAILED(hr)) {
            warp = true;
            hr = ::D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, levels,
                                                 static_cast<UINT>(std::size(levels)), D3D11_SDK_VERSION, &desc,
                                                 &swap_chain, &device, nullptr, &context);
        }
        if (FAILED(hr) || swap_chain == nullptr) {
            safe_release(context);
            safe_release(device);
            safe_release(swap_chain);
            return make_error(ErrorCode::HookInstallFailed,
                              "D3D11CreateDeviceAndSwapChain failed (hr=" + std::to_string(static_cast<long>(hr)) + ")");
        }
        void** vtable = *reinterpret_cast<void***>(swap_chain);
        Dx11PresentProbe probe;
        probe.present = reinterpret_cast<memory::Address>(vtable[kPresentVtableSlot]);
        probe.used_warp = warp;
        // Tear everything down before anything gets hooked.
        safe_release(context);
        safe_release(device);
        safe_release(swap_chain);
        window.close();
        if (probe.present == 0) return make_error(ErrorCode::NotFound, "Present vtable slot is null");
        return probe;
    } catch (...) {
        return make_error(ErrorCode::InternalError, "DX11 probe failed");
    }
}

Result<void> Dx11FrameHost::attach(HookManager& hooks, FrameCallback on_frame) {
    if (state_) return make_error(ErrorCode::HookAlreadyActive, "Dx11FrameHost already attached");
    if (!on_frame) return make_error(ErrorCode::InvalidArgument, "frame callback is empty");
    auto probe = probe_present(config_.force_warp);
    if (!probe) return probe.error();
    used_warp_ = probe->used_warp;

    auto state = std::make_unique<State>();
    state->hooks = &hooks;
    state->callback = std::move(on_frame);
    LARGE_INTEGER freq{};
    ::QueryPerformanceFrequency(&freq);
    state->qpc_to_seconds = 1.0 / static_cast<double>(freq.QuadPart);

    State* expected = nullptr;
    if (!g_present_dispatch.compare_exchange_strong(expected, state.get(), std::memory_order_acq_rel)) {
        return make_error(ErrorCode::HookAlreadyActive, "another Dx11FrameHost is attached in this process");
    }
    auto handle = hooks.create_inline(probe->present, reinterpret_cast<void*>(&present_detour));
    if (!handle) {
        g_present_dispatch.store(nullptr, std::memory_order_release);
        return handle.error();
    }
    state->original.store(handle->original_trampoline(), std::memory_order_release);
    state->handle = std::move(*handle);
    state_ = std::move(state);
    if (logger_) {
        logger_->info("Dx11FrameHost hooked IDXGISwapChain::Present at {:#x} (probe driver: {})", probe->present,
                      used_warp_ ? "WARP" : "hardware");
    }
    return ok();
}

void Dx11FrameHost::detach() {
    if (!state_) return;
    State& s = *state_;
    if (s.handle.valid()) {
        s.detaching.store(true, std::memory_order_release);
        if (auto r = s.handle.disable(); !r && logger_) {
            logger_->warn("Dx11FrameHost: disable failed: {}", r.error().message);
        }
        ::Sleep(5);
        if (!s.hooks->wait_until_quiescent(2000)) {
            if (logger_) logger_->critical("Dx11FrameHost: Present detour still running after 2000 ms; leaking state");
            (void)state_.release();
            return;
        }
    }
    State* expected = &s;
    g_present_dispatch.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel);
    s.handle.reset();
    if (logger_) logger_->info("Dx11FrameHost detached after {} frames", s.frames.load());
    state_.reset();
}

bool Dx11FrameHost::attached() const noexcept { return state_ != nullptr && state_->handle.active(); }
memory::Address Dx11FrameHost::present_address() const noexcept { return state_ ? state_->handle.target() : 0; }
uint64_t Dx11FrameHost::frames() const noexcept {
    return state_ ? state_->frames.load(std::memory_order_relaxed) : 0;
}

} // namespace vespera::hook

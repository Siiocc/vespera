#pragma once
// Vespera - Dx11FrameHost: IFrameLoopHost on IDXGISwapChain::Present.
//
// attach():
//   1. registers a hidden window class with a unique name and creates a dummy
//      HWND;
//   2. D3D11CreateDeviceAndSwapChain on that window (hardware driver, falling
//      back to D3D_DRIVER_TYPE_WARP so headless / CI machines work; force_warp
//      skips the hardware attempt);
//   3. reads the real Present address from vtable slot 8 of the swap chain;
//   4. releases the swap chain, context and device, destroys the window and
//      unregisters the class - BEFORE any hook exists;
//   5. inline-hooks Present through HookManager::create_inline.
// The detour holds `hooks.enter()` (InFlightGuard) for its whole duration,
// computes frame_index / delta_seconds, passes the swap chain's ID3D11Device
// (GetDevice + immediate Release; the swap chain keeps it alive) as
// FrameContext::native_device, invokes the callback, then calls the original
// Present. Swap chains of every device in the process share the hooked code.
//
// One atomic dispatch pointer routes the detour to the attached host; at most
// one Dx11FrameHost is attached per process. It is cleared in detach() only
// after the hook was removed and the quiescent barrier passed.

#include "vespera/core/log.hpp"
#include "vespera/core/result.hpp"
#include "vespera/hook/frame_loop.hpp"

#include <cstdint>
#include <memory>

namespace vespera::hook {

struct Dx11FrameHostConfig {
    bool force_warp{false}; // probe with the WARP software rasterizer only
};

struct Dx11PresentProbe {
    memory::Address present{0}; // IDXGISwapChain::Present implementation
    bool used_warp{false};
};

class Dx11FrameHost final : public IFrameLoopHost {
public:
    explicit Dx11FrameHost(Dx11FrameHostConfig config = {}, Logger* logger = nullptr);
    ~Dx11FrameHost() override; // detach()
    Dx11FrameHost(const Dx11FrameHost&) = delete;
    Dx11FrameHost& operator=(const Dx11FrameHost&) = delete;

    // Steps 1-4 only (no hook). All temporary objects are released on return.
    [[nodiscard]] static Result<Dx11PresentProbe> probe_present(bool force_warp);

    [[nodiscard]] Result<void> attach(HookManager& hooks, FrameCallback on_frame) override;
    void detach() override;

    [[nodiscard]] bool attached() const noexcept;
    [[nodiscard]] memory::Address present_address() const noexcept;
    [[nodiscard]] bool used_warp() const noexcept { return used_warp_; }
    [[nodiscard]] uint64_t frames() const noexcept; // callbacks delivered so far

    struct State;

private:
    Dx11FrameHostConfig config_;
    Logger* logger_;
    bool used_warp_{false};
    std::unique_ptr<State> state_;
};

} // namespace vespera::hook

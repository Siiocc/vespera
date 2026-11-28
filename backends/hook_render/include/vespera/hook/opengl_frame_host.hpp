#pragma once
// Vespera - OpenGlFrameHost: IFrameLoopHost on the WGL buffer swap of
// OpenGL renderers (e.g. Godot 4.x --rendering-driver opengl3).
//
// Hook point (OpenGlSwapTarget):
//   * WglSwapBuffers (default): opengl32.dll!wglSwapBuffers. gdi32's
//     SwapBuffers() on an OpenGL pixel format dispatches into it, so it sees
//     both direct wglSwapBuffers callers and SwapBuffers() callers
//     (test_runtime checks both paths; on Godot 4.3-stable with
//     --rendering-driver opengl3 it delivers one callback per rendered frame).
//   * Gdi32SwapBuffers: gdi32.dll!SwapBuffers (resolves the gdi32full
//     forwarder), for renderers that bypass opengl32's export.
// opengl32.dll is taken from the process (GetModuleHandleW) and loaded with
// LoadLibraryW only if it is not mapped yet; that reference is released
// after detach().
//
// Detour: InFlightGuard for the whole call -> FrameCallback (frame_index,
// delta_seconds, native_device = current HGLRC on the swapping thread, or
// nullptr) -> original swap. Same single-dispatch-pointer rule as the other
// hosts: one OpenGlFrameHost per process; the pointer is cleared only after
// the hook was disabled and the quiescent barrier passed.

#include "vespera/core/log.hpp"
#include "vespera/core/result.hpp"
#include "vespera/hook/frame_loop.hpp"

#include <cstdint>
#include <memory>
#include <string_view>

namespace vespera::hook {

enum class OpenGlSwapTarget : uint8_t { WglSwapBuffers, Gdi32SwapBuffers };

[[nodiscard]] std::string_view to_string(OpenGlSwapTarget t) noexcept;

struct OpenGlFrameHostConfig {
    OpenGlSwapTarget target{OpenGlSwapTarget::WglSwapBuffers};
};

class OpenGlFrameHost final : public IFrameLoopHost {
public:
    explicit OpenGlFrameHost(OpenGlFrameHostConfig config = {}, Logger* logger = nullptr);
    ~OpenGlFrameHost() override; // detach()
    OpenGlFrameHost(const OpenGlFrameHost&) = delete;
    OpenGlFrameHost& operator=(const OpenGlFrameHost&) = delete;

    // Address of the configured swap function (loads opengl32 if needed;
    // `loaded_module` receives an HMODULE the caller must FreeLibrary, or null).
    [[nodiscard]] static Result<memory::Address> locate(OpenGlSwapTarget target, void** loaded_module = nullptr);

    [[nodiscard]] Result<void> attach(HookManager& hooks, FrameCallback on_frame) override;
    void detach() override;

    [[nodiscard]] bool attached() const noexcept;
    [[nodiscard]] memory::Address swap_address() const noexcept;
    [[nodiscard]] OpenGlSwapTarget target() const noexcept { return config_.target; }
    [[nodiscard]] uint64_t frames() const noexcept; // callbacks delivered so far

    struct State;

private:
    OpenGlFrameHostConfig config_;
    Logger* logger_;
    std::unique_ptr<State> state_;
};

} // namespace vespera::hook

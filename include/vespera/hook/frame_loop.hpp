#pragma once
// Vespera - frame / game-loop attachment abstraction.
// M1 ships the interface only; concrete hosts (DX11 Present, generic tick,
// Unity PlayerLoop) arrive with the render backends in M4.

#include "vespera/core/result.hpp"
#include "vespera/hook/hook_manager.hpp"

#include <cstdint>
#include <functional>

namespace vespera::hook {

struct FrameContext {
    uint64_t frame_index{0};
    double delta_seconds{0.0};
    void* native_device{nullptr}; // e.g. ID3D11Device*, nullptr for non-render hooks
};

using FrameCallback = std::function<void(const FrameContext&)>;

class IFrameLoopHost {
public:
    virtual ~IFrameLoopHost() = default;
    [[nodiscard]] virtual Result<void> attach(HookManager& hooks, FrameCallback on_frame) = 0;
    virtual void detach() = 0;
};

} // namespace vespera::hook

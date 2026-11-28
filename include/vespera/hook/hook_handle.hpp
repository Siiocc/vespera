#pragma once
// Vespera - RAII hook handles. Destruction (or reset()) always restores the
// original code / vtable slot. Handles are move-only and may outlive the
// HookManager that created them.

#include "vespera/core/result.hpp"
#include "vespera/memory/types.hpp"

#include <cstddef>
#include <memory>

namespace vespera::hook {

namespace detail {
struct HookRegistry; // per-HookManager bookkeeping (target/slot ownership, protect lock)
}

// RAII inline (detour) hook backed by SafetyHook.
class InlineHookHandle {
public:
    InlineHookHandle() noexcept;
    ~InlineHookHandle();
    InlineHookHandle(InlineHookHandle&& other) noexcept;
    InlineHookHandle& operator=(InlineHookHandle&& other) noexcept;
    InlineHookHandle(const InlineHookHandle&) = delete;
    InlineHookHandle& operator=(const InlineHookHandle&) = delete;

    // True while the detour is installed and enabled.
    [[nodiscard]] bool active() const noexcept;
    // True while the handle owns a hook (enabled or temporarily disabled).
    [[nodiscard]] bool valid() const noexcept;
    [[nodiscard]] void* original_trampoline() const noexcept;
    [[nodiscard]] memory::Address target() const noexcept;

    template <typename FnPtr>
    [[nodiscard]] FnPtr original() const noexcept {
        return reinterpret_cast<FnPtr>(original_trampoline());
    }

    // Both patch with other threads frozen (see HookManager::create_inline).
    Result<void> disable(); // restore original bytes, keep trampoline
    Result<void> enable();  // re-apply the detour jump
    void reset();           // unhook completely and free the trampoline

private:
    friend class HookManager;
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// RAII single-slot vtable hook (atomic pointer swap under VirtualProtect).
class VTableHookHandle {
public:
    VTableHookHandle() = default;
    ~VTableHookHandle();
    VTableHookHandle(VTableHookHandle&&) noexcept;
    VTableHookHandle& operator=(VTableHookHandle&&) noexcept;
    VTableHookHandle(const VTableHookHandle&) = delete;
    VTableHookHandle& operator=(const VTableHookHandle&) = delete;

    [[nodiscard]] void* original_fn() const noexcept { return original_fn_; }
    [[nodiscard]] bool active() const noexcept { return vtable_slot_ != nullptr; }
    [[nodiscard]] void** slot() const noexcept { return vtable_slot_; }

    template <typename FnPtr>
    [[nodiscard]] FnPtr original() const noexcept {
        return reinterpret_cast<FnPtr>(original_fn_);
    }

    // Restores the original pointer. On success the handle is released. If the
    // slot cannot be restored - another component re-hooked it on top of ours
    // (ErrorCode::HookAlreadyActive) or the page could not be written
    // (AccessDenied) - the slot is left untouched and the handle KEEPS owning
    // it, so original_fn() stays valid for a detour that is still reachable;
    // call restore() again later.
    Result<void> restore();
    // Best-effort restore that never throws or allocates; releases the handle
    // even when the slot could not be restored (called by the destructor).
    void reset() noexcept;

private:
    friend class HookManager;
    [[nodiscard]] int try_restore() noexcept; // returns internal SlotWrite code
    void release() noexcept;

    void** vtable_slot_{nullptr};
    void* original_fn_{nullptr};
    void* detour_{nullptr};
    std::shared_ptr<detail::HookRegistry> registry_;
};

} // namespace vespera::hook

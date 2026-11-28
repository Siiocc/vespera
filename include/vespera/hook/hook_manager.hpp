#pragma once
// Vespera - HookManager: creates RAII hooks and tracks in-flight detour calls
// so the runtime can unload only once no thread executes Vespera code.

#include "vespera/core/result.hpp"
#include "vespera/hook/hook_handle.hpp"
#include "vespera/memory/types.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>

namespace vespera {
class Logger;
}

namespace vespera::hook {

// Counts hook callbacks that are currently executing (Clean Unload barrier).
// Construct one at the top of every detour.
class InFlightGuard {
public:
    explicit InFlightGuard(std::atomic<uint32_t>& counter) noexcept : counter_(counter) {
        counter_.fetch_add(1, std::memory_order_acquire);
    }
    ~InFlightGuard() noexcept {
        counter_.fetch_sub(1, std::memory_order_release);
    }
    InFlightGuard(const InFlightGuard&) = delete;
    InFlightGuard& operator=(const InFlightGuard&) = delete;

private:
    std::atomic<uint32_t>& counter_;
};

class HookManager {
public:
    HookManager();
    explicit HookManager(Logger& logger); // logger must outlive the manager
    ~HookManager();
    HookManager(const HookManager&) = delete;
    HookManager& operator=(const HookManager&) = delete;
    HookManager(HookManager&&) = delete;
    HookManager& operator=(HookManager&&) = delete;

    // Inline detour on an executable target.
    // Thread safety: every code patch (install, enable(), disable(), and the
    // restore on destruction) runs with all other threads of the process
    // suspended, and only once none of them is stopped inside the bytes being
    // rewritten; SafetyHook's fault-based trapping additionally covers threads
    // created meanwhile. Freeing the trampoline (reset / destruction) is NOT
    // guarded: callers must make sure no thread still executes the detour or
    // trampoline (InFlightGuard + wait_until_quiescent) before releasing it.
    // Never throws. Errors: InvalidArgument (null /
    // non-executable target), HookAlreadyActive (target already hooked by this
    // manager), HookInstallFailed (SafetyHook could not relocate the prologue),
    // Timeout (a thread stayed inside the target prologue for ~1 s).
    [[nodiscard]] Result<InlineHookHandle> create_inline(memory::Address target, void* detour);

    // Replaces vtable[index]. When is_instance is true the first argument is an
    // object pointer whose first qword is the vtable pointer. Errors:
    // InvalidArgument, AccessDenied (unreadable vtable), OutOfBounds (slot does
    // not hold a pointer to executable code), HookAlreadyActive.
    [[nodiscard]] Result<VTableHookHandle> create_vtable(void* instance_or_vtable, std::size_t index, void* detour,
                                                         bool is_instance = true);

    // Unload phase: wait until all active hook callbacks have returned.
    [[nodiscard]] std::atomic<uint32_t>& in_flight_counter() noexcept { return in_flight_; }
    [[nodiscard]] InFlightGuard enter() noexcept { return InFlightGuard{in_flight_}; }
    [[nodiscard]] uint32_t in_flight() const noexcept { return in_flight_.load(std::memory_order_acquire); }
    bool wait_until_quiescent(uint32_t timeout_ms) const noexcept;

    // Number of hooks created by this manager that are still installed.
    [[nodiscard]] std::size_t active_hook_count() const noexcept;

private:
    [[nodiscard]] Result<InlineHookHandle> create_inline_impl(memory::Address target, void* detour);
    [[nodiscard]] Result<VTableHookHandle> create_vtable_impl(void* instance_or_vtable, std::size_t index, void* detour,
                                                              bool is_instance);

    std::atomic<uint32_t> in_flight_{0};
    std::shared_ptr<detail::HookRegistry> registry_;
    Logger* logger_{nullptr};
};

} // namespace vespera::hook

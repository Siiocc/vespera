#pragma once
// Private C++20-compatible facade over SafetyHook.
//
// SafetyHook's headers require C++23 (<expected>). They are only included by
// backend_safetyhook.cpp, which is compiled in the isolated
// `vespera_hook_safetyhook` target. Everything that crosses this boundary is a
// plain trivially-copyable type, so the rest of Vespera stays on /std:c++20.

#include <cstddef>
#include <cstdint>

namespace vespera::hook::detail {

struct InlineBackend; // opaque, wraps safetyhook::InlineHook

enum class BackendStatus : uint8_t {
    Ok = 0,
    BadAllocation,
    DecodeFailed,
    ShortJumpInTrampoline,
    IpRelativeOutOfRange,
    UnsupportedInstruction,
    UnprotectFailed,
    NotEnoughSpace,
    InvalidHandle,
    Unknown,
};

struct InlineCreateResult {
    InlineBackend* hook{nullptr};
    void* trampoline{nullptr};
    std::size_t prologue_size{0}; // bytes of the target rewritten by enable()
    BackendStatus status{BackendStatus::Unknown};
    std::uintptr_t fault_ip{0};
};

// Builds the trampoline but leaves the target UNPATCHED (call enable() with
// other threads frozen). Also pre-registers SafetyHook's thread-trap entries
// for this hook so that later enable()/disable() calls do not allocate.
[[nodiscard]] InlineCreateResult backend_inline_create(void* target, void* detour) noexcept;
[[nodiscard]] BackendStatus backend_inline_enable(InlineBackend* hook) noexcept;
[[nodiscard]] BackendStatus backend_inline_disable(InlineBackend* hook) noexcept;
[[nodiscard]] bool backend_inline_enabled(const InlineBackend* hook) noexcept;
void backend_inline_destroy(InlineBackend* hook) noexcept; // unhooks + frees trampoline
[[nodiscard]] const char* backend_status_name(BackendStatus status) noexcept;

} // namespace vespera::hook::detail

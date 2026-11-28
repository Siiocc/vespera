#pragma once
// Private helper: run a code patch with every other thread of the process
// suspended, and only at a moment when none of them is stopped inside the
// byte range being rewritten.
//
// Why: SafetyHook v0.7 protects concurrent callers by temporarily making the
// target page non-executable and fixing up threads that fault during the patch
// window. A thread that was *descheduled* in the middle of the prologue for the
// whole window never faults, then resumes into half-replaced instructions
// (observed in tests as a crash at target+4, inside the new jmp). Freezing the
// other threads and checking their RIP closes that gap, as MinHook/Detours do.
//
// The patch callback runs while other threads are suspended, so it must not
// allocate or take locks those threads might hold (heap, loader lock, ...).

#include <cstddef>
#include <cstdint>

namespace vespera::hook::detail {

enum class FreezeStatus : uint8_t {
    Ok,            // patch ran with all other threads frozen at safe points
    Busy,          // a thread stayed inside the danger range for every attempt
    SnapshotFailed // could not enumerate / suspend threads
};

using PatchFn = bool (*)(void* context) noexcept;

// Retries (sleeping briefly between attempts) until no other thread's RIP lies
// strictly inside (danger_begin, danger_begin + danger_len) - an IP exactly at
// danger_begin is an instruction boundary that is valid both before and after
// the patch. Then runs `patch(context)` while those threads are suspended.
// `patch_result` receives the callback's return value when status is Ok.
[[nodiscard]] FreezeStatus run_with_threads_frozen(std::uintptr_t danger_begin, std::size_t danger_len,
                                                   PatchFn patch, void* context, bool& patch_result) noexcept;

} // namespace vespera::hook::detail

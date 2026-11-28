#pragma once
// Vespera - GenericTickHost: IFrameLoopHost that inline-hooks the host
// program's own game-loop function, a `void(__cdecl*)()` called once per
// frame / logic tick (e.g. dummy_game.exe's exported dummy_game_tick).
//
// The target is located either by
//   * module + exported symbol  (GetProcAddress), or
//   * module + IDA signature    (PatternScanner::scan_module_first)
// An empty module name selects the main executable. When both a symbol and a
// pattern are configured the symbol is tried first.
//
// Detour order: InFlightGuard -> original tick -> FrameCallback. The callback
// runs *after* the original tick ("end of logic frame"): changes the game made
// in this tick are observed in the same frame, and memory written by the
// callback is seen by the game at the start of its next tick.
//
// The hooked function receives no context argument, so one process-wide
// atomic dispatch pointer routes the detour to the attached instance: at most
// ONE GenericTickHost can be attached at a time (a second attach fails with
// HookAlreadyActive). The pointer is published before the hook is installed
// and cleared only after detach() removed the hook and the HookManager
// quiescent barrier passed.
//
// ---------------------------------------------------------------------------
// Unity PlayerLoop integration template (UnityPlayer.dll)
// ---------------------------------------------------------------------------
// Unity drives every frame from PlayerLoop() inside UnityPlayer.dll (Mono and
// IL2CPP builds alike). Release builds do not export it, so locate it with a
// signature taken from the exact UnityPlayer.dll version you target:
//
//   [hook]
//   hook_mode    = generic_tick
//   hook_module  = UnityPlayer.dll
//   hook_pattern = 48 89 5C 24 ?? 57 48 83 EC ?? ...   ; prologue of PlayerLoop
//
// Notes for Unity:
//   * Derive the signature from symbols: UnityPlayer.pdb is published on
//     Unity's symbol server (http://symbolserver.unity3d.com/), so the
//     address of PlayerLoop (or ExecutePlayerLoop) can be resolved for a given
//     build and a unique byte pattern cut from its prologue. Keep wildcards on
//     every RIP-relative displacement so the pattern survives relinking.
//   * PlayerLoop has the signature `void PlayerLoop()` on 2019.4 - 2022.3 x64;
//     if your version takes arguments, hook a parameterless caller instead -
//     this host only forwards `void(__cdecl*)()`.
//   * The callback runs on Unity's main thread, after the frame's
//     Update/LateUpdate - the place to read/write managed objects' memory.
//   * Inject after UnityPlayer.dll is loaded (the runtime DLL fails to start
//     with NotFound otherwise); a later re-injection is supported.
//   * For IL2CPP titles the same approach works on GameAssembly.dll functions
//     (e.g. a MonoBehaviour Update compiled to native code).

#include "vespera/core/log.hpp"
#include "vespera/core/result.hpp"
#include "vespera/hook/frame_loop.hpp"
#include "vespera/memory/accessor.hpp"

#include <cstdint>
#include <memory>
#include <string>

namespace vespera::hook {

struct GenericTickConfig {
    std::string module;  // UTF-8; empty = main executable
    std::string symbol;  // exported function name
    std::string pattern; // IDA-style signature of the function start
};

class GenericTickHost final : public IFrameLoopHost {
public:
    // `memory` (used for signature scans) and `logger` must outlive the host.
    explicit GenericTickHost(GenericTickConfig config, const memory::IMemoryAccessor& memory,
                             Logger* logger = nullptr);
    ~GenericTickHost() override; // detach()
    GenericTickHost(const GenericTickHost&) = delete;
    GenericTickHost& operator=(const GenericTickHost&) = delete;

    // Locates the target without hooking it (symbol first, then pattern).
    [[nodiscard]] static Result<memory::Address> locate(const GenericTickConfig& config,
                                                        const memory::IMemoryAccessor& memory);

    [[nodiscard]] Result<void> attach(HookManager& hooks, FrameCallback on_frame) override;
    void detach() override;

    [[nodiscard]] bool attached() const noexcept;
    [[nodiscard]] memory::Address target() const noexcept;
    [[nodiscard]] uint64_t frames() const noexcept; // callbacks delivered so far

    struct State;

private:
    GenericTickConfig config_;
    const memory::IMemoryAccessor& memory_;
    Logger* logger_;
    std::unique_ptr<State> state_;
};

} // namespace vespera::hook

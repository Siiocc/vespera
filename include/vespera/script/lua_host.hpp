#pragma once
// Vespera - LuaScriptHost: Lua 5.4 + sol2 scripting for offsets, patterns and
// sync rules (SPEC.md section 3.4).
//
// Script API (global table `vespera`):
//   vespera.memory.read_i32/u32/f32/u64(addr)          -> value | nil, err
//   vespera.memory.write_i32/u32/f32/u64(addr, value)  -> true  | nil, err
//   vespera.memory.module_base(name)                   -> addr  | nil, err   ("" = main module)
//   vespera.memory.scan_pattern(module, "48 8B ?? ..") -> addr  | nil, err
//   vespera.pointer_chain.module(name, base_off, {offsets...}) -> chain
//   vespera.pointer_chain.absolute(base_addr, {offsets...})    -> chain
//       chain:resolve() -> addr | nil, err ;  chain:invalidate()
//   vespera.watch(chain, size, fn(id, old, new)) -> id   (old/new are byte strings,
//       decode with string.unpack); vespera.watch.add(...) is the same;
//       vespera.watch.remove(id); vespera.watch.poll()
//   vespera.sync.hash_key(name) -> key
//   vespera.sync.register_property(key, fn(from_peer, key, bytes))
//   vespera.sync.publish_f32/u32/bytes(key, value, reliable?) -> true | nil, err
//   vespera.sync.begin_scene_transition(id) / mark_scene_loaded(id) -> true | nil, err
//   vespera.sync.scene_state() -> "InWorld" | "Transitioning" | "WaitingForPeers"
//   vespera.sync.epoch() -> integer
//   vespera.log.info/warn/error(msg)
//   vespera.time_us() -> integer  (monotonic QPC microseconds, cross-process comparable)
//   vespera.on_tick(fn(frame_index, delta_seconds))
//   vespera.on_scene_change(fn(kind, epoch, scene_id))   kind = "begin"|"committed"|"aborted"
// Addresses are Lua integers. Numbers written by write_* / publish_* are
// little-endian.
//
// Isolation: every call into Lua (chunk execution, on_tick, property /
// watch / scene callbacks) goes through sol::protected_function or
// safe_script; syntax errors, runtime errors and nil dereferences become a
// Result error or a logged script error (error_count / last_error), never a
// C++ exception or crash in the host. Only base, string, table, math, utf8 and
// coroutine libraries are opened (no io/os/package).
//
// reload() / destruction first removes everything the script registered
// (properties, watches, scene listener) and then recreates the Lua state.
// Threading: game thread only.

#include "vespera/core/result.hpp"
#include "vespera/script/game_adapter.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace vespera::script {

class LuaScriptHost {
public:
    explicit LuaScriptHost(AdapterContext& ctx);
    ~LuaScriptHost();

    LuaScriptHost(const LuaScriptHost&) = delete;
    LuaScriptHost& operator=(const LuaScriptHost&) = delete;

    [[nodiscard]] Result<void> load_file(const std::filesystem::path& lua_path);
    [[nodiscard]] Result<void> load_string(std::string_view code, std::string_view chunk_name = "=chunk");
    // Re-runs the last loaded file or string in a fresh Lua state.
    [[nodiscard]] Result<void> reload();
    void dispatch_tick(const hook::FrameContext& frame) noexcept;

    // Defines (or overwrites) a global integer before/after loading, e.g. to
    // pass offsets discovered by C++ code. Persists across reload().
    void define_constant(std::string_view name, int64_t value);

    // Runs `code` inside the CURRENT state (no reset), protected like any
    // other call; e.g. to invoke a script-defined function.
    [[nodiscard]] Result<void> execute(std::string_view code);
    // Integer global of the current state (nullopt if missing / not a number).
    [[nodiscard]] std::optional<int64_t> global_integer(std::string_view name) const;

    [[nodiscard]] bool loaded() const noexcept;
    [[nodiscard]] uint64_t error_count() const noexcept;
    [[nodiscard]] const std::string& last_error() const noexcept;

private:
    AdapterContext& ctx_;
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace vespera::script

// LuaScriptHost: Lua 5.4 + sol2 bindings. sol2 / Lua headers are SYSTEM
// includes (vespera::sol2), compiled with SOL_ALL_SAFETIES_ON=1.

#include "vespera/script/lua_host.hpp"

#include "vespera/memory/pointer_chain.hpp"
#include "vespera/memory/scanner.hpp"

#include <sol/sol.hpp>

#include <bit>
#include <chrono>
#include <cstring>
#include <fstream>
#include <iterator>
#include <sstream>
#include <tuple>
#include <utility>
#include <vector>

namespace vespera::script {
namespace fs = std::filesystem;

namespace {

using LuaResult = std::tuple<sol::object, sol::object>;

LuaResult lua_ok(sol::state_view L, sol::object value) { return {std::move(value), sol::make_object(L, sol::lua_nil)}; }
LuaResult lua_fail(sol::state_view L, std::string_view message) {
    return {sol::make_object(L, sol::lua_nil), sol::make_object(L, message)};
}

template <typename T>
LuaResult lua_from(sol::state_view L, const Result<T>& r) {
    if (!r) return lua_fail(L, r.error().message);
    return lua_ok(L, sol::make_object(L, *r));
}

LuaResult lua_from_void(sol::state_view L, const Result<void>& r) {
    if (!r) return lua_fail(L, r.error().message);
    return lua_ok(L, sol::make_object(L, true));
}

memory::Address to_address(int64_t value) noexcept { return static_cast<memory::Address>(value); }
int64_t to_lua_address(memory::Address value) noexcept { return static_cast<int64_t>(value); }

std::vector<std::ptrdiff_t> offsets_from(const sol::table& t) {
    std::vector<std::ptrdiff_t> out;
    const std::size_t n = t.size();
    out.reserve(n);
    for (std::size_t i = 1; i <= n; ++i) out.push_back(static_cast<std::ptrdiff_t>(t.get<int64_t>(i)));
    return out;
}

template <typename T>
std::vector<std::byte> le_bytes(T value) {
    std::vector<std::byte> out(sizeof(T));
    std::memcpy(out.data(), &value, sizeof(T)); // x64 is little-endian
    return out;
}

struct LuaChain {
    memory::PointerChain chain;
};

} // namespace

struct LuaScriptHost::Impl {
    AdapterContext& ctx;
    Logger* logger{nullptr};
    std::unique_ptr<sol::state> lua;

    // Registrations owned by the current script (removed before the state dies).
    std::vector<net::StateSyncBus::PropertyKey> properties;
    std::vector<memory::WatchId> watches;
    net::StateSyncBus::ListenerId scene_listener{0};
    sol::protected_function tick_fn;
    sol::protected_function scene_fn;

    // What reload() re-runs.
    std::string source;
    std::string chunk_name;
    bool has_source{false};
    std::vector<std::pair<std::string, int64_t>> constants;

    bool is_loaded{false};
    uint64_t errors{0};
    std::string last_error;

    explicit Impl(AdapterContext& c) : ctx(c), logger(c.logger) {}

    void record_error(std::string_view what, std::string_view detail) noexcept {
        ++errors;
        try {
            last_error.assign(what);
            last_error += ": ";
            last_error.append(detail);
        } catch (...) {
        }
        if (logger) logger->error("lua: {}: {}", what, detail);
    }

    template <typename... Args>
    void call_protected(const sol::protected_function& fn, std::string_view what, Args&&... args) noexcept {
        if (!fn.valid()) return;
        try {
            sol::protected_function_result r = fn(std::forward<Args>(args)...);
            if (!r.valid()) {
                sol::error err = r;
                record_error(what, err.what());
            }
        } catch (const std::exception& e) {
            record_error(what, e.what());
        } catch (...) {
            record_error(what, "unknown error");
        }
    }

    // Removes every registration and destroys the Lua state.
    void teardown() noexcept {
        for (auto key : properties) ctx.sync_bus.unregister_property(key);
        properties.clear();
        if (ctx.watcher != nullptr) {
            for (auto id : watches) ctx.watcher->remove_watch(id);
        }
        watches.clear();
        if (scene_listener != 0) {
            ctx.sync_bus.remove_scene_listener(scene_listener);
            scene_listener = 0;
        }
        tick_fn = sol::protected_function();
        scene_fn = sol::protected_function();
        lua.reset();
        is_loaded = false;
    }

    void bind_api(sol::state& L);
    Result<void> run(const std::string& code, const std::string& name);
};

void LuaScriptHost::Impl::bind_api(sol::state& L) {
    L.open_libraries(sol::lib::base, sol::lib::string, sol::lib::table, sol::lib::math, sol::lib::utf8,
                     sol::lib::coroutine);
    // No dofile/loadfile/require-style filesystem access from scripts.
    L["dofile"] = sol::lua_nil;
    L["loadfile"] = sol::lua_nil;

    sol::table v = L.create_named_table("vespera");
    memory::IMemoryAccessor& mem = ctx.memory;

    // ---- vespera.memory ----------------------------------------------------
    sol::table m = L.create_table();
    m.set_function("read_i32", [&mem](sol::this_state s, int64_t a) {
        const auto r = mem.read<int32_t>(to_address(a));
        return r ? lua_ok(s, sol::make_object(s, int64_t{*r})) : lua_fail(s, r.error().message);
    });
    m.set_function("read_u32", [&mem](sol::this_state s, int64_t a) {
        const auto r = mem.read<uint32_t>(to_address(a));
        return r ? lua_ok(s, sol::make_object(s, int64_t{*r})) : lua_fail(s, r.error().message);
    });
    m.set_function("read_f32", [&mem](sol::this_state s, int64_t a) {
        const auto r = mem.read<float>(to_address(a));
        return r ? lua_ok(s, sol::make_object(s, double{*r})) : lua_fail(s, r.error().message);
    });
    m.set_function("read_u64", [&mem](sol::this_state s, int64_t a) {
        const auto r = mem.read<uint64_t>(to_address(a));
        return r ? lua_ok(s, sol::make_object(s, static_cast<int64_t>(*r))) : lua_fail(s, r.error().message);
    });
    m.set_function("write_i32", [&mem](sol::this_state s, int64_t a, int64_t value) {
        return lua_from_void(s, mem.write<int32_t>(to_address(a), static_cast<int32_t>(value)));
    });
    m.set_function("write_u32", [&mem](sol::this_state s, int64_t a, int64_t value) {
        return lua_from_void(s, mem.write<uint32_t>(to_address(a), static_cast<uint32_t>(value)));
    });
    m.set_function("write_f32", [&mem](sol::this_state s, int64_t a, double value) {
        return lua_from_void(s, mem.write<float>(to_address(a), static_cast<float>(value)));
    });
    m.set_function("write_u64", [&mem](sol::this_state s, int64_t a, int64_t value) {
        return lua_from_void(s, mem.write<uint64_t>(to_address(a), static_cast<uint64_t>(value)));
    });
    m.set_function("module_base", [&mem](sol::this_state s, std::string_view name) {
        const auto r = mem.get_module_base(name);
        return r ? lua_ok(s, sol::make_object(s, to_lua_address(*r))) : lua_fail(s, r.error().message);
    });
    m.set_function("scan_pattern", [&mem](sol::this_state s, std::string_view module, std::string_view pattern) {
        const auto compiled = memory::Pattern::compile(pattern);
        if (!compiled) return lua_fail(s, compiled.error().message);
        const memory::PatternScanner scanner(mem);
        const auto r = scanner.scan_module_first(module, *compiled);
        return r ? lua_ok(s, sol::make_object(s, to_lua_address(*r))) : lua_fail(s, r.error().message);
    });
    v["memory"] = m;

    // ---- vespera.pointer_chain ---------------------------------------------
    L.new_usertype<LuaChain>(
        "vespera_pointer_chain", sol::no_constructor,
        "resolve", [&mem](sol::this_state s, const LuaChain& c) {
            const auto r = c.chain.resolve(mem);
            return r ? lua_ok(s, sol::make_object(s, to_lua_address(*r))) : lua_fail(s, r.error().message);
        },
        "invalidate", [](LuaChain& c) { c.chain.invalidate_cache(); });
    sol::table pc = L.create_table();
    pc.set_function("module", [](std::string name, int64_t base_offset, sol::table offsets) {
        return LuaChain{memory::PointerChain(std::move(name), static_cast<std::ptrdiff_t>(base_offset),
                                             offsets_from(offsets))};
    });
    pc.set_function("absolute", [](int64_t base, sol::table offsets) {
        return LuaChain{memory::PointerChain(to_address(base), offsets_from(offsets))};
    });
    v["pointer_chain"] = pc;

    // ---- vespera.watch ----------------------------------------------------------
    sol::table w = L.create_table();
    w.set_function("add", [this](sol::this_state s, const LuaChain& c, int64_t size, sol::protected_function fn) {
        if (ctx.watcher == nullptr) return lua_fail(s, "no MemoryWatcher in this context");
        if (size <= 0 || static_cast<uint64_t>(size) > memory::kMaxWatchBytes) return lua_fail(s, "bad watch size");
        const memory::WatchId id = ctx.watcher->add_watch(
            c.chain, static_cast<std::size_t>(size),
            [this, fn](memory::WatchId wid, std::span<const std::byte> old_v, std::span<const std::byte> new_v) {
                const std::string_view o(reinterpret_cast<const char*>(old_v.data()), old_v.size());
                const std::string_view n(reinterpret_cast<const char*>(new_v.data()), new_v.size());
                call_protected(fn, "watch callback", int64_t{wid}, o, n);
            });
        if (id == memory::kInvalidWatchId) return lua_fail(s, "add_watch rejected the watch");
        watches.push_back(id);
        return lua_ok(s, sol::make_object(s, int64_t{id}));
    });
    w.set_function("remove", [this](int64_t id) {
        if (ctx.watcher == nullptr) return false;
        std::erase(watches, static_cast<memory::WatchId>(id));
        return ctx.watcher->remove_watch(static_cast<memory::WatchId>(id));
    });
    w.set_function("poll", [this]() {
        if (ctx.watcher != nullptr) ctx.watcher->poll();
    });
    v["watch"] = w;

    // ---- vespera.sync ------------------------------------------------------------
    net::StateSyncBus& bus = ctx.sync_bus;
    sol::table sy = L.create_table();
    sy.set_function("hash_key", [](std::string_view name) { return int64_t{net::fnv1a_32(name)}; });
    sy.set_function("register_property", [this, &bus](int64_t key, sol::protected_function fn) {
        const auto k = static_cast<net::StateSyncBus::PropertyKey>(key);
        bus.register_property(k, [this, fn](net::PeerId from, net::StateSyncBus::PropertyKey pk,
                                            std::span<const std::byte> data) {
            const std::string_view bytes(reinterpret_cast<const char*>(data.data()), data.size());
            call_protected(fn, "property callback", static_cast<int64_t>(from), int64_t{pk}, bytes);
        });
        properties.push_back(k);
        return true;
    });
    auto flags_of = [](sol::optional<bool> reliable) {
        return reliable.value_or(false) ? net::SendFlags::Reliable : net::SendFlags::Unreliable;
    };
    sy.set_function("publish_f32", [&bus, flags_of](sol::this_state s, int64_t key, double value,
                                                    sol::optional<bool> reliable) {
        const auto bytes = le_bytes(static_cast<float>(value));
        return lua_from_void(s, bus.publish_local_state(static_cast<uint32_t>(key), bytes, flags_of(reliable)));
    });
    sy.set_function("publish_u32", [&bus, flags_of](sol::this_state s, int64_t key, int64_t value,
                                                    sol::optional<bool> reliable) {
        const auto bytes = le_bytes(static_cast<uint32_t>(value));
        return lua_from_void(s, bus.publish_local_state(static_cast<uint32_t>(key), bytes, flags_of(reliable)));
    });
    sy.set_function("publish_bytes", [&bus, flags_of](sol::this_state s, int64_t key, std::string_view data,
                                                      sol::optional<bool> reliable) {
        const std::span<const std::byte> bytes(reinterpret_cast<const std::byte*>(data.data()), data.size());
        return lua_from_void(s, bus.publish_local_state(static_cast<uint32_t>(key), bytes, flags_of(reliable)));
    });
    sy.set_function("begin_scene_transition", [&bus](sol::this_state s, int64_t id) {
        return lua_from_void(s, bus.begin_scene_transition(static_cast<uint32_t>(id)));
    });
    sy.set_function("mark_scene_loaded", [&bus](sol::this_state s, int64_t id) {
        return lua_from_void(s, bus.mark_local_scene_loaded(static_cast<uint32_t>(id)));
    });
    sy.set_function("scene_state", [&bus]() { return std::string(net::to_string(bus.scene_state())); });
    sy.set_function("epoch", [&bus]() { return int64_t{bus.current_epoch()}; });
    v["sync"] = sy;

    // ---- vespera.log -------------------------------------------------------------
    sol::table lg = L.create_table();
    lg.set_function("info", [this](std::string_view msg) {
        if (logger) logger->info("lua: {}", msg);
    });
    lg.set_function("warn", [this](std::string_view msg) {
        if (logger) logger->warn("lua: {}", msg);
    });
    lg.set_function("error", [this](std::string_view msg) {
        if (logger) logger->error("lua: {}", msg);
    });
    v["log"] = lg;

    // ---- vespera.time_us ---------------------------------------------------------
    // Monotonic microseconds (steady_clock = QueryPerformanceCounter on
    // Windows, so values are comparable across processes on one machine).
    v.set_function("time_us", []() {
        return static_cast<int64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                                        std::chrono::steady_clock::now().time_since_epoch())
                                        .count());
    });

    // ---- lifecycle -----------------------------------------------------------------
    v.set_function("on_tick", [this](sol::protected_function fn) { tick_fn = std::move(fn); });
    v.set_function("on_scene_change", [this](sol::protected_function fn) { scene_fn = std::move(fn); });

    for (const auto& [name, value] : constants) L[name] = value;

    // `vespera.watch(...)` is shorthand for `vespera.watch.add(...)`.
    auto mt = L.safe_script(
        "setmetatable(vespera.watch, { __call = function(_, ...) return vespera.watch.add(...) end })",
        sol::script_pass_on_error, "=vespera_init");
    if (!mt.valid()) {
        sol::error err = mt;
        record_error("init", err.what());
    }
}

Result<void> LuaScriptHost::Impl::run(const std::string& code, const std::string& name) {
    teardown();
    try {
        lua = std::make_unique<sol::state>();
        bind_api(*lua);
        scene_listener = ctx.sync_bus.add_scene_listener([this](const net::SceneChangeEvent& ev) {
            const char* kind = ev.kind == net::SceneChangeEvent::Kind::Begin       ? "begin"
                               : ev.kind == net::SceneChangeEvent::Kind::Committed ? "committed"
                                                                                   : "aborted";
            call_protected(scene_fn, "on_scene_change", kind, int64_t{ev.epoch}, int64_t{ev.scene_id});
        });
        bool failed = false;
        bool syntax = false;
        std::string msg;
        {
            // The result object references the Lua stack: it must be destroyed
            // before teardown() closes the state.
            sol::protected_function_result r = lua->safe_script(code, sol::script_pass_on_error, name);
            if (!r.valid()) {
                failed = true;
                syntax = r.status() == sol::call_status::syntax;
                sol::error err = r;
                msg = err.what();
            }
        }
        if (failed) {
            record_error(syntax ? "syntax error" : "runtime error", msg);
            teardown();
            return make_error(syntax ? ErrorCode::ScriptLoadFailed : ErrorCode::ScriptRuntimeError, std::move(msg));
        }
        is_loaded = true;
        if (logger) logger->info("lua: loaded {}", name);
        return ok();
    } catch (const std::exception& e) {
        record_error("load", e.what());
        teardown();
        return make_error(ErrorCode::ScriptLoadFailed, e.what());
    } catch (...) {
        record_error("load", "unknown error");
        teardown();
        return make_error(ErrorCode::ScriptLoadFailed, "unknown error while loading script");
    }
}

LuaScriptHost::LuaScriptHost(AdapterContext& ctx) : ctx_(ctx), impl_(std::make_unique<Impl>(ctx)) {}

LuaScriptHost::~LuaScriptHost() { impl_->teardown(); }

Result<void> LuaScriptHost::load_file(const fs::path& lua_path) {
    try {
        std::ifstream in(lua_path, std::ios::binary);
        if (!in) return make_error(ErrorCode::NotFound, "cannot open script " + lua_path.string());
        std::string code((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        impl_->source = std::move(code);
        impl_->chunk_name = "@" + lua_path.filename().string();
        impl_->has_source = true;
        return impl_->run(impl_->source, impl_->chunk_name);
    } catch (const std::exception& e) {
        return make_error(ErrorCode::ScriptLoadFailed, std::string("load_file: ") + e.what());
    }
}

Result<void> LuaScriptHost::load_string(std::string_view code, std::string_view chunk_name) {
    try {
        impl_->source.assign(code);
        impl_->chunk_name.assign(chunk_name);
        impl_->has_source = true;
        return impl_->run(impl_->source, impl_->chunk_name);
    } catch (const std::exception& e) {
        return make_error(ErrorCode::ScriptLoadFailed, std::string("load_string: ") + e.what());
    }
}

Result<void> LuaScriptHost::reload() {
    if (!impl_->has_source) return make_error(ErrorCode::InvalidArgument, "reload() before load");
    try {
        const std::string code = impl_->source; // run() may be re-entered; keep a stable copy
        const std::string name = impl_->chunk_name;
        return impl_->run(code, name);
    } catch (const std::exception& e) {
        return make_error(ErrorCode::ScriptLoadFailed, std::string("reload: ") + e.what());
    }
}

void LuaScriptHost::dispatch_tick(const hook::FrameContext& frame) noexcept {
    if (!impl_->is_loaded) return;
    impl_->call_protected(impl_->tick_fn, "on_tick", static_cast<int64_t>(frame.frame_index), frame.delta_seconds);
}

void LuaScriptHost::define_constant(std::string_view name, int64_t value) {
    std::string key(name);
    bool replaced = false;
    for (auto& [n, v] : impl_->constants) {
        if (n == key) {
            v = value;
            replaced = true;
        }
    }
    if (!replaced) impl_->constants.emplace_back(key, value);
    if (impl_->lua) (*impl_->lua)[key] = value;
}

Result<void> LuaScriptHost::execute(std::string_view code) {
    if (!impl_->lua || !impl_->is_loaded) return make_error(ErrorCode::ScriptLoadFailed, "no script loaded");
    try {
        sol::protected_function_result r = impl_->lua->safe_script(code, sol::script_pass_on_error, "=execute");
        if (!r.valid()) {
            sol::error err = r;
            const bool syntax = r.status() == sol::call_status::syntax;
            impl_->record_error(syntax ? "syntax error" : "runtime error", err.what());
            return make_error(syntax ? ErrorCode::ScriptLoadFailed : ErrorCode::ScriptRuntimeError, err.what());
        }
        return ok();
    } catch (const std::exception& e) {
        impl_->record_error("execute", e.what());
        return make_error(ErrorCode::ScriptRuntimeError, e.what());
    }
}

std::optional<int64_t> LuaScriptHost::global_integer(std::string_view name) const {
    if (!impl_->lua) return std::nullopt;
    try {
        const sol::object value = (*impl_->lua)[std::string(name)];
        if (value.get_type() != sol::type::number) return std::nullopt;
        if (value.is<int64_t>()) return value.as<int64_t>(); // exact for addresses
        return static_cast<int64_t>(value.as<double>());
    } catch (...) {
        return std::nullopt;
    }
}

bool LuaScriptHost::loaded() const noexcept { return impl_->is_loaded; }
uint64_t LuaScriptHost::error_count() const noexcept { return impl_->errors; }
const std::string& LuaScriptHost::last_error() const noexcept { return impl_->last_error; }

} // namespace vespera::script

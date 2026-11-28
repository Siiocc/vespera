#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "vespera/hook/generic_tick_host.hpp"

#include "vespera/hook/hook_manager.hpp"
#include "vespera/memory/scanner.hpp"

#include <atomic>
#include <utility>

namespace vespera::hook {

using TickFn = void(__cdecl*)();

struct GenericTickHost::State {
    HookManager* hooks{nullptr};
    FrameCallback callback;
    InlineHookHandle handle;
    std::atomic<void*> original{nullptr}; // trampoline, published right after install
    std::atomic<bool> detaching{false};
    std::atomic<uint64_t> frames{0};
    uint64_t frame_index{0}; // game thread only
    int64_t last_qpc{0};     // game thread only
    double qpc_to_seconds{0.0};
};

namespace {

// The single permitted piece of process state: routes the context-free
// detour to the attached host (see header).
std::atomic<GenericTickHost::State*> g_tick_dispatch{nullptr};

void* wait_original(const GenericTickHost::State& s) noexcept {
    void* orig = s.original.load(std::memory_order_acquire);
    // Only possible in the microseconds between install and publication.
    for (uint32_t spin = 0; orig == nullptr; ++spin) {
        if ((spin & 63u) == 63u) ::SwitchToThread(); else YieldProcessor();
        orig = s.original.load(std::memory_order_acquire);
    }
    return orig;
}

void __cdecl tick_detour() {
    GenericTickHost::State* s = g_tick_dispatch.load(std::memory_order_acquire);
    if (s == nullptr) return; // unreachable while the hook is installed
    auto guard = s->hooks->enter();
    reinterpret_cast<TickFn>(wait_original(*s))();
    if (s->detaching.load(std::memory_order_acquire)) return;

    LARGE_INTEGER now{};
    ::QueryPerformanceCounter(&now);
    FrameContext ctx;
    ctx.frame_index = s->frame_index++;
    ctx.delta_seconds = s->last_qpc != 0 ? static_cast<double>(now.QuadPart - s->last_qpc) * s->qpc_to_seconds : 0.0;
    ctx.native_device = nullptr;
    s->last_qpc = now.QuadPart;
    try {
        if (s->callback) s->callback(ctx);
    } catch (...) {
        // never unwind into the game
    }
    s->frames.fetch_add(1, std::memory_order_relaxed);
}

} // namespace

GenericTickHost::GenericTickHost(GenericTickConfig config, const memory::IMemoryAccessor& memory, Logger* logger)
    : config_(std::move(config)), memory_(memory), logger_(logger) {}

GenericTickHost::~GenericTickHost() { detach(); }

Result<memory::Address> GenericTickHost::locate(const GenericTickConfig& config,
                                                const memory::IMemoryAccessor& memory) {
    if (config.symbol.empty() && config.pattern.empty()) {
        return make_error(ErrorCode::InvalidArgument, "GenericTickHost needs a symbol or a pattern");
    }
    std::string why;
    if (!config.symbol.empty()) {
        auto base = memory.get_module_base(config.module);
        if (!base) return base.error();
        const auto proc = ::GetProcAddress(reinterpret_cast<HMODULE>(*base), config.symbol.c_str());
        if (proc != nullptr) return reinterpret_cast<memory::Address>(proc);
        why = "export '" + config.symbol + "' not found";
        if (config.pattern.empty()) return make_error(ErrorCode::NotFound, why);
    }
    auto pattern = memory::Pattern::compile(config.pattern);
    if (!pattern) return pattern.error();
    memory::PatternScanner scanner(memory);
    auto hit = scanner.scan_module_first(config.module, *pattern);
    if (!hit) {
        return make_error(hit.code(), (why.empty() ? "" : why + "; ") + "pattern scan: " + hit.error().message);
    }
    return *hit;
}

Result<void> GenericTickHost::attach(HookManager& hooks, FrameCallback on_frame) {
    if (state_) return make_error(ErrorCode::HookAlreadyActive, "GenericTickHost already attached");
    if (!on_frame) return make_error(ErrorCode::InvalidArgument, "frame callback is empty");
    auto target = locate(config_, memory_);
    if (!target) return target.error();

    auto state = std::make_unique<State>();
    state->hooks = &hooks;
    state->callback = std::move(on_frame);
    LARGE_INTEGER freq{};
    ::QueryPerformanceFrequency(&freq);
    state->qpc_to_seconds = 1.0 / static_cast<double>(freq.QuadPart);

    State* expected = nullptr;
    if (!g_tick_dispatch.compare_exchange_strong(expected, state.get(), std::memory_order_acq_rel)) {
        return make_error(ErrorCode::HookAlreadyActive, "another GenericTickHost is attached in this process");
    }
    auto handle = hooks.create_inline(*target, reinterpret_cast<void*>(&tick_detour));
    if (!handle) {
        g_tick_dispatch.store(nullptr, std::memory_order_release);
        return handle.error();
    }
    state->original.store(handle->original_trampoline(), std::memory_order_release);
    state->handle = std::move(*handle);
    state_ = std::move(state);
    if (logger_) {
        logger_->info("GenericTickHost attached to {}!{} at {:#x}", config_.module.empty() ? "<main>" : config_.module,
                      config_.symbol.empty() ? std::string("<pattern>") : config_.symbol, *target);
    }
    return ok();
}

void GenericTickHost::detach() {
    if (!state_) return;
    State& s = *state_;
    if (s.handle.valid()) {
        s.detaching.store(true, std::memory_order_release);
        if (auto r = s.handle.disable(); !r && logger_) {
            logger_->warn("GenericTickHost: disable failed: {}", r.error().message);
        }
        ::Sleep(5); // let a thread that just jumped into the detour reach its guard
        if (!s.hooks->wait_until_quiescent(2000)) {
            if (logger_) logger_->critical("GenericTickHost: detour still running after 2000 ms; leaking hook state");
            (void)state_.release();
            return;
        }
    }
    State* expected = &s;
    g_tick_dispatch.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel);
    s.handle.reset();
    if (logger_) logger_->info("GenericTickHost detached after {} frames", s.frames.load());
    state_.reset();
}

bool GenericTickHost::attached() const noexcept { return state_ != nullptr && state_->handle.active(); }
memory::Address GenericTickHost::target() const noexcept { return state_ ? state_->handle.target() : 0; }
uint64_t GenericTickHost::frames() const noexcept {
    return state_ ? state_->frames.load(std::memory_order_relaxed) : 0;
}

} // namespace vespera::hook

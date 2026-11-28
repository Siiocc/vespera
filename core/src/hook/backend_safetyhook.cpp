// Compiled as C++23 inside the isolated `vespera_hook_safetyhook` target (see
// core/CMakeLists.txt). This is the only Vespera translation unit that sees
// SafetyHook / <expected>.

#include "backend_safetyhook.hpp"

#include <safetyhook.hpp>
#include <safetyhook/os.hpp>

#include <new>
#include <utility>

namespace vespera::hook::detail {

struct InlineBackend {
    safetyhook::InlineHook hook;
};

namespace {

BackendStatus map_error(const safetyhook::InlineHook::Error& err, std::uintptr_t& ip) noexcept {
    using E = safetyhook::InlineHook::Error;
    switch (err.type) {
    case E::BAD_ALLOCATION: return BackendStatus::BadAllocation;
    case E::FAILED_TO_DECODE_INSTRUCTION: ip = reinterpret_cast<std::uintptr_t>(err.ip); return BackendStatus::DecodeFailed;
    case E::SHORT_JUMP_IN_TRAMPOLINE: ip = reinterpret_cast<std::uintptr_t>(err.ip); return BackendStatus::ShortJumpInTrampoline;
    case E::IP_RELATIVE_INSTRUCTION_OUT_OF_RANGE: ip = reinterpret_cast<std::uintptr_t>(err.ip); return BackendStatus::IpRelativeOutOfRange;
    case E::UNSUPPORTED_INSTRUCTION_IN_TRAMPOLINE: ip = reinterpret_cast<std::uintptr_t>(err.ip); return BackendStatus::UnsupportedInstruction;
    case E::FAILED_TO_UNPROTECT: ip = reinterpret_cast<std::uintptr_t>(err.ip); return BackendStatus::UnprotectFailed;
    case E::NOT_ENOUGH_SPACE: ip = reinterpret_cast<std::uintptr_t>(err.ip); return BackendStatus::NotEnoughSpace;
    }
    return BackendStatus::Unknown;
}

} // namespace

InlineCreateResult backend_inline_create(void* target, void* detour) noexcept {
    InlineCreateResult out;
    try {
        auto created = safetyhook::InlineHook::create(target, detour, safetyhook::InlineHook::StartDisabled);
        if (!created) {
            out.status = map_error(created.error(), out.fault_ip);
            return out;
        }
        auto* backend = new (std::nothrow) InlineBackend{std::move(*created)};
        if (backend == nullptr) {
            out.status = BackendStatus::BadAllocation;
            return out; // `created` (moved-from or not) unhooks on scope exit
        }
        out.hook = backend;
        out.trampoline = backend->hook.original<void*>();
        out.prologue_size = backend->hook.original_bytes().size();
        // SafetyHook's TrapManager inserts a map entry (heap allocation) the
        // first time it sees a given `from` address. Register both directions
        // now, while no thread is suspended, so enable()/disable() later run
        // allocation-free inside Vespera's frozen-threads window.
        auto* tgt = static_cast<uint8_t*>(target);
        auto* tramp = backend->hook.original<uint8_t*>();
        safetyhook::trap_threads(tgt, tramp, out.prologue_size, {});
        safetyhook::trap_threads(tramp, tgt, out.prologue_size, {});
        out.status = BackendStatus::Ok;
        return out;
    } catch (const std::bad_alloc&) {
        out.status = BackendStatus::BadAllocation;
    } catch (...) {
        out.status = BackendStatus::Unknown;
    }
    return out;
}

BackendStatus backend_inline_enable(InlineBackend* hook) noexcept {
    if (hook == nullptr) return BackendStatus::InvalidHandle;
    try {
        if (auto r = hook->hook.enable(); !r) {
            std::uintptr_t ip = 0;
            return map_error(r.error(), ip);
        }
        return BackendStatus::Ok;
    } catch (...) {
        return BackendStatus::Unknown;
    }
}

BackendStatus backend_inline_disable(InlineBackend* hook) noexcept {
    if (hook == nullptr) return BackendStatus::InvalidHandle;
    try {
        if (auto r = hook->hook.disable(); !r) {
            std::uintptr_t ip = 0;
            return map_error(r.error(), ip);
        }
        return BackendStatus::Ok;
    } catch (...) {
        return BackendStatus::Unknown;
    }
}

bool backend_inline_enabled(const InlineBackend* hook) noexcept {
    return hook != nullptr && hook->hook.enabled();
}

void backend_inline_destroy(InlineBackend* hook) noexcept {
    if (hook == nullptr) return;
    try {
        hook->hook.reset();
    } catch (...) {
    }
    delete hook;
}

const char* backend_status_name(BackendStatus status) noexcept {
    switch (status) {
    case BackendStatus::Ok: return "ok";
    case BackendStatus::BadAllocation: return "trampoline allocation failed";
    case BackendStatus::DecodeFailed: return "failed to decode target instruction";
    case BackendStatus::ShortJumpInTrampoline: return "short jump in relocated prologue";
    case BackendStatus::IpRelativeOutOfRange: return "ip-relative instruction out of range";
    case BackendStatus::UnsupportedInstruction: return "unsupported instruction in prologue";
    case BackendStatus::UnprotectFailed: return "failed to unprotect target";
    case BackendStatus::NotEnoughSpace: return "not enough space at target";
    case BackendStatus::InvalidHandle: return "invalid hook handle";
    case BackendStatus::Unknown: return "unknown backend error";
    }
    return "unknown backend error";
}

} // namespace vespera::hook::detail

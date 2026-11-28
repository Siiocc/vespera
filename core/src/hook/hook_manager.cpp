#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "vespera/hook/hook_manager.hpp"

#include "../common/seh_guard.h"
#include "backend_safetyhook.hpp"
#include "hook_registry.hpp"
#include "thread_freeze.hpp"
#include "vespera/core/log.hpp"

#include <chrono>
#include <new>
#include <string>
#include <thread>
#include <utility>

namespace vespera::hook {
namespace {

using memory::Address;

constexpr Address kNullPageLimit = 0x10000;
constexpr Address kMaxUserAddress = 0x00007FFFFFFFFFFFull;

bool query(const void* p, MEMORY_BASIC_INFORMATION& mbi) noexcept {
    return ::VirtualQuery(p, &mbi, sizeof(mbi)) != 0 && mbi.State == MEM_COMMIT;
}

bool protect_is_guard_or_noaccess(DWORD protect) noexcept {
    return (protect & PAGE_GUARD) != 0 || (protect & PAGE_NOACCESS) != 0;
}

bool is_executable(const void* p) noexcept {
    MEMORY_BASIC_INFORMATION mbi{};
    if (!query(p, mbi) || protect_is_guard_or_noaccess(mbi.Protect)) {
        return false;
    }
    switch (mbi.Protect & 0xFFu) {
    case PAGE_EXECUTE:
    case PAGE_EXECUTE_READ:
    case PAGE_EXECUTE_READWRITE:
    case PAGE_EXECUTE_WRITECOPY: return true;
    default: return false;
    }
}

bool is_readable_range(const void* p, std::size_t len) noexcept {
    Address cursor = reinterpret_cast<Address>(p);
    const Address end = cursor + len;
    while (cursor < end) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (!query(reinterpret_cast<const void*>(cursor), mbi) || protect_is_guard_or_noaccess(mbi.Protect)) {
            return false;
        }
        switch (mbi.Protect & 0xFFu) {
        case PAGE_READONLY:
        case PAGE_READWRITE:
        case PAGE_WRITECOPY:
        case PAGE_EXECUTE_READ:
        case PAGE_EXECUTE_READWRITE:
        case PAGE_EXECUTE_WRITECOPY: break;
        default: return false;
        }
        const Address next = reinterpret_cast<Address>(mbi.BaseAddress) + mbi.RegionSize;
        if (next <= cursor) return false;
        cursor = next;
    }
    return true;
}

enum class SlotWrite { Ok, ProtectFailed, Faulted, Mismatch };

bool protect_is_writable(DWORD protect) noexcept {
    if (protect_is_guard_or_noaccess(protect)) {
        return false;
    }
    switch (protect & 0xFFu) {
    case PAGE_READWRITE:
    case PAGE_WRITECOPY:
    case PAGE_EXECUTE_READWRITE:
    case PAGE_EXECUTE_WRITECOPY: return true;
    default: return false;
    }
}

// Atomically swaps *slot from `expected` (or from anything, when expected_any)
// to `value`. Callers hold their manager's registry mutex, which serializes
// hooks of one manager; hooks issued by *other* managers (or other libraries)
// may change the page protection concurrently, so this routine never trusts a
// saved protection blindly:
//   * an already-writable page is written directly and left untouched;
//   * otherwise it is made writable, written, and the saved protection is put
//     back only if that saved value was itself non-writable (a writable saved
//     value means another writer is mid-patch and will restore it);
//   * a fault (another writer restored read-only between our VirtualProtect
//     and the write) is retried a few times instead of failing.
SlotWrite write_slot(void** slot, void* value, void* expected, bool expected_any, void** observed) noexcept {
    constexpr int kAttempts = 8;
    for (int attempt = 0; attempt < kAttempts; ++attempt) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (!query(slot, mbi)) {
            return SlotWrite::ProtectFailed;
        }
        bool changed = false;
        DWORD old_protect = mbi.Protect;
        if (!protect_is_writable(mbi.Protect)) {
            const bool exec = (mbi.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE |
                                              PAGE_EXECUTE_WRITECOPY)) != 0;
            if (::VirtualProtect(slot, sizeof(void*), exec ? PAGE_EXECUTE_READWRITE : PAGE_READWRITE, &old_protect) ==
                FALSE) {
                return SlotWrite::ProtectFailed;
            }
            changed = true;
        }
        const int ok = expected_any ? vsp_seh_exchange_ptr(slot, value, observed)
                                    : vsp_seh_compare_exchange_ptr(slot, value, expected, observed);
        if (changed && !protect_is_writable(old_protect)) {
            DWORD ignored = 0;
            ::VirtualProtect(slot, sizeof(void*), old_protect, &ignored);
        }
        if (ok == 0) {
            ::SwitchToThread();
            continue; // protection was flipped back under us: retry
        }
        if (!expected_any && *observed != expected) {
            return SlotWrite::Mismatch;
        }
        return SlotWrite::Ok;
    }
    return SlotWrite::Faulted;
}

std::string hex(Address a) {
    char buf[2 + 16 + 1];
    static constexpr char digits[] = "0123456789ABCDEF";
    buf[0] = '0';
    buf[1] = 'x';
    for (int i = 0; i < 16; ++i) {
        buf[2 + i] = digits[(a >> (60 - 4 * i)) & 0xF];
    }
    buf[18] = '\0';
    return std::string(buf);
}

// Runs backend enable/disable with all other threads frozen outside the
// target prologue (see thread_freeze.hpp). Allocation-free inside the window.
struct ToggleContext {
    detail::InlineBackend* backend;
    bool enable;
    detail::BackendStatus status;
};

bool toggle_patch(void* raw) noexcept {
    auto* ctx = static_cast<ToggleContext*>(raw);
    ctx->status = ctx->enable ? detail::backend_inline_enable(ctx->backend) : detail::backend_inline_disable(ctx->backend);
    return ctx->status == detail::BackendStatus::Ok;
}

enum class ToggleOutcome { Ok, Busy, Failed };

ToggleOutcome toggle_frozen(detail::InlineBackend* backend, Address target, std::size_t prologue_size, bool enable,
                            detail::BackendStatus& status) noexcept {
    ToggleContext ctx{backend, enable, detail::BackendStatus::Unknown};
    bool patched = false;
    const auto frozen = detail::run_with_threads_frozen(target, prologue_size, &toggle_patch, &ctx, patched);
    status = ctx.status;
    if (frozen == detail::FreezeStatus::Busy) {
        return ToggleOutcome::Busy;
    }
    if (frozen == detail::FreezeStatus::SnapshotFailed) {
        // Could not freeze: fall back to SafetyHook's own fault-based trapping.
        status = enable ? detail::backend_inline_enable(backend) : detail::backend_inline_disable(backend);
        return status == detail::BackendStatus::Ok ? ToggleOutcome::Ok : ToggleOutcome::Failed;
    }
    return patched ? ToggleOutcome::Ok : ToggleOutcome::Failed;
}

Error toggle_error(ToggleOutcome outcome, detail::BackendStatus status, const char* what) noexcept {
    try {
        if (outcome == ToggleOutcome::Busy) {
            return Error{ErrorCode::Timeout, std::string(what) + ": a thread stayed inside the target prologue"};
        }
        return Error{ErrorCode::HookInstallFailed, std::string(what) + " failed: " + detail::backend_status_name(status)};
    } catch (...) {
        return Error{outcome == ToggleOutcome::Busy ? ErrorCode::Timeout : ErrorCode::HookInstallFailed, {}};
    }
}

} // namespace

// ===========================================================================
// InlineHookHandle
// ===========================================================================
struct InlineHookHandle::Impl {
    detail::InlineBackend* backend{nullptr};
    Address target{0};
    void* trampoline{nullptr};
    std::size_t prologue_size{0};
    std::shared_ptr<detail::HookRegistry> registry;

    Impl() = default;
    Impl(const Impl&) = delete;
    Impl& operator=(const Impl&) = delete;
    ~Impl() {
        if (backend != nullptr && detail::backend_inline_enabled(backend)) {
            detail::BackendStatus status{};
            (void)toggle_frozen(backend, target, prologue_size, false, status); // restore bytes safely
        }
        detail::backend_inline_destroy(backend); // frees the trampoline (no-op unhook if already disabled)
        backend = nullptr;
        if (registry) {
            registry->release(target);
        }
    }
};

InlineHookHandle::InlineHookHandle() noexcept = default;

InlineHookHandle::~InlineHookHandle() { reset(); }

InlineHookHandle::InlineHookHandle(InlineHookHandle&& other) noexcept : impl_(std::move(other.impl_)) {}

InlineHookHandle& InlineHookHandle::operator=(InlineHookHandle&& other) noexcept {
    if (this != &other) {
        reset();
        impl_ = std::move(other.impl_);
    }
    return *this;
}

bool InlineHookHandle::active() const noexcept {
    return impl_ != nullptr && detail::backend_inline_enabled(impl_->backend);
}

bool InlineHookHandle::valid() const noexcept { return impl_ != nullptr; }

void* InlineHookHandle::original_trampoline() const noexcept { return impl_ ? impl_->trampoline : nullptr; }

memory::Address InlineHookHandle::target() const noexcept { return impl_ ? impl_->target : 0; }

Result<void> InlineHookHandle::disable() {
    if (!impl_) {
        return make_error(ErrorCode::InvalidArgument, "inline hook handle is empty");
    }
    if (detail::backend_inline_enabled(impl_->backend) == false) {
        return {}; // already in the requested state
    }
    detail::BackendStatus status{};
    const auto outcome = toggle_frozen(impl_->backend, impl_->target, impl_->prologue_size, false, status);
    if (outcome != ToggleOutcome::Ok) {
        return toggle_error(outcome, status, "disable");
    }
    return {};
}

Result<void> InlineHookHandle::enable() {
    if (!impl_) {
        return make_error(ErrorCode::InvalidArgument, "inline hook handle is empty");
    }
    if (detail::backend_inline_enabled(impl_->backend) == true) {
        return {}; // already in the requested state
    }
    detail::BackendStatus status{};
    const auto outcome = toggle_frozen(impl_->backend, impl_->target, impl_->prologue_size, true, status);
    if (outcome != ToggleOutcome::Ok) {
        return toggle_error(outcome, status, "enable");
    }
    return {};
}

void InlineHookHandle::reset() { impl_.reset(); }

// ===========================================================================
// VTableHookHandle
// ===========================================================================
VTableHookHandle::~VTableHookHandle() { reset(); }

VTableHookHandle::VTableHookHandle(VTableHookHandle&& other) noexcept
    : vtable_slot_(std::exchange(other.vtable_slot_, nullptr)),
      original_fn_(std::exchange(other.original_fn_, nullptr)),
      detour_(std::exchange(other.detour_, nullptr)),
      registry_(std::move(other.registry_)) {}

VTableHookHandle& VTableHookHandle::operator=(VTableHookHandle&& other) noexcept {
    if (this != &other) {
        reset();
        vtable_slot_ = std::exchange(other.vtable_slot_, nullptr);
        original_fn_ = std::exchange(other.original_fn_, nullptr);
        detour_ = std::exchange(other.detour_, nullptr);
        registry_ = std::move(other.registry_);
    }
    return *this;
}

int VTableHookHandle::try_restore() noexcept {
    void* observed = nullptr;
    SlotWrite outcome = SlotWrite::ProtectFailed;
    if (registry_) {
        std::lock_guard lock(registry_->mutex);
        outcome = write_slot(vtable_slot_, original_fn_, detour_, false, &observed);
    } else {
        outcome = write_slot(vtable_slot_, original_fn_, detour_, false, &observed);
    }
    return static_cast<int>(outcome);
}

void VTableHookHandle::release() noexcept {
    if (registry_) {
        registry_->release(reinterpret_cast<Address>(vtable_slot_));
    }
    vtable_slot_ = nullptr;
    original_fn_ = nullptr;
    detour_ = nullptr;
    registry_.reset();
}

Result<void> VTableHookHandle::restore() {
    if (vtable_slot_ == nullptr) {
        return make_error(ErrorCode::InvalidArgument, "vtable hook handle is empty");
    }
    const auto outcome = static_cast<SlotWrite>(try_restore());
    if (outcome == SlotWrite::Ok) {
        release();
        return {};
    }
    // Not restored: the detour may still be reachable (directly, or chained
    // by a third-party hook installed on top of ours), so the handle keeps
    // owning the slot and original_fn() stays valid. Retry later, or reset().
    switch (outcome) {
    case SlotWrite::Mismatch:
        return make_error(ErrorCode::HookAlreadyActive, "vtable slot was re-hooked by a third party; left untouched");
    case SlotWrite::Faulted: return make_error(ErrorCode::AccessDenied, "fault while restoring vtable slot");
    default: break;
    }
    return make_error(ErrorCode::AccessDenied, "VirtualProtect failed while restoring vtable slot");
}

void VTableHookHandle::reset() noexcept {
    if (vtable_slot_ == nullptr) {
        return;
    }
    // Best effort, allocation-free. If the slot cannot be restored (e.g. a
    // third party hooked on top of us) it is deliberately left untouched;
    // the handle is released regardless because it is being discarded.
    (void)try_restore();
    release();
}

// ===========================================================================
// HookManager
// ===========================================================================
HookManager::HookManager() : registry_(std::make_shared<detail::HookRegistry>()) {}

HookManager::HookManager(Logger& logger) : registry_(std::make_shared<detail::HookRegistry>()), logger_(&logger) {}

HookManager::~HookManager() = default;

std::size_t HookManager::active_hook_count() const noexcept { return registry_->size(); }

Result<InlineHookHandle> HookManager::create_inline(memory::Address target, void* detour) {
    try {
        return create_inline_impl(target, detour);
    } catch (...) {
        // Only reachable on allocation failure while building messages.
        return Error{ErrorCode::InternalError, {}};
    }
}

Result<VTableHookHandle> HookManager::create_vtable(void* instance_or_vtable, std::size_t index, void* detour,
                                                    bool is_instance) {
    try {
        return create_vtable_impl(instance_or_vtable, index, detour, is_instance);
    } catch (...) {
        return Error{ErrorCode::InternalError, {}};
    }
}

Result<InlineHookHandle> HookManager::create_inline_impl(memory::Address target, void* detour) {
    if (target < kNullPageLimit || target > kMaxUserAddress || detour == nullptr) {
        return make_error(ErrorCode::InvalidArgument, "inline hook requires a valid target and detour");
    }
    if (!is_executable(reinterpret_cast<const void*>(target))) {
        return make_error(ErrorCode::InvalidArgument, "inline hook target " + hex(target) + " is not executable code");
    }
    if (!is_executable(detour)) {
        return make_error(ErrorCode::InvalidArgument, "inline hook detour is not executable code");
    }

    try {
        if (!registry_->try_claim(target)) {
            return make_error(ErrorCode::HookAlreadyActive, "target " + hex(target) + " is already hooked");
        }
    } catch (const std::bad_alloc&) {
        return make_error(ErrorCode::InternalError, "out of memory");
    }

    const detail::InlineCreateResult created = detail::backend_inline_create(reinterpret_cast<void*>(target), detour);
    if (created.status != detail::BackendStatus::Ok || created.hook == nullptr) {
        registry_->release(target);
        std::string msg = "SafetyHook failed on " + hex(target) + ": " + detail::backend_status_name(created.status);
        if (created.fault_ip != 0) {
            msg += " (at " + hex(created.fault_ip) + ")";
        }
        if (logger_ != nullptr) {
            logger_->error("{}", msg);
        }
        return make_error(ErrorCode::HookInstallFailed, std::move(msg));
    }

    InlineHookHandle handle;
    handle.impl_.reset(new (std::nothrow) InlineHookHandle::Impl());
    if (!handle.impl_) {
        detail::backend_inline_destroy(created.hook);
        registry_->release(target);
        return make_error(ErrorCode::InternalError, "out of memory");
    }
    handle.impl_->backend = created.hook;
    handle.impl_->target = target;
    handle.impl_->trampoline = created.trampoline;
    handle.impl_->prologue_size = created.prologue_size;
    handle.impl_->registry = registry_;

    // The backend created the hook disabled; patch the target now, with other
    // threads frozen at safe points.
    detail::BackendStatus status{};
    const auto outcome = toggle_frozen(created.hook, target, created.prologue_size, true, status);
    if (outcome != ToggleOutcome::Ok) {
        Error err = toggle_error(outcome, status, "install");
        if (logger_ != nullptr) {
            logger_->error("inline hook at {}: {}", hex(target), err.message);
        }
        return err; // `handle` destructor frees the trampoline and releases the claim
    }
    if (logger_ != nullptr) {
        logger_->debug("inline hook installed at {} (trampoline {})", hex(target), hex(reinterpret_cast<Address>(created.trampoline)));
    }
    return handle;
}

Result<VTableHookHandle> HookManager::create_vtable_impl(void* instance_or_vtable, std::size_t index, void* detour,
                                                         bool is_instance) {
    if (instance_or_vtable == nullptr || detour == nullptr) {
        return make_error(ErrorCode::InvalidArgument, "vtable hook requires an object/vtable and a detour");
    }
    if (index > (1u << 16)) {
        return make_error(ErrorCode::OutOfBounds, "vtable index is implausibly large");
    }
    if (!is_executable(detour)) {
        return make_error(ErrorCode::InvalidArgument, "vtable detour is not executable code");
    }

    void** vtable = nullptr;
    if (is_instance) {
        if (!is_readable_range(instance_or_vtable, sizeof(void*))) {
            return make_error(ErrorCode::AccessDenied, "object pointer is not readable");
        }
        void* vptr = nullptr;
        if (vsp_seh_read_ptr(static_cast<const void* const*>(instance_or_vtable), &vptr) == 0) {
            return make_error(ErrorCode::AccessDenied, "fault reading vtable pointer");
        }
        vtable = static_cast<void**>(vptr);
    } else {
        vtable = static_cast<void**>(instance_or_vtable);
    }
    const Address vtable_addr = reinterpret_cast<Address>(vtable);
    if (vtable_addr < kNullPageLimit || vtable_addr > kMaxUserAddress) {
        return make_error(ErrorCode::NullPointerDereference, "vtable pointer is null or invalid");
    }

    void** slot = vtable + index;
    if (!is_readable_range(slot, sizeof(void*))) {
        return make_error(ErrorCode::AccessDenied, "vtable slot is not readable");
    }
    void* current = nullptr;
    if (vsp_seh_read_ptr(const_cast<const void* const*>(reinterpret_cast<void* const*>(slot)), &current) == 0) {
        return make_error(ErrorCode::AccessDenied, "fault reading vtable slot");
    }
    if (current == nullptr || !is_executable(current)) {
        return make_error(ErrorCode::OutOfBounds, "vtable slot does not point to executable code (index out of range?)");
    }

    const Address slot_key = reinterpret_cast<Address>(slot);
    try {
        if (!registry_->try_claim(slot_key)) {
            return make_error(ErrorCode::HookAlreadyActive, "vtable slot " + hex(slot_key) + " is already hooked");
        }
    } catch (const std::bad_alloc&) {
        return make_error(ErrorCode::InternalError, "out of memory");
    }

    void* previous = nullptr;
    SlotWrite outcome = SlotWrite::ProtectFailed;
    {
        std::lock_guard lock(registry_->mutex);
        outcome = write_slot(slot, detour, nullptr, true, &previous);
    }
    if (outcome != SlotWrite::Ok) {
        registry_->release(slot_key);
        return make_error(ErrorCode::AccessDenied, "could not write vtable slot " + hex(slot_key));
    }

    VTableHookHandle handle;
    handle.vtable_slot_ = slot;
    handle.original_fn_ = previous;
    handle.detour_ = detour;
    handle.registry_ = registry_;
    if (logger_ != nullptr) {
        logger_->debug("vtable hook installed at slot {} (index {})", hex(slot_key), index);
    }
    return handle;
}

bool HookManager::wait_until_quiescent(uint32_t timeout_ms) const noexcept {
    using clock = std::chrono::steady_clock;
    const auto deadline = clock::now() + std::chrono::milliseconds(timeout_ms);
    uint32_t spins = 0;
    while (in_flight_.load(std::memory_order_acquire) != 0) {
        if (clock::now() >= deadline) {
            return false;
        }
        if (++spins < 64) {
            std::this_thread::yield();
        } else {
            ::Sleep(1);
        }
    }
    return true;
}

} // namespace vespera::hook

// Vespera M1 - hook acceptance tests.
//
// Covers: SafetyHook-backed RAII InlineHookHandle (targets in a separate DLL) (hijack, call-original,
// enable/disable, move, destructor restore incl. byte-exact prologue), duplicate
// detection, handles outliving the manager, live enable/disable under a
// concurrently calling thread, RAII VTableHookHandle (instance + raw vtable,
// restore, third-party re-hook safety, invalid inputs), InFlightGuard and
// HookManager::wait_until_quiescent.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <catch2/catch_test_macros.hpp>

#include "vespera/hook/frame_loop.hpp"
#include "vespera/hook/hook_handle.hpp"
#include "vespera/hook/hook_manager.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <thread>
#include <vector>

using namespace vespera;
using namespace vespera::hook;
using memory::Address;

// ---------------------------------------------------------------------------
// Hook targets live in vespera_test_targets.dll (tests/fixtures/hook_targets.cpp)
// so SafetyHook's cross-module thread trapping is exercised. Calls go through
// volatile function pointers so the optimizer cannot fold them.
// ---------------------------------------------------------------------------
extern "C" __declspec(dllimport) int vsp_target_add(int a, int b);
extern "C" __declspec(dllimport) int vsp_target_mul(int a, int b);
extern "C" __declspec(dllimport) int vsp_target_slow(int a);

namespace {

using BinaryFn = int (*)(int, int);
using UnaryFn = int (*)(int);

int (*volatile g_add)(int, int) = &vsp_target_add;
int (*volatile g_mul)(int, int) = &vsp_target_mul;
int (*volatile g_slow)(int) = &vsp_target_slow;

int call_add(int a, int b) { return g_add(a, b); }
int call_mul(int a, int b) { return g_mul(a, b); }

// Detour state (test-local; detours are free functions).
InlineHookHandle* g_add_hook = nullptr;
std::atomic<int> g_add_detour_calls{0};

int detour_add(int a, int b) {
    ++g_add_detour_calls;
    const auto original = g_add_hook->original<BinaryFn>();
    return original(a, b) * 10;
}

int detour_mul(int a, int b) { return -(a * b); }

std::array<uint8_t, 16> snapshot(const void* fn) {
    std::array<uint8_t, 16> out{};
    std::memcpy(out.data(), fn, out.size());
    return out;
}

} // namespace

// ===========================================================================
// Inline hooks
// ===========================================================================
TEST_CASE("Inline hook hijacks, calls original and restores on destruction", "[hook][inline]") {
    HookManager manager;
    const auto pristine = snapshot(reinterpret_cast<const void*>(&vsp_target_add));
    REQUIRE(call_add(2, 3) == 5);

    {
        auto created = manager.create_inline(reinterpret_cast<Address>(&vsp_target_add), reinterpret_cast<void*>(&detour_add));
        REQUIRE(created.has_value());
        InlineHookHandle hook = std::move(created).value();
        g_add_hook = &hook;
        REQUIRE(hook.valid());
        REQUIRE(hook.active());
        REQUIRE(hook.original_trampoline() != nullptr);
        REQUIRE(hook.target() == reinterpret_cast<Address>(&vsp_target_add));
        REQUIRE(manager.active_hook_count() == 1);

        g_add_detour_calls = 0;
        REQUIRE(call_add(2, 3) == 50);
        REQUIRE(call_add(10, -4) == 60);
        REQUIRE(g_add_detour_calls == 2);
        REQUIRE(snapshot(reinterpret_cast<const void*>(&vsp_target_add)) != pristine);

        // Trampoline executes the original behaviour.
        REQUIRE(hook.original<BinaryFn>()(7, 8) == 15);

        // disable -> original behaviour, enable -> hijacked again
        REQUIRE(hook.disable().has_value());
        REQUIRE_FALSE(hook.active());
        REQUIRE(hook.valid());
        REQUIRE(call_add(2, 3) == 5);
        REQUIRE(snapshot(reinterpret_cast<const void*>(&vsp_target_add)) == pristine);
        REQUIRE(hook.enable().has_value());
        REQUIRE(hook.active());
        REQUIRE(call_add(2, 3) == 50);

        // Move keeps the hook installed; moved-from handle is empty.
        InlineHookHandle moved = std::move(hook);
        g_add_hook = &moved;
        REQUIRE_FALSE(hook.valid()); // NOLINT(bugprone-use-after-move)
        REQUIRE(hook.original_trampoline() == nullptr);
        REQUIRE(hook.disable().code() == ErrorCode::InvalidArgument);
        REQUIRE(moved.active());
        REQUIRE(call_add(1, 1) == 20);
    } // RAII: destructor unhooks

    g_add_hook = nullptr;
    REQUIRE(call_add(2, 3) == 5);
    REQUIRE(snapshot(reinterpret_cast<const void*>(&vsp_target_add)) == pristine);
    REQUIRE(manager.active_hook_count() == 0);
}

TEST_CASE("Inline hook reset() and move-assignment restore the previous target", "[hook][inline]") {
    HookManager manager;
    auto h1 = manager.create_inline(reinterpret_cast<Address>(&vsp_target_mul), reinterpret_cast<void*>(&detour_mul));
    REQUIRE(h1.has_value());
    InlineHookHandle handle = std::move(h1).value();
    REQUIRE(call_mul(3, 4) == -12);
    handle.reset();
    REQUIRE_FALSE(handle.valid());
    REQUIRE(call_mul(3, 4) == 12);
    handle.reset(); // idempotent

    // Assigning a new hook into a handle that owns one unhooks the old one.
    auto h2 = manager.create_inline(reinterpret_cast<Address>(&vsp_target_mul), reinterpret_cast<void*>(&detour_mul));
    REQUIRE(h2.has_value());
    handle = std::move(h2).value();
    REQUIRE(call_mul(3, 4) == -12);
    handle = InlineHookHandle{};
    REQUIRE(call_mul(3, 4) == 12);
    REQUIRE(manager.active_hook_count() == 0);
}

TEST_CASE("Inline hook rejects duplicates and invalid targets", "[hook][inline]") {
    HookManager manager;
    auto first = manager.create_inline(reinterpret_cast<Address>(&vsp_target_mul), reinterpret_cast<void*>(&detour_mul));
    REQUIRE(first.has_value());
    auto dup = manager.create_inline(reinterpret_cast<Address>(&vsp_target_mul), reinterpret_cast<void*>(&detour_mul));
    REQUIRE(dup.code() == ErrorCode::HookAlreadyActive);
    REQUIRE(call_mul(2, 2) == -4); // first hook unaffected
    first.value().reset();
    REQUIRE(call_mul(2, 2) == 4);

    // Released target can be hooked again.
    auto again = manager.create_inline(reinterpret_cast<Address>(&vsp_target_mul), reinterpret_cast<void*>(&detour_mul));
    REQUIRE(again.has_value());
    again.value().reset();

    int data = 0;
    REQUIRE(manager.create_inline(0, reinterpret_cast<void*>(&detour_mul)).code() == ErrorCode::InvalidArgument);
    REQUIRE(manager.create_inline(reinterpret_cast<Address>(&vsp_target_mul), nullptr).code() == ErrorCode::InvalidArgument);
    REQUIRE(manager.create_inline(reinterpret_cast<Address>(&data), reinterpret_cast<void*>(&detour_mul)).code() ==
            ErrorCode::InvalidArgument); // stack data is not executable
    REQUIRE(manager.create_inline(reinterpret_cast<Address>(&vsp_target_mul), &data).code() == ErrorCode::InvalidArgument);
    REQUIRE(call_mul(2, 2) == 4);
}

TEST_CASE("Inline hook handle outlives its HookManager", "[hook][inline]") {
    InlineHookHandle survivor;
    {
        HookManager manager;
        auto h = manager.create_inline(reinterpret_cast<Address>(&vsp_target_mul), reinterpret_cast<void*>(&detour_mul));
        REQUIRE(h.has_value());
        survivor = std::move(h).value();
    }
    REQUIRE(call_mul(5, 5) == -25);
    survivor.reset();
    REQUIRE(call_mul(5, 5) == 25);
}

TEST_CASE("Inline hook enable/disable is safe while another thread calls the target", "[hook][inline][stress]") {
    HookManager manager;
    auto created = manager.create_inline(reinterpret_cast<Address>(&vsp_target_add), reinterpret_cast<void*>(&detour_add));
    REQUIRE(created.has_value());
    InlineHookHandle hook = std::move(created).value();
    g_add_hook = &hook;

    // Legal outcomes: 9 (original) or 90 (detour). Under rapid toggling SafetyHook
    // migrates a thread that is inside the trampoline back to the same offset in
    // the target on disable(); if enable() re-patches before it leaves the
    // prologue, it re-enters the detour once more, yielding 9 * 10^k. Anything
    // else would be a torn / corrupted execution.
    std::atomic<bool> stop{false};
    std::atomic<uint64_t> calls{0};
    std::atomic<uint64_t> reentered{0};
    std::atomic<uint64_t> bad{0};
    std::atomic<int> first_bad{0};
    std::thread caller([&] {
        while (!stop.load(std::memory_order_relaxed)) {
            const int r = call_add(4, 5);
            if (r == 9 || r == 90) {
                // expected
            } else if (r == 900 || r == 9000 || r == 90000) {
                reentered.fetch_add(1, std::memory_order_relaxed);
            } else {
                int none = 0;
                first_bad.compare_exchange_strong(none, r);
                bad.fetch_add(1);
            }
            calls.fetch_add(1, std::memory_order_relaxed);
        }
    });

    for (int i = 0; i < 200; ++i) {
        REQUIRE(hook.disable().has_value());
        REQUIRE(hook.enable().has_value());
    }
    stop = true;
    caller.join();
    INFO("first unexpected result: " << first_bad.load() << ", re-entries: " << reentered.load());
    REQUIRE(bad == 0);
    REQUIRE(calls > 0);

    hook.reset();
    g_add_hook = nullptr;
    REQUIRE(call_add(4, 5) == 9);
}

// ===========================================================================
// VTable hooks
// ===========================================================================
namespace {

struct Widget {
    virtual int id() const;            // slot 0
    virtual int compute(int x) const;  // slot 1
    virtual ~Widget() = default;       // slot 2 (+ deleting dtor)
    int base{7};
};

__declspec(noinline) int Widget::id() const {
    volatile int v = 1000;
    return v + base;
}

__declspec(noinline) int Widget::compute(int x) const {
    volatile int v = x;
    v = v * base;
    return v;
}

using ComputeFn = int (*)(const Widget*, int);
using IdFn = int (*)(const Widget*);

VTableHookHandle* g_vt_hook = nullptr;
std::atomic<int> g_vt_calls{0};

int detour_compute(const Widget* self, int x) {
    ++g_vt_calls;
    const int original = g_vt_hook->original<ComputeFn>()(self, x);
    return original + 1;
}

int detour_id(const Widget*) { return -1; }

int call_compute(const Widget* volatile w, int x) { return w->compute(x); }
int call_id(const Widget* volatile w) { return w->id(); }

// The compiler knows vtables are immutable .rdata and may constant-fold plain
// reads of them; observe the hooked slot through a volatile read instead.
void* read_slot(void** slot) { return *static_cast<void* volatile*>(slot); }

int fake_fn_a(int) { return 1; }
int fake_fn_b(int) { return 2; }

} // namespace

TEST_CASE("VTable hook on an instance hijacks the slot and restores via RAII", "[hook][vtable]") {
    HookManager manager;
    Widget w;
    Widget other;
    other.base = 3;
    void** vtable = *reinterpret_cast<void***>(&w);
    void* const pristine_slot = read_slot(&vtable[1]);
    REQUIRE(call_compute(&w, 6) == 42);

    {
        auto created = manager.create_vtable(&w, 1, reinterpret_cast<void*>(&detour_compute));
        REQUIRE(created.has_value());
        VTableHookHandle hook = std::move(created).value();
        g_vt_hook = &hook;
        REQUIRE(hook.active());
        REQUIRE(hook.original_fn() == pristine_slot);
        REQUIRE(hook.slot() == &vtable[1]);
        REQUIRE(read_slot(&vtable[1]) == reinterpret_cast<void*>(&detour_compute));

        g_vt_calls = 0;
        REQUIRE(call_compute(&w, 6) == 43);
        REQUIRE(call_compute(&other, 6) == 19); // shared vtable: every instance is hooked
        REQUIRE(g_vt_calls == 2);
        REQUIRE(call_id(&w) == 1007);           // other slots untouched

        REQUIRE(manager.create_vtable(&w, 1, reinterpret_cast<void*>(&detour_compute)).code() == ErrorCode::HookAlreadyActive);

        // The vtable page keeps its original protection after the write.
        MEMORY_BASIC_INFORMATION mbi{};
        REQUIRE(::VirtualQuery(&vtable[1], &mbi, sizeof(mbi)) != 0);
        REQUIRE((mbi.Protect & 0xFF) == PAGE_READONLY);

        VTableHookHandle moved = std::move(hook);
        g_vt_hook = &moved;
        REQUIRE_FALSE(hook.active()); // NOLINT(bugprone-use-after-move)
        REQUIRE(call_compute(&w, 1) == 8);
    }
    g_vt_hook = nullptr;
    REQUIRE(read_slot(&vtable[1]) == pristine_slot);
    REQUIRE(call_compute(&w, 6) == 42);
    REQUIRE(manager.active_hook_count() == 0);
}

TEST_CASE("VTable hook by raw vtable pointer and explicit restore()", "[hook][vtable]") {
    HookManager manager;
    Widget w;
    void** vtable = *reinterpret_cast<void***>(&w);
    auto created = manager.create_vtable(vtable, 0, reinterpret_cast<void*>(&detour_id), false);
    REQUIRE(created.has_value());
    VTableHookHandle hook = std::move(created).value();
    REQUIRE(call_id(&w) == -1);
    REQUIRE(hook.restore().has_value());
    REQUIRE_FALSE(hook.active());
    REQUIRE(call_id(&w) == 1007);
    REQUIRE(hook.restore().code() == ErrorCode::InvalidArgument); // already released
}

TEST_CASE("VTable hook does not clobber a third-party re-hook on restore", "[hook][vtable]") {
    HookManager manager;
    // Writable fake vtable on the stack: { fake_fn_a, nullptr }
    void* fake_vtable[2] = {reinterpret_cast<void*>(&fake_fn_a), nullptr};
    auto created = manager.create_vtable(fake_vtable, 0, reinterpret_cast<void*>(&detour_mul), false);
    REQUIRE(created.has_value());
    VTableHookHandle hook = std::move(created).value();
    REQUIRE(read_slot(&fake_vtable[0]) == reinterpret_cast<void*>(&detour_mul));
    REQUIRE(hook.original_fn() == reinterpret_cast<void*>(&fake_fn_a));

    *static_cast<void* volatile*>(&fake_vtable[0]) = reinterpret_cast<void*>(&fake_fn_b); // someone else hooks on top of us
    REQUIRE(hook.restore().code() == ErrorCode::HookAlreadyActive);
    REQUIRE(read_slot(&fake_vtable[0]) == reinterpret_cast<void*>(&fake_fn_b)); // left untouched
    // Our detour may still be reached through the third party's chain, so the
    // handle keeps ownership and the original pointer stays valid.
    REQUIRE(hook.active());
    REQUIRE(hook.original_fn() == reinterpret_cast<void*>(&fake_fn_a));
    REQUIRE(manager.active_hook_count() == 1);
    REQUIRE(manager.create_vtable(fake_vtable, 0, reinterpret_cast<void*>(&detour_id), false).code() ==
            ErrorCode::HookAlreadyActive);

    // Third party unhooks (slot points at our detour again): restore now succeeds.
    *static_cast<void* volatile*>(&fake_vtable[0]) = reinterpret_cast<void*>(&detour_mul);
    REQUIRE(hook.restore().has_value());
    REQUIRE_FALSE(hook.active());
    REQUIRE(read_slot(&fake_vtable[0]) == reinterpret_cast<void*>(&fake_fn_a));
    REQUIRE(manager.active_hook_count() == 0);

    // reset() on an unrestorable slot releases the handle without touching it.
    auto again = manager.create_vtable(fake_vtable, 0, reinterpret_cast<void*>(&detour_mul), false);
    REQUIRE(again.has_value());
    *static_cast<void* volatile*>(&fake_vtable[0]) = reinterpret_cast<void*>(&fake_fn_b);
    again.value().reset();
    REQUIRE_FALSE(again.value().active());
    REQUIRE(read_slot(&fake_vtable[0]) == reinterpret_cast<void*>(&fake_fn_b));
    REQUIRE(manager.active_hook_count() == 0);
}

TEST_CASE("VTable hooks from two managers on one read-only page keep its protection", "[hook][vtable][stress]") {
    // Two independent managers hook different slots of the same read-only
    // vtable page concurrently; the page must end up read-only again and every
    // slot must be restored.
    void** page = static_cast<void**>(::VirtualAlloc(nullptr, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    REQUIRE(page != nullptr);
    for (int i = 0; i < 64; ++i) page[i] = reinterpret_cast<void*>(&fake_fn_a);
    DWORD old = 0;
    REQUIRE(::VirtualProtect(page, 4096, PAGE_READONLY, &old));

    std::atomic<int> failures{0};
    auto worker = [&](int first) {
        HookManager mgr;
        for (int round = 0; round < 200; ++round) {
            for (int i = first; i < 64; i += 2) {
                auto h = mgr.create_vtable(page, static_cast<std::size_t>(i), reinterpret_cast<void*>(&fake_fn_b), false);
                if (!h || !h.value().restore()) failures.fetch_add(1);
            }
        }
    };
    std::thread t1(worker, 0);
    std::thread t2(worker, 1);
    t1.join();
    t2.join();

    REQUIRE(failures == 0);
    for (int i = 0; i < 64; ++i) REQUIRE(read_slot(&page[i]) == reinterpret_cast<void*>(&fake_fn_a));
    MEMORY_BASIC_INFORMATION mbi{};
    REQUIRE(::VirtualQuery(page, &mbi, sizeof(mbi)) != 0);
    REQUIRE((mbi.Protect & 0xFF) == PAGE_READONLY);
    ::VirtualFree(page, 0, MEM_RELEASE);
}

TEST_CASE("VTable hook validates its inputs", "[hook][vtable]") {
    HookManager manager;
    void* fake_vtable[2] = {reinterpret_cast<void*>(&fake_fn_a), nullptr};
    REQUIRE(manager.create_vtable(nullptr, 0, reinterpret_cast<void*>(&detour_id)).code() == ErrorCode::InvalidArgument);
    REQUIRE(manager.create_vtable(fake_vtable, 0, nullptr, false).code() == ErrorCode::InvalidArgument);
    // Slot 1 holds nullptr -> not code -> index treated as out of range.
    REQUIRE(manager.create_vtable(fake_vtable, 1, reinterpret_cast<void*>(&detour_id), false).code() == ErrorCode::OutOfBounds);
    // Object whose vptr is null.
    struct FakeObject {
        void* vptr;
    } null_obj{nullptr};
    REQUIRE(manager.create_vtable(&null_obj, 0, reinterpret_cast<void*>(&detour_id)).code() == ErrorCode::NullPointerDereference);
    // Object pointer into freed memory.
    void* freed = ::VirtualAlloc(nullptr, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    REQUIRE(freed != nullptr);
    ::VirtualFree(freed, 0, MEM_RELEASE);
    REQUIRE(manager.create_vtable(freed, 0, reinterpret_cast<void*>(&detour_id)).code() == ErrorCode::AccessDenied);
    // Non-executable detour.
    int data = 0;
    REQUIRE(manager.create_vtable(fake_vtable, 0, &data, false).code() == ErrorCode::InvalidArgument);
    REQUIRE(read_slot(&fake_vtable[0]) == reinterpret_cast<void*>(&fake_fn_a));
    REQUIRE(manager.active_hook_count() == 0);
}

// ===========================================================================
// In-flight accounting / quiescence
// ===========================================================================
namespace {

HookManager* g_quiesce_manager = nullptr;
InlineHookHandle* g_slow_hook = nullptr;
std::atomic<bool> g_slow_entered{false};
std::atomic<bool> g_slow_release{false};

int detour_slow(int a) {
    InFlightGuard guard(g_quiesce_manager->in_flight_counter());
    g_slow_entered = true;
    while (!g_slow_release.load(std::memory_order_acquire)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return g_slow_hook->original<UnaryFn>()(a) + 100;
}

} // namespace

TEST_CASE("InFlightGuard counts active detours and wait_until_quiescent honours it", "[hook][quiescent]") {
    HookManager manager;
    g_quiesce_manager = &manager;
    REQUIRE(manager.in_flight() == 0);
    REQUIRE(manager.wait_until_quiescent(0));
    {
        auto g1 = manager.enter();
        InFlightGuard g2(manager.in_flight_counter());
        REQUIRE(manager.in_flight() == 2);
        REQUIRE_FALSE(manager.wait_until_quiescent(10));
    }
    REQUIRE(manager.in_flight() == 0);

    auto created = manager.create_inline(reinterpret_cast<Address>(&vsp_target_slow), reinterpret_cast<void*>(&detour_slow));
    REQUIRE(created.has_value());
    InlineHookHandle hook = std::move(created).value();
    g_slow_hook = &hook;
    g_slow_entered = false;
    g_slow_release = false;

    REQUIRE(hook.original<UnaryFn>()(5) == 10); // (5 + 3) * 2 - 6

    std::atomic<int> result{0};
    std::thread caller([&] { result = g_slow(5); });
    struct ReleaseOnExit { // never leave the caller blocked / unjoined if an assertion fails
        std::thread& t;
        ~ReleaseOnExit() {
            g_slow_release = true;
            if (t.joinable()) t.join();
        }
    } release_on_exit{caller};
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!g_slow_entered && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    REQUIRE(g_slow_entered);
    REQUIRE(manager.in_flight() == 1);

    // Unload sequence: unhook first (new calls take the original path) ...
    REQUIRE(hook.disable().has_value());
    REQUIRE(g_slow(5) == 10);
    // ... but a thread is still inside the detour: not quiescent yet.
    REQUIRE_FALSE(manager.wait_until_quiescent(50));

    g_slow_release = true;
    REQUIRE(manager.wait_until_quiescent(2000));
    caller.join();
    REQUIRE(result == 110); // detour completed through the still-valid trampoline
    REQUIRE(manager.in_flight() == 0);

    hook.reset();
    g_slow_hook = nullptr;
    g_quiesce_manager = nullptr;
    REQUIRE(g_slow(5) == 10);
}

TEST_CASE("frame_loop interface is usable as an abstract host", "[hook][frame]") {
    struct ManualHost final : IFrameLoopHost {
        FrameCallback cb;
        Result<void> attach(HookManager&, FrameCallback on_frame) override {
            cb = std::move(on_frame);
            return {};
        }
        void detach() override { cb = nullptr; }
        void tick(uint64_t i) {
            if (cb) cb(FrameContext{i, 1.0 / 60.0, nullptr});
        }
    };
    HookManager manager;
    ManualHost host;
    uint64_t frames = 0;
    REQUIRE(host.attach(manager, [&](const FrameContext& f) { frames += f.frame_index; }).has_value());
    host.tick(1);
    host.tick(2);
    host.detach();
    host.tick(3);
    REQUIRE(frames == 3);
}

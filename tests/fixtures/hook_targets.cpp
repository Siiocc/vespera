// Vespera test fixture: hook target functions living in their own DLL.
//
// Real deployments hook code in a *different* module (the game) than the one
// containing Vespera/SafetyHook. SafetyHook only applies its thread-trapping
// protection (temporarily non-executable target page + VEH RIP fix-up) when
// the target is outside SafetyHook's own module, so the tests hook these
// exported functions to exercise the production code path.
//
// noinline + volatile locals give every function a distinct, straight-line
// prologue long enough for a detour jump in both Debug and Release.

#define VSP_TARGET extern "C" __declspec(dllexport) __declspec(noinline)

VSP_TARGET int vsp_target_add(int a, int b) {
    volatile int acc = a;
    acc = acc + b;
    acc = acc ^ 0x5A5A;
    acc = acc ^ 0x5A5A;
    return acc;
}

VSP_TARGET int vsp_target_mul(int a, int b) {
    volatile int acc = a;
    acc = acc * b;
    acc = acc + 0x1111;
    acc = acc - 0x1111;
    return acc;
}

VSP_TARGET int vsp_target_slow(int a) {
    volatile int acc = a;
    acc = acc + 3;
    acc = acc * 2;
    acc = acc - 6;
    return acc;
}

// M4: parameterless "game loop" target for GenericTickHost / RuntimeContext.
static volatile long g_vsp_tick_calls = 0;

VSP_TARGET void vsp_target_tick() {
    volatile int acc = 7;
    acc = acc * 3;
    acc = acc ^ 0x2A2A;
    acc = acc ^ 0x2A2A;
    g_vsp_tick_calls = g_vsp_tick_calls + (acc == 21 ? 1 : 0);
}

VSP_TARGET long vsp_target_tick_calls() { return g_vsp_tick_calls; }

# Vespera

**English** | [简体中文](README_zh.md)

[![Windows CI](https://github.com/Siiocc/vespera/actions/workflows/ci.yml/badge.svg)](https://github.com/Siiocc/vespera/actions/workflows/ci.yml)
[![Software DOI](https://zenodo.org/badge/DOI/10.5281/zenodo.24630217.svg)](https://doi.org/10.5281/zenodo.24630217)
[![Paper DOI](https://zenodo.org/badge/DOI/10.5281/zenodo.24630412.svg)](https://doi.org/10.5281/zenodo.24630412)
![C++20](https://img.shields.io/badge/C%2B%2B-20-00599C?logo=cplusplus)
![Platform](https://img.shields.io/badge/platform-Windows%20x64-0078D6?logo=windows)
![Graphics](https://img.shields.io/badge/hooks-DXGI%20(D3D11%2FD3D12)%20%7C%20OpenGL-5C2D91)
![SIMD](https://img.shields.io/badge/SIMD-SSE2%20%7C%20AVX2-orange)
![Lua](https://img.shields.io/badge/scripting-Lua%205.4%20(sol2)-2C2D72?logo=lua)
![Tests](https://img.shields.io/badge/tests-90%20passing-brightgreen)
![License](https://img.shields.io/badge/license-MIT-green)

**Vespera** is a Windows x64 C++20 framework for **non-destructive, read-only runtime observation and diagnostics** of modern 3D game engines (D3D11 / D3D12 / OpenGL). It loads into an already running, unmodified game, observes its memory and frame loop without writing to game memory or game files, and unloads again cleanly, leaving the process running.

The same runtime also carries the cooperative-multiplayer retrofitting layer (lock-free network bridge, state sync, scene barrier) described in the paper. Vespera is the runtime companion of [**mem-pointer-lab**](https://github.com/Siiocc/mem-pointer-lab) ([paper DOI 10.5281/zenodo.24587442](https://doi.org/10.5281/zenodo.24587442)), which finds ASLR-invariant multi-level pointer chains offline.

> Every number in this README comes from a CSV in [`results/`](results/). Real-game numbers were measured on one desktop machine (Windows 11, MSVC 2022 Release) and vary between runs; ranges are given where runs differ.

## Key features

- **DXGI `Present` hook with Clean Unload, D3D12 included.** `Dx11FrameHost` inline-hooks `IDXGISwapChain::Present` in `dxgi.dll`. That code is shared by D3D11 and D3D12 swap chains, so it also delivers frames from D3D12 games (a unit test covers a D3D12 flip-model swap chain). A **7-step quiescent Clean Unload** drains in-flight callbacks, unloads adapters, removes the hooks and frees the runtime.
  - **68 / 68** inject → run → unload cycles on two commercial D3D12 games (Unreal Engine 5 and Capcom RE Engine), alternating C++ DLL and Lua adapters. Every target stayed alive, every module was gone afterwards, and the runtime logs contain **zero** warn / error lines.
  - On Devil May Cry 5 this held with a third-party **REFramework** (`dinput8.dll`) loaded in the same process and hooking the same `Present` (53 / 53 cycles).
- **Hot-reloadable C++ DLL and Lua adapters.** `IGameAdapter` plugins are shadow-copied before loading (the original DLL stays rebuildable); Lua scripts run in sol2 with a curated API.
- **16-slot VAD-region safe-read cache, short-TTL negative cache, circuit breaker.**
  - `LocalMemoryAccessor` validates reads with `VirtualQuery` and copies inside an SEH guard (freed / guard / no-access pages return `AccessDenied`, never crash; a consumed `PAGE_GUARD` is re-armed).
  - Validated regions are cached in 16 slots. On the two commercial games, the cached read p50 was **32.1–53.0 ns** vs **549–997 ns** per uncached `VirtualQuery` read: **13.7×–21.4×** at p50 (17.1× on Jusant and 17.4× on the first Devil May Cry 5 run) and **64×–427×** in the mean, because `VirtualQuery` has a heavy tail in 17k–22k-region, 8–10 GiB processes (p99 up to 205 µs).
  - **Negative cache** (TTL 100 ms, `negative_cache_ttl_ms = 0` to disable): an unreadable region (`MEM_FREE`, `MEM_RESERVE`, `PAGE_NOACCESS`, `PAGE_GUARD`) is remembered as an Invalid slot, and reads into it fail without a syscall or a dereference. In a controlled `VirtualFree` fault-injection test (300 good reads, free, 800 reads) it cut `VirtualQuery` calls after the free from **799 to 1** (~800×) and the failed-read p50 from ~350–490 ns to ~85–107 ns.
  - **Circuit breaker** (`max_consecutive_failures = 3`, 0 to disable): a probe address that fails N times in a row is retired, bounding a dead address to N failed reads (3 instead of 1,600 in the same test).
- **SIMD signature scanning.** IDA-style wildcard patterns with scalar / SSE2 / AVX2 kernels that always return identical hits: up to 9.14 GiB/s on synthetic buffers, and 6.1–8.8 GiB/s (7.5–13.6× over scalar) on Devil May Cry 5's 69.3 MiB of code.
- **Cooperative-multiplayer layer.** Lock-free 64-byte-aligned SPSC `NetBridge` (game-thread cost 8.0 µs p50 vs 63.0 µs direct I/O), ENet / Steamworks P2P / loopback-with-impairment transports, `StateSyncBus`, and an epoch-fenced `SceneTransitionBarrier` (0 deadlocks in 300 fault-injected trials).

## Real-engine results

All targets are unmodified retail builds started normally by a person; the bench scripts only attach to the running process. "Callback" is the full Vespera pipeline per `Present` (or `wglSwapBuffers`).

| | Godot 4.3 (OpenGL) | Jusant — Unreal Engine 5 (D3D12) | Devil May Cry 5 — RE Engine (D3D12, REFramework loaded) | Silver Pines — Unity 6 IL2CPP (C# Refactor, v1.0.0) |
|---|---|---|---|---|
| Process / Build | — | 22,298 VAD regions, 8,120 MiB committed | 17,405–18,728 regions, 9,164–10,658 MiB | Steam build `26489514` (`GameAssembly.dll`, AppID 2333000) |
| Signature scan (code size, hits) | — | 104.1 MiB, 35,620 hits | 69.3 MiB, 23,571 hits | N/A (IL2CPP metadata: 131 / 131 checks pass) |
| Scan scalar → SSE2 / AVX2 | — | 0.73 → 3.78 / 4.33 GiB/s | 0.49–0.94 → 6.1–7.6 / 6.1–8.8 GiB/s | N/A (managed BepInEx 6 IL2CPP host) |
| Cached / uncached read p50 | — | 32.1 / 548.6 ns | 34.7–53.0 / 592.9–996.5 ns | N/A (793 LoC pure .NET `Net/Core` + 63 LoC `CoopHost`) |
| Frame rate during probe | 290–296 FPS | 105.6 FPS | 139.9–264.5 FPS | Live dual-instance co-op verified (0 runtime errors) |
| Callback p50 / p95 / mean | 5.9–7.1 / 16.6–17.5 / 9.1–9.3 µs | 7.6 / 12.9 / 8.55 µs | 8.1–15.8 / 13.2–27.0 / 8.9–17.6 µs | 100% Protocol 6 wire-compatible; 48 / 48 offline tests |
| Callback share of frame time | ≈ 0.26–0.27 % | ≈ 0.09 % | ≈ 0.2–0.3 % | Background UDP bridge + 81,573-char save sync & reload |
| Clean Unload cycles | 20 / 20 | 15 / 15 | 53 / 53 (15 + 15 + 15 + 4 + 4) | Clean disconnect verified (BepInEx managed lifecycle) |
| Per-cycle unload time | 97–147 ms | 125–178 ms | 111–176 ms | N/A (managed lifecycle) |

Notes, stated plainly:

- **Read failures on Devil May Cry 5.** The first run (before the negative cache and circuit breaker existed) hit 1,662 failed frame-probe reads: the game freed one of the six sampled heap blocks during the 8 s window. Every read failed safely (no crash, no write), but each one paid a `VirtualQuery`, doubling the probe cost (p50 10.6 µs vs 4.8 µs without failures). The four later runs (2 × 8 s, 2 × 60 s in combat, ~30.6k frames) never saw a probe address freed, so the mitigations were **not** exercised in the live game; their effect is measured by the controlled tests above and by a D3D12 stand-in process that freed a block on its own. With no failures, enabling them showed no measurable overhead.
- `native_device` is `nullptr` on D3D12 (a D3D12 swap chain has no `ID3D11Device`), which is expected.
- The C++ adapter's first frame arrives 280–620 ms after injection because it enumerates ~20k VAD regions before the hook is attached; the render thread is never blocked. Lua adapters reach the first frame in 120–290 ms and cost ~2–3× the C++ callback (one cross-language call per read).

### Architectural Transferability: Unity 6 IL2CPP (`Silver Pines Coop` v1.0.0)

Beyond native C++ injection, Vespera's layer boundaries were validated on a commercial **Unity 6000.3.15f1 IL2CPP** title (*Silver Pines*, Steam AppID 2333000) by refactoring the monolithic v0.7.0 co-op mod (5,603 LoC, of which 2,296 LoC / 41.0% was non-game networking, hooking, and test plumbing) into **v1.0.0**:

- **Layer decomposition**: Replaced the 1,137-LoC monolithic `SteamNetManager` and 100-LoC `LocalLink` with a **793-LoC pure .NET, Unity-free `Net/Core`** (`ITransport`, lock-free `SpscQueue`, dual-mode `NetBridge`, `CoopSession`), three pluggable transports (`SteamLobbyTransport`, `LocalUdpTransport`, `LoopbackTransport`), and a **63-LoC** `CoopHost` MonoBehaviour.
- **Verification**: Preserved **100% byte-identical Protocol 6 wire compatibility** with v0.7.0, unlocked **48 / 48 offline .NET unit tests** (previously 0 without launching Unity), passed **131 / 131** IL2CPP metadata compatibility checks against `GameAssembly.dll`, and passed **live dual-instance verification** (Steam build `26489514`) with zero errors (UDP bridging, room sync, bidirectional teleportation, 81,573-character full save transfer with level reload, and clean disconnect).

### Controlled Safe-Read Experiments (`safe_read_stress`, Tier 1)

**What makes `VirtualQuery` validation expensive** ([`results/virtualquery_cost_sweep.csv`](results/virtualquery_cost_sweep.csv), Fig. 10). The cost is set by the resident run of identically-protected pages *after* the queried address (the kernel walks it to report `RegionSize`), not by the number of VADs. A page-granular `QueryWorkingSetEx` check does not walk, so its cost is constant:

| Factor varied | `VirtualQuery` per read (p50) | Page query per read (p50) | Region cache (p50) |
|---|---:|---:|---:|
| 302 → 65,586 VADs (4 KiB regions) | 250 → 281 ns (flat) | | 31 ns |
| + 4 threads churning `VirtualAlloc`/`VirtualFree` | 0.4–0.6 µs | | 38–50 ns |
| Resident run 4 KiB → 1 MiB → 16 MiB → 64 MiB | 356 ns → 2.2 µs → 57 µs → **682 µs** | **300–306 ns (flat)** | 31–38 ns |
| 64 spans cycling through 16 slots (capacity overflow) | 253 ns | | 308 ns (miss ratio 1.0, 17–22% slower) |

**Concurrent `PAGE_GUARD` race** ([`results/guard_race_stress.csv`](results/guard_race_stress.csv), [`results/guard_period_sweep.csv`](results/guard_period_sweep.csv), Fig. 12). A host thread arms a guard page and touches it, expecting one fault; then disarms it and touches it, expecting none. Four readers read the same page concurrently. 8,160,500 host cycles over 271 runs, 0 crashes, 0 wrong values. Adversarial (back-to-back, ~26 µs per host cycle):

| Read strategy (4 readers) | Missed tripwires, unpaced | Missed, 300 FPS bursts | Availability, 300 FPS |
|---|---:|---:|---:|
| SEH only, no re-arm | 99.96% | 1.57% | 96.9% |
| `VirtualQuery` per read + re-arm | 1.18% | 0.048% | 48.3% |
| Region cache, TTL 0 | 49.7% | 0.91% | 75.7% |
| Region cache, TTL 1 / 10 / 100 ms | 2.11% / 0.25% / 0.021% | 0.31% / 0.12% / 0.016% | 31.4% / 10.9% / 1.1% |
| **Guard sentinels + TTL 100 ms (default)** | **1.19%** | **0.059%** | **67.7%** |

Re-arming is necessary but not sufficient: 23–77% of the guards a reader consumes are still missed by a concurrently probing host, so guard preservation is a *bounded* property. A zero-parameter interference model ([`scripts/fit_guard_model.py`](scripts/fit_guard_model.py) → [`results/guard_model_fit.csv`](results/guard_model_fit.csv)) predicts availability `A = A0 / (1 + qT/P)` and lost tripwires `M = (m q / A0) · A` from the TTL-0 runs alone. A negative cache of any TTL therefore only slides along a fixed line (`M/A` = 0.010–0.014 for every TTL at 300 FPS). **Guard sentinels** leave that line (`M/A` = 0.0009, same as per-read `VirtualQuery`). Any region in which a guard was observed is taken out of the cache and checked per read with `QueryWorkingSetEx`, never touching a guarded page. In the toggle-period sweep (P = 0.1–200 ms) they keep ≥ 95% availability and lose 20 tripwires in 151,500 cycles (about one per region lifetime); the plain TTL-100 cache loses 252 and refuses up to 90% of reads.

```powershell
out\build\msvc-x64-release\bin\Release\safe_read_stress.exe --mode vq --csv results
out\build\msvc-x64-release\bin\Release\safe_read_stress.exe --mode guard --csv results
out\build\msvc-x64-release\bin\Release\safe_read_stress.exe --mode period --csv results
python scripts\fit_guard_model.py
```

### Head-to-Head Baseline: Vespera vs. Frida 16.7.19

Equivalent 16× `uint32` read-only workload on identical 60 Hz `dummy_game_tick` hooks ($n=10$ independent runs each, [`results/frida_vs_vespera_equiv16.csv`](results/frida_vs_vespera_equiv16.csv), plus end-to-end & 20-cycle lifecycle CSVs):

| Equivalent read mode ($n=10$ runs) | p50 (µs) | 95% Bootstrap CI (µs) | p99 (µs) | vs. Vespera Lua | Exact Mann-Whitney $U$ / Cliff's $\delta$ |
|---|---:|---|---:|---:|---|
| Uninjected baseline | 1.05 | `[1.00, 1.15]` | 3.65 | — | — |
| **Vespera Lua** (16 safe reads, VAD cache + SEH) | **23.55** | **`[22.20, 24.20]`** | **68.70** | **1.00×** | — |
| Frida 16.7.19 (raw `readU32`) | 46.85 | `[44.50, 47.80]` | 145.85 | 1.99× slower | $U=0,\; p=1.08\times 10^{-5},\; \delta=+1.00$ |
| Frida 16.7.19 (`readU32` in `try/catch`) | 47.45 | `[45.70, 48.00]` | 145.45 | 2.01× slower | $U=0,\; p=1.08\times 10^{-5},\; \delta=+1.00$ |
| Frida 16.7.19 (ranges cached at load) | 66.65 | `[63.70, 67.45]` | 195.40 | 2.83× slower | $U=0,\; p=1.08\times 10^{-5},\; \delta=+1.00$ |
| Frida 16.7.19 (live `findRangeByAddress` per read) | 1,389.30 | `[1,366.2, 1,440.5]` | 2,262.45 | 58.99× slower | $U=0,\; p=1.08\times 10^{-5},\; \delta=+1.00$ |

Both sides read the same 16 addresses (found by the same byte signature). Frida's `readU32` already throws on an access violation, so the ~2× gap against the exception-guarded and range-cached variants is the headline result; the live-query variant is an upper bound on naive validation cost.

In full end-to-end runs (`frida_vs_vespera_frame.csv`), Vespera's C++ adapter (13.8 µs p50) also outperforms Frida's empty `noop` hook (17.0 µs). In 20-cycle attach/detach stress (`frida_vs_vespera_lifecycle.csv`), both achieved 20 / 20 survival and module removal; note that teardown semantics differ—Frida detaches a JS session in 1.7 ms without draining background transport threads or a 50 ms quiescent grace barrier, whereas Vespera's 7-step Clean Unload (227.4 ms) trades one-time teardown time for deterministic unload safety and about 2× lower per-frame hot-path latency than Frida's exception-guarded reads.

## Architecture

| Module | Contents |
|---|---|
| `vespera::memory` | `LocalMemoryAccessor` (cached, SEH-guarded), `ExternalMemoryAccessor`, `PatternScanner` (scalar/SSE2/AVX2), `PointerChain`, `MemoryWatcher`, `AddressProbeSet` (circuit breaker) |
| `vespera::hook` | SafetyHook inline / VTable hooks with per-hook `InFlightGuard`; `Dx11FrameHost` (DXGI `Present`), `OpenGlFrameHost` (`wglSwapBuffers`), `GenericTickHost` |
| `vespera::net` | SPSC `NetBridge`, `ITransport` (ENet, Steamworks P2P, loopback + impairment), `StateSyncBus`, `SceneTransitionBarrier` |
| `vespera::script` | `IGameAdapter` C++ plugin ABI with shadow-copy hot reload, sandboxed Lua 5.4 / sol2 host |
| `RuntimeContext` | Owns every subsystem (no global singletons), reads `vespera.ini`, runs the 7-step Clean Unload |
| `vespera_runtime.dll` / `vespera_injector.exe` | Injectable runtime and a `CreateRemoteThread`/`LoadLibraryW` injector with `--unload` and `--check-loaded` |

Engineering rules: `/std:c++20 /W4 /WX` with zero warnings, `Result<T>` errors (no exceptions across the host boundary), SEH only in plain-C helpers, no global mutable business state.

## Build and test (Windows x64, Visual Studio 2022)

```powershell
cmake --preset msvc-x64-release
cmake --build --preset msvc-x64-release
ctest --preset msvc-x64-release --output-on-failure   # 92 Catch2 tests
```

Dependencies (SafetyHook, Zydis, ENet, Lua, sol2, spdlog, Catch2) are fetched by CMake. The optional Steamworks P2P backend needs `$env:STEAMWORKS_SDK_DIR` set before configuring.

### Runtime configuration (`vespera.ini`)

The runtime reads `%VESPERA_CONFIG%`, or `vespera.ini` next to `vespera_runtime.dll`:

```ini
[hook]
hook_mode = dx11              ; dx11 (DXGI Present, also D3D12) | opengl | generic_tick
[script]
plugin_dll = ue5_probe.dll    ; or: lua_script = ue5_dx11_probe.lua
[runtime]
log_file = vespera_{pid}.log
enable_hotkey = true          ; END key triggers Clean Unload
[memory]
negative_cache_ttl_ms = 100   ; 0 disables the negative cache
max_consecutive_failures = 3  ; 0 disables the probe circuit breaker
```

## Reproducing the results

Synthetic and in-repo benchmarks:

```powershell
powershell -ExecutionPolicy Bypass -File tests/e2e_smoke.ps1      # dummy game, 50 Clean Unload cycles
python scripts/plot_architecture.py
python scripts/plot_paper_figures.py                             # paper/figures from results/*.csv
```

Real-game benchmarks need a game you own, **started by you** (the scripts never launch, kill or modify a game; they attach to the running process, read only, and remove their temporary files afterwards):

```powershell
# Jusant (UE5, D3D12): start it from Steam, reach the main menu, then
powershell -ExecutionPolicy Bypass -File tests/ue5_jusant_bench.ps1
# Devil May Cry 5 (RE Engine): start it, reach a menu or 3D scene, then
powershell -ExecutionPolicy Bypass -File tests/reengine_dmc5_bench.ps1
# ablation: both mitigations off
powershell -ExecutionPolicy Bypass -File tests/reengine_dmc5_bench.ps1 -NegativeCacheTtlMs 0 -MaxConsecutiveFailures 0 -OutDir out\bench_m7_off
```

Exit codes: 0 all checks passed, 1 a check failed, 2 game not running or not rendering yet, 3 missing build outputs, 4 (DMC5 script) Phase 1 injection or hook refused; the script then unloads, prints the raw error and stops without retrying.

## Repository layout

```
include/vespera/   public headers          core/        core library sources
backends/          ENet / Steam / hooks     runtime_dll/ vespera_runtime.dll
plugins/           dummy_coop, godot4_coop, ue5_probe (engine-agnostic read-only probe)
tools/injector/    vespera_injector         examples/    dummy game and benchmarks
tests/             Catch2 tests + bench scripts
results/           archived benchmark CSVs (see results/README.md)
paper/             IEEE manuscripts and figures   scripts/  plotting scripts
```

## Scope and ethics

Vespera is meant for observing and diagnosing software you own: single-player games, legacy software instrumentation, automated QA, and cooperative-multiplayer retrofitting of single-player titles. It contains no anti-cheat bypass, kernel driver, code-integrity evasion or obfuscation. If injection or hooking is refused, it stops and reports the error instead of working around it. Do not use it against online or competitive games, or in violation of a game's terms of service.

## Citation

See [`CITATION.cff`](CITATION.cff) (software DOI [10.5281/zenodo.24630217](https://doi.org/10.5281/zenodo.24630217), paper DOI [10.5281/zenodo.24630412](https://doi.org/10.5281/zenodo.24630412)).

## License

[MIT](LICENSE) © 2026 Siyuan Li

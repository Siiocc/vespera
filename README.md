# Vespera

[![Software DOI](https://zenodo.org/badge/DOI/10.5281/zenodo.24630217.svg)](https://doi.org/10.5281/zenodo.24630217)
[![Paper DOI](https://zenodo.org/badge/DOI/10.5281/zenodo.24630412.svg)](https://doi.org/10.5281/zenodo.24630412)

**Vespera** is an open-source, Windows x64 C++20 runtime engine for **non-invasive memory probing and cooperative multiplayer retrofitting** in closed-source 3D games and legacy software.

It serves as the runtime systems companion to [**mem-pointer-lab**](https://github.com/Siiocc/mem-pointer-lab) ([Paper DOI: 10.5281/zenodo.24587442](https://doi.org/10.5281/zenodo.24587442)), turning ASLR-invariant multi-level pointer chains into a live, frame-synchronized, networked runtime without engine source code or PDB symbols.

## Key Capabilities

- **`vespera::memory`**: In-process (`LocalMemoryAccessor`) and cross-process (`ExternalMemoryAccessor`) memory access, AVX2/SSE2 wildcard `PatternScanner` (up to **9.14 GiB/s**), `PointerChain`, and `MemoryWatcher`. Includes a **16-slot VAD-region read cache with SEH `PAGE_GUARD` re-arming** (10.1×–14.8× microbenchmark speedup; **8.3×** host callback speedup on live Godot 4.3).
- **`vespera::hook`**: SafetyHook inline detours & VTable patching with per-hook `InFlightGuard` quiescence, plus `Dx11FrameHost` (`Present`), `OpenGlFrameHost` (`wglSwapBuffers`), and `GenericTickHost`.
- **`vespera::net`**: Lock-free 64B-aligned SPSC `NetBridge` isolating the game thread (**8.0 µs** p50 vs. 63.0 µs direct I/O) from async `ITransport` polling (`ENetTransport` UDP, `SteamP2PTransport` AppID 480, `LoopbackTransport` with impairment injection), paired with `StateSyncBus` and an epoch-fenced `SceneTransitionBarrier` (**0 deadlocks** across 300 fault-injected trials).
- **`vespera::script`**: Hot-reloadable `IGameAdapter` via **shadow-copied C++ plugin DLLs** and **sandboxed Lua/Sol2 scripts** (e.g., 68-LoC `godot4_coop.lua`).
- **7-Step Quiescent Clean Unload**: Deterministic teardown (`END` hotkey or programmatic trigger) with **100% target survival** across 50 dummy-target + 20 live Godot 4.3 inject/unload cycles.

## Quick Start (Windows x64, MSVC 2022)

```powershell
# Configure & build Release (C++20, /W4 /WX)
cmake --preset msvc-x64-release
cmake --build --preset msvc-x64-release

# Run all 84 Catch2 unit & integration tests
ctest --preset msvc-x64-release --output-on-failure
```

Optional Steamworks P2P backend: set `$env:STEAMWORKS_SDK_DIR` before configuring to enable `vespera_net_steam`.

## Reproducing Paper Benchmarks & Figures

All archived benchmark CSVs are stored in [`results/`](results/). To regenerate all IEEE two-column figures (`paper/figures/fig1`–`fig7`):

```powershell
python scripts/plot_architecture.py
python scripts/plot_paper_figures.py
```

The IEEEtran paper sources are in [`paper/main.tex`](paper/main.tex) (preprint) and [`paper/main_anonymous.tex`](paper/main_anonymous.tex) (double-blind).

## Ethical Scope

Vespera is intended strictly for cooperative retrofitting of single-player games, legacy software instrumentation, and automated QA diagnostics. It includes no anti-cheat bypass, kernel driver, or obfuscation-evasion mechanisms and must not be used to tamper with competitive online titles.

## License

[MIT](LICENSE)

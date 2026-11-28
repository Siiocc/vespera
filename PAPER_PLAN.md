# Vespera — IEEE Paper Master Plan & Milestone 5 Evaluation Spec (`PAPER_PLAN.md`)

## 1. Research Positioning & Continuity with Paper 1 (`mem-pointer-lab`)

- **Author & Affiliation**: Siyuan Li, China University of Mining and Technology (`sii@cumt.edu.cn`)
- **Paper 1 (Predecessor, cited directly)**:
  *Efficient Dynamic Memory Identification and Multi-Level Pointer Chain Localization for Modern 3D Game Engines via CSR Graphs and Asymmetric Bidirectional Pruning*, Zenodo Preprint DOI `10.5281/zenodo.24587442` / Software DOI `10.5281/zenodo.24586921` (`mem-pointer-lab`).
- **Paper 2 (This Work — `Vespera`)**:
  - **Working Title**: *Vespera: Non-Invasive Runtime Memory Probing and Multiplayer Retrofitting for Unmodified Single-Player 3D Games*
  - **Target Venues**: IEEE Transactions on Games (ToG) / IEEE Conference on Games (CoG) / Software: Practice and Experience (SPE) / ICSE-SEIP or Tool Track.
  - **Core Closed-Loop Story**: Paper 1 solves *offline* external pointer-chain discovery on stripped 64-bit 3D engines (recovering `"Godot_v4.3-stable_win64.exe"+0x7E38260 -> [0x3F0, 0x98, 0x58, 0x10, 0x424/0x454]` on unmodified Godot 4.3-stable). **Paper 2 (`Vespera`) closes the full loop**: consuming those recovered ASLR-invariant pointer chains at runtime to non-invasively retrofit unmodified single-player binaries into live multiplayer sessions—decoupling rendering-thread hooking, lock-free networking, epoch-fenced scene barriers, and hot-reloadable C++/Lua adapters so developers never rewrite engine plumbing per game.

## 2. Empirical Motivation: Retrospective Audit of `silver-pines-coop` (Unity 6000.3 IL2CPP)

Measured directly on `D:\Documents\NC\silver-pines-coop\src` (v0.7.0, 22 C# files, non-blank/non-comment LoC):

| Subsystem Category | Files | LoC | Share | Reusable Across Engines? |
| :--- | :--- | ---: | ---: | :--- |
| Transport & Steamworks P2P (`Net/`, `Steam/`) | `SteamNetManager.cs` (1,137), `SteamCallbackPump.cs` (123), `SteamNative.cs` (94), `Packets.cs` (98) | 1,452 | 25.9% | No (coupled to BepInEx/C#) |
| Runtime Hooks & Low-Level Probing (`Game/`, `Plugin.cs`) | `Plugin.cs` (138), `Il2CppRaw.cs` (226), `SaveLoadHook.cs` (142), `GameAccess.cs` (88), `FocusPauseHook.cs` (45) | 639 | 11.4% | No (Unity IL2CPP only) |
| Local Multi-Instance Harness (`LocalTest/`) | `LocalLink.cs` (100), `TestWindow.cs` (105) | 205 | 3.7% | No |
| **Subtotal: Non-Game Infrastructure Absorbed by Vespera** | **10 files** | **2,296** | **41.0%** | **Replaced by `vespera_core` + backends** |
| Game-Specific Sync Logic (`Sync/`) | 12 files (`WorldSync`, `SaveSync`, `ProgressSync`, `FollowSync`, `LocalPlayer`, `Puppet`, etc.) | 3,307 | 59.0% | Game-specific |
| **Total (`silver-pines-coop` v0.7.0)** | **22 files** | **5,603** | **100.0%** | — |

In contrast, Vespera's reusable engine (`vespera_core` + backends + runtime DLL + injector = 7,237 LoC) reduces per-game adapter effort to **120 LoC (C++ `dummy_coop.dll`)**, **68 LoC (Lua `dummy_coop.lua`)**, and **~55–70 LoC (Lua `godot4_coop.lua`)** across completely different native/3D targets.

## 3. IEEEtran Paper Outline & Figure/Table Mapping

1. **Section I: Introduction** — Problem of retrofitting closed-source/unmodified single-player games into co-op; 41% duplicated plumbing in `silver-pines-coop`; 4 key contributions; Ethical Scope statement (strictly single-player preservation/co-op retrofitting & self-owned/open-source binaries, zero anti-cheat bypass).
2. **Section II: Background & System Challenges** — Loader Lock constraints in DLL injection; 60Hz game-loop vs UDP congestion control mismatch; black-box scene transition dangling pointers & deadlocks; safe unmapping (`FreeLibraryAndExitThread`) races.
3. **Section III: Vespera Architecture & Lifecycle Model** — Architecture diagram (`Fig. 1`); zero-singleton `RuntimeContext`; `DllMain` bootstrap + Dekker `seq_cst` 7-step Clean Unload protocol (`Algorithm 1` / state flow).
4. **Section IV: Core Subsystems**
   - A. `vespera::memory` & `vespera::hook`: SEH-isolated safe reads, AVX2/SSE2 IDA pattern scanner, zero-alloc `PointerChain` & `MemoryWatcher`, SafetyHook inline + VTable RAII + DX11/OpenGL/GenericTick hosts.
   - B. `vespera::net`: Dual-backend `ITransport` (ENet UDP / Steamworks P2P AppID 480) + lock-free SPSC `NetBridge` + dual-channel separation.
   - C. `StateSyncBus` & Epoch-Fenced `SceneTransitionBarrier`: Formal state machine (`InWorld -> Transitioning -> WaitingForPeers -> InWorld`), dynamic disconnect quorum recalculation, timeout abort & stale-epoch fencing (`Algorithm 2`).
   - D. `vespera::script`: Shadow-copy ABI-checked C++ DLL hot-reload vs sandboxed Lua 5.4 / Sol2 fault-isolated scripting.
5. **Section V: Comprehensive Evaluation**
   - **Exp 1 — Memory & Probe Micro-Benchmarks (`Fig. 2`, `bench_m5/memory_hook_bench.csv`)**: AVX2 vs SSE2 vs Scalar IDA pattern scanning throughput (GiB/s) + 4-level `PointerChain` / `MemoryWatcher` latency (ns).
   - **Exp 2 — Thread Decoupling & Weak-Network Transport (`Fig. 3`, `bench_m2/bridge_isolation.csv` + `bench_m2/transport_impairment.csv`)**: 2.5×–6.0× P99 Game Thread jitter reduction + elimination of ENet 6.2% spurious frame-rate congestion drops; Reliable vs Unreliable latency blow-up (5× at 10% loss) justifying dual channels.
   - **Exp 3 — Epoch-Fenced Scene Barrier Fault Injection (`Table I` / `Fig. 4`, `bench_m3/scene_barrier_eval.csv`)**: 3-node 300-trial matrix (0 deadlocks, 100% convergence under 10% loss/50ms jitter, asymmetric 50/500ms loads, mid-transition disconnect, timeout abort + stale-epoch drop + 50/50 recovery).
   - **Exp 4 — Adapter Overhead & Live E2E Clean Unload (`Fig. 5`, `bench_m3/script_overhead.csv` + `bench_m4/e2e_frame_overhead.csv` + `bench_m4/clean_unload_stress.csv`)**: 2.6 μs Native vs 3.8 μs Lua micro-cost; 0.21%–0.37% of 60Hz frame budget live; 20× faster Lua hot-reload; 50/50 consecutive zero-crash Clean Unload cycles.
   - **Exp 5 — Real 3D Engine Validation & Industrial Case Study (`Fig. 6` & `Table II`, `bench_m5/godot4_e2e_eval.csv` + `bench_m5/godot4_clean_unload.csv` + `silver-pines-coop` LoC table)**:
     - Live unmodified **`Godot_v4.3-stable_win64.exe`** (OpenGL 3.3, 40 NPCs, ~166 MiB heap) retrofitted into 2-instance synchronized 3D multiplayer using Paper 1's exact 5-level C++ pointer chain + ~60-LoC Lua script (`godot4_coop.lua`): live 3D position sync accuracy/latency, real 3D frame-time overhead (< 1%), and 20/20 Clean Unload survival!
     - Retrospective comparison with `silver-pines-coop` (5,603 LoC Unity IL2CPP mod vs Vespera adapter LoC).
6. **Section VI: Threats to Validity, Limitations & Ethics** — Anti-cheat scope boundary, C++ ABI compiler matching for native plugins, star-topology host bottleneck, single-player physics determinism limits.
7. **Section VII: Related Work & Conclusion** — DBI (Pin/DynamoRIO/Frida), game modding frameworks (BepInEx/Reloaded-II/SKSE), custom co-op mods (Skyrim Together/Subnautica Nitrox), and Paper 1 (`mem-pointer-lab`).

---

## 4. Milestone 5 (M5): Paper Evaluation Pack (Claude CLI Implementation Scope)

### Files to Implement
1. **OpenGL Render Hook Backend (`backends/hook_render/`)**:
   - `backends/hook_render/include/vespera/hook/opengl_frame_host.hpp`
   - `backends/hook_render/src/opengl_frame_host.cpp`（基于 `opengl32.dll!wglSwapBuffers` + `HookManager::create_inline` + `InFlightGuard`，兼容 `RuntimeConfig` 新增 `hook_mode = opengl`）
   - 更新 `include/vespera/core/runtime.hpp`、`core/src/runtime.cpp`、`runtime_dll/src/dll_main.cpp`、`tests/test_runtime.cpp` 支持 `HookMode::OpenGl`。
2. **M1 底层探针吞吐微基准 (`examples/memory_hook_bench/`)**:
   - `examples/memory_hook_bench/CMakeLists.txt`、`main.cpp`（支持 `--csv out/bench_m5`，导出 `memory_hook_bench.csv`：AVX2 vs SSE2 vs Scalar IDA 掩码扫描吞吐 GiB/s，涵盖 16 MiB / 64 MiB 缓冲区与短/长特征码；以及 4 级 `PointerChain::resolve()` 与 `MemoryWatcher::poll()` 单次纳秒级分位数）。
3. **真实 3D 引擎闭环联机适配 (`plugins/godot4_coop/` & `tests/godot4_e2e_bench.ps1`)**:
   - `plugins/godot4_coop/godot4_coop.lua`（直接使用 Paper 1 `mem-pointer-lab` 恢复的 `Godot_v4.3-stable_win64.exe` 5 级指针链 `0x7E38260 -> [0x3F0, 0x98, 0x58, 0x10, 0x424 / 0x454]`，同步两个未修改 Godot 4.3 进程中的 3D `Player` 坐标）。
   - `tests/godot4_e2e_bench.ps1`（自动调用 `D:\Documents\NC\mem-pointer-lab\real_engine_test\godot4\Godot_v4.3-stable_win64.exe` + `godot_project` 运行 3 组实测并导出 `out/bench_m5/godot4_e2e_eval.csv` 与 `out/bench_m5/godot4_clean_unload.csv`：
     1. 无注入 vs 注入 Vespera+Lua 的真实 OpenGL 3.3 帧耗时与回调开销；
     2. 双开未修改 Godot 4.3 进程实时 3D 坐标同步验证（Host 通过 `--cmd` 连续移动 `player.position.x`，校验 Client 进程内存中 `Node3D::Transform3D` 精准同步至目标坐标）；
     3. 在持续渲染的真实 Godot 4.3 进程上连续 20 轮“注入 → `wglSwapBuffers` 运行 → Clean Unload → 验证模块消失且 Godot 继续渲染不崩溃”压测）。
4. **出版级论文画图脚本 (`scripts/plot_paper_figures.py`)**:
   - 读取 `out/bench_m2`、`out/bench_m3`、`out/bench_m4`、`out/bench_m5` 的全部 CSV，使用 IEEEtran 双栏学术风格（300 DPI PNG + 矢量 PDF）生成 `paper/figures/fig2_memory_simd.pdf` 到 `fig6_godot4_real_engine.pdf`。

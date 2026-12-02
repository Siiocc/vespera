# Vespera — Paper Master Plan & Evaluation Matrix (`PAPER_PLAN.md`)

## 1. Research Positioning & Continuity with Paper 1 (`mem-pointer-lab`)

- **Author & Affiliation**: Siyuan Li, China University of Mining and Technology (`sii@cumt.edu.cn`)
- **Predecessor (Paper 1, cited directly)**:
  *Efficient Dynamic Memory Identification and Multi-Level Pointer Chain Localization for Modern 3D Game Engines via CSR Graphs and Asymmetric Bidirectional Pruning*, Zenodo Preprint DOI `10.5281/zenodo.24587442` / Software DOI `10.5281/zenodo.24586921` (`mem-pointer-lab`).
- **This Work (Paper 2 — `Vespera`)**:
  - **Title (Aligned with `paper/qrs2027/main_qrs.tex`)**: *Vespera: Lifecycle-Safe Runtime Observability for Unmodified 3D Engines*
  - **Primary Target Venues**: **IEEE QRS 2027** (Software Quality, Reliability, and Security — Research / Reliability Track) and **Software: Practice and Experience (SPE)** (journal extension).
  - **Core Scientific Focus (Lifecycle-Safe Observability)**: An observer inside a process it does not own must keep its reads, threads and own unloading from changing host behavior, without source code, compiler-inserted update points, or exclusive control of the hook chain. Contributions: (C1) an **observability safety contract** that splits properties into *guaranteed* (G1 read containment, G2 frame isolation, G3 no unmap under execution, G4 guard restored at quiescence, G5 fail-closed attach) and *bounded* (B1 host tripwire preserved, B2 no spurious guard fault, B3 read availability), with the Active → Quiescing → Drained → Unloaded / KeepMapped lifecycle state machine; (C2) a **corrected cost model and guard sentinels**: `VirtualQuery` cost follows the resident run after the queried address (356 ns → 682 µs), not VAD count (flat from 302 to 65,586 VADs), while a page-granular `QueryWorkingSetEx` check is constant (~0.3 µs); region-cached reads plus sentinels that revalidate any guard-carrying region per page; (C3) a **parameter-free interference model** A = A0/(1+qT/P), M = (mq/A0)·A showing a negative cache only slides along a fixed availability–loss line, which sentinels leave; (C4) **cross-layer validation** (guard race, scene-barrier fault injection, 138/138 unloads, Frida baseline, Godot / UE5 / RE Engine / Unity 6). The earlier "kernel VAD-tree traversal" explanation is refuted by the sweep. Related work must cite SAFER (USENIX Sec 2023) and NOProbe (IEEE TDSC 2026) and not claim first fail-safe or thread-safe instrumentation.

## 2. Empirical Motivation: Retrospective Audit of `Silver Pines Coop` (Unity 6 IL2CPP)

Measured on `silver-pines-coop/src` (v0.7.0, 22 C# files, 5,603 non-blank/non-comment LoC):

| Subsystem Category | Files | LoC | Share | Reusable Across Engines? |
| :--- | :--- | ---: | ---: | :--- |
| Transport & Steamworks P2P (`Net/`, `Steam/`) | 4 files | 1,452 | 25.9% | No (coupled to BepInEx/C#) |
| Runtime Hooks & Low-Level Probing (`Game/`, `Plugin.cs`) | 5 files | 639 | 11.4% | No (Unity IL2CPP only) |
| Local Multi-Instance Harness (`LocalTest/`) | 2 files | 205 | 3.7% | No |
| **Subtotal: Non-Game Infrastructure Absorbed by Vespera** | **10 files** | **2,296** | **41.0%** | **Replaced by Vespera layered architecture** |
| Game-Specific Sync Logic (`Sync/`) | 12 files | 3,307 | 59.0% | Game-specific |
| **Total (`silver-pines-coop` v0.7.0)** | **22 files** | **5,603** | **100.0%** | — |

Refactoring `Silver Pines Coop` into **v1.0.0** along Vespera's layer boundaries extracted a **793-LoC pure .NET `Net/Core`** + **63-LoC `CoopHost`**, unlocking **48/48 offline unit tests**, **131/131 IL2CPP metadata checks**, and live dual-instance verification (Steam build `26489514`, 100% Protocol 6 wire compatibility). On native C++ targets, per-game adapters shrink to **68–120 LoC**.

## 3. Paper Structure & Strict CSV / Figure Mapping (`results/` ↔ `paper/figures/`)

All numerical claims in `README.md`, `README_zh.md`, and `paper/qrs2027/main_qrs.tex` map 1-to-1 to archived CSVs in `results/`:

| Section / Experiment | Artifact CSV(s) in `results/` | Figure / Table | Key Verified Result |
| :--- | :--- | :--- | :--- |
| **Sec. III–V: Architecture, Safe-Read Cache & Fail-Closed Safety** | 92 Catch2 tests (GitHub Actions Windows CI) | `Fig. 1`, `Alg. 1–2` | 16-slot VAD cache + SEH `PAGE_GUARD` re-arming + 100 ms negative cache + 3-fail circuit breaker + 7-step Clean Unload + exit-code-4 refusal-stop |
| **Exp 1: Memory Probe & SIMD Microbenchmarks** | `memory_hook_bench.csv`, `vad_baseline_memory_hook_bench.csv` | `Fig. 2`, `Fig. 7`, `Tab. III` | AVX2 scan up to 9.14 GiB/s; VAD cache cuts 4-level chain p50 by **10.1×** (126.6 ns) and 64-watch poll by **14.8×** |
| **Exp 2: External DBI Baseline (Vespera vs. Frida 16.7.19)** | `frida_vs_vespera_equiv16.csv`, `frida_vs_vespera_frame.csv`, `frida_vs_vespera_lifecycle.csv` | `Tab. II` (`tab:frida`) | Same 16 addresses, $n=10$ runs per mode: Vespera Lua safe-read 23.55 µs p50 (95% CI `[22.20, 24.20]`) is **1.99×/2.01×/2.83×** faster than Frida raw / `try/catch` / load-time range-cached reads and 58.99× faster than per-read live `findRangeByAddress`; exact Mann-Whitney $U=0,\; p=1.08\times 10^{-5},\; \delta=+1.00$ for all four; 20/20 survival on both |
| **Exp 3: Thread Decoupling & Weak-Network Transport** | `bridge_isolation.csv`, `transport_impairment.csv` | `Fig. 3` | SPSC `NetBridge` cuts game-thread p50 **7.9×** (63 → 8.0 µs) and p99 **6.0×** (205 → 34 µs), eliminating 6.2% spurious ENet drops |
| **Exp 4: Epoch-Fenced Scene Barrier Fault Injection** | `scene_barrier_eval.csv` | `Fig. 4`, `Tab. I` | 300 3-node trials across 6 fault scenarios: **0 deadlocks**, 50/50 timeout recovery & stale-epoch drop |
| **Exp 5: Adapter Overhead & 50-Cycle Live Unload** | `script_overhead.csv`, `e2e_frame_overhead.csv`, `clean_unload_stress.csv` | `Fig. 5`, `Tab. II` | Lua 19.5× faster hot-reload (0.081 vs. 1.575 ms); **50/50** Clean Unloads (mean 104.4 ms, 95% CI `[101.3, 109.7]`) |
| **Exp 6: Open-Source Godot 4.3-stable (Tier 1 Reproducible)** | `godot4_e2e_eval.csv`, `vad_baseline_godot4_e2e_eval.csv`, `godot4_clean_unload.csv` | `Fig. 6`, `Fig. 7` | 300 FPS OpenGL 3.3, 68-LoC Lua consuming Paper 1's 5-level chains: zero observed sync error across 10 scripted moves, VAD cache **8.3× p50 / 7.2× mean** (1.95% → 0.26% frame budget), **20/20** Clean Unloads (95% CI `[100.7, 108.3]` ms) |
| **Exp 7: Commercial UE5 DX12 (*Jusant*, 8.1 GiB, 22.3k VADs)** | `ue5_jusant_eval.csv`, `ue5_jusant_clean_unload.csv` | `Fig. 8` | 5.96× AVX2 `.text` scan (4.33 GiB/s), **17.1× p50 / 427× mean / 4,715× p99** VAD cache (204.6 µs → 43.4 ns), 0.09% of 105.6 FPS frame, **15/15** Clean Unloads (95% CI `[128.4, 143.3]` ms) |
| **Exp 8: Commercial RE Engine DX12 (*Devil May Cry 5*, 10.4 GiB)** | `reengine_dmc5_*_eval.csv`, `reengine_dmc5_*_clean_unload.csv` | `Fig. 9` | Co-resident with REFramework: up to 13.6× SIMD scan (8.81 GiB/s peak), **17.4× p50 / 126× mean** VAD cache, **53/53** Clean Unloads (95% CI `[123.0, 133.1]` ms; **138/138 combined**); 60 s combat steady-state ablation (4.42 vs. 4.25 µs p50, 0.20% frame) + controlled `VirtualFree` fault injection (**799 → 1 `VirtualQuery`**, ~800×) |
| **Exp 9: Industrial Transferability (Unity 6 IL2CPP)** | `silver-pines-coop` v1.0.0 audit & live Steam build `26489514` | `Tab. IV` | 48/48 offline .NET tests, 131/131 IL2CPP checks, live dual-instance UDP + 81,573-char save sync |
| **Exp 10: VirtualQuery Cost Drivers (Tier 1)** | `virtualquery_cost_sweep.csv` | `Fig. 10` | VAD count 302 → 65,586: flat (250 → 281 ns p50); resident run 4 KiB → 64 MiB: 356 ns → 682 µs (~0.3 µs + 7–14 ns/page to 16 MiB); page query (`QueryWorkingSetEx`) 300–306 ns flat; region cache 31–38 ns; 64 spans in 16 slots: miss ratio 1.0, 17–22% slower |
| **Exp 11: Guard-Page Race + Toggle-Period Sweep (Tier 1)** | `guard_race_stress.csv`, `guard_period_sweep.csv`, `guard_model_fit.csv` | `Fig. 12`, `Tab. contract/guard`, Eq. 1 | 8,160,500 host cycles / 271 runs, 0 crashes / 0 wrong values; re-arm still misses 23–77% of consumed guards; interference model A = A0/(1+qT/P), M = (mq/A0)·A predicted from TTL 0 (≤0.2 pp / ≤7% at TTL 10–100 adversarial); M/A fixed at 0.010–0.014 for any TTL; guard sentinels (default) M/A = 0.0009, 67.7% vs 1.1% availability at 300 FPS, ≥95% availability and 20 misses / 151,500 cycles in the sweep |

## 4. Two-Tier Reproducibility & Host Specification

- **Host Environment**: Intel Core i7-13700HX (16C/24T), 16 GiB RAM, NVIDIA RTX 5070 Laptop GPU (Driver `32.0.16.2140`), Windows 11 (Build 26300), MSVC 2022 (`/O2 /std:c++20 /W4 /WX`), CMake 4.3.3.
- **Tier 1 (100% Artifact-Reproducible)**: 92 Catch2 unit/integration tests (verified via `.github/workflows/ci.yml`), `dummy_game.exe`, `tests/frida_baseline_bench.py`, and stock open-source `Godot_v4.3-stable_win64.exe`.
- **Tier 2 (Commercial Retail Validation)**: Unmodified retail *Jusant* (UE5 DX12), *Devil May Cry 5* (RE Engine DX12), and *Silver Pines* (Unity 6 IL2CPP), with all raw benchmark CSVs archived under `results/`.

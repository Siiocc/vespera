# Archived benchmark results

Every CSV here was written by a script or benchmark in this repository; nothing is edited by hand except that absolute local paths were replaced by placeholders (`<game_dir>` for the game install directory, `%SystemRoot%` for the Windows directory). `pid=` values are the process ids of the measured runs.

## Synthetic / in-repo (M3–M5)

| File | Producer | Content |
|---|---|---|
| `memory_hook_bench.csv`, `vad_baseline_memory_hook_bench.csv` | `examples/memory_hook_bench` | scanner kernels, read paths, hook overhead (with / without the VAD read cache) |
| `bridge_isolation.csv`, `transport_impairment.csv` | `examples/script_sync_bench` | NetBridge game-thread isolation, loss / latency impairment |
| `scene_barrier_eval.csv` | `examples/script_sync_bench` | SceneTransitionBarrier fault-injection trials |
| `script_overhead.csv` | `examples/script_sync_bench` | C++ vs Lua adapter cost |
| `e2e_frame_overhead.csv`, `clean_unload_stress.csv` | `tests/e2e_smoke.ps1` | dummy game frame overhead, 50 Clean Unload cycles |
| `godot4_e2e_eval.csv`, `godot4_clean_unload.csv`, `vad_baseline_godot4_e2e_eval.csv` | `tests/godot4_e2e_bench.ps1` | Godot 4.3 (OpenGL) host/client sync, 20 Clean Unload cycles |

## Commercial engines (M6–M7), `ue5_probe.dll` + `ue5_dx11_probe.lua`

All runs: Phase 1 = one ~8 s (or 60 s) probe with `ue5_probe.dll`, Phase 2 = Clean Unload cycles alternating the C++ DLL and the Lua script. Eval CSV columns: `record,case,backend,iterations,median_ms,throughput_gib_s,speedup_vs_scalar,hits,p50_ns,p95_ns,p99_ns,mean_ns,value,unit,note`.

| Files (`*_eval.csv`, `*_clean_unload.csv`) | Game | Phase 1 | Cycles | negative cache / breaker | Notes |
|---|---|---|---|---|---|
| `ue5_jusant_*` | Jusant (UE5, D3D12) | 8 s, main menu | 15 | not implemented yet | |
| `reengine_dmc5_*` | Devil May Cry 5 (RE Engine, D3D12, REFramework loaded) | 8 s | 15 | not implemented yet | first run: a sampled heap block was freed, 1,662 failed probe reads (all safe) |
| `reengine_dmc5_negcache_*` | same | 8 s, menu | 15 | 100 ms / 3 | no probe address freed |
| `reengine_dmc5_negcache_off_*` | same | 8 s, menu | 15 | off / off | ablation baseline, no probe address freed |
| `reengine_dmc5_scene60_*` | same | 60 s, combat | 4 | 100 ms / 3 | no probe address freed |
| `reengine_dmc5_scene60_off_*` | same | 60 s, combat | 4 | off / off | ablation baseline, no probe address freed |

`reengine_dmc5_eval.csv` (first run) was rebuilt from that run's preserved probe CSV, runtime log and injector output after later runs overwrote the script's output directory; its rows and values are unchanged. In that run the `precheck,module_*` rows repeat the probe's module rows (the pre-injection module listing was printed by the script but not kept separately).

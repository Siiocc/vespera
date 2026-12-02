# Vespera

[English](README.md) | **简体中文**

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

**Vespera** 是一个 Windows x64 C++20 框架，用于对现代 3D 游戏引擎（D3D11 / D3D12 / OpenGL）做**非破坏性的只读运行时观测与诊断**。它注入到一个正在运行、未经修改的游戏进程里，观察其内存与帧循环，**不写游戏内存、不改游戏文件**，结束后干净卸载，游戏继续运行。

同一个运行时还承载了论文中的联机改造层（无锁网络桥、状态同步、场景屏障）。Vespera 是 [**mem-pointer-lab**](https://github.com/Siiocc/mem-pointer-lab)（[论文 DOI 10.5281/zenodo.24587442](https://doi.org/10.5281/zenodo.24587442)）的运行时配套项目；后者离线定位不受 ASLR 影响的多级指针链。

> 本文所有数字都来自 [`results/`](results/) 里的 CSV。实机数据在同一台台式机（Windows 11，MSVC 2022 Release）上测得，不同次运行之间会有波动；多次运行结果不同时给出范围。

## 核心特性

- **DXGI `Present` 挂钩与 Clean Unload（含 D3D12）。** `Dx11FrameHost` 对 `dxgi.dll` 里的 `IDXGISwapChain::Present` 做内联挂钩。这段代码由 D3D11 和 D3D12 交换链共用，所以 D3D12 游戏的帧也能收到（有单元测试覆盖 D3D12 flip-model 交换链）。**7 步静默 Clean Unload** 依次排空在途回调、卸载适配器、移除挂钩、释放运行时。
  - 在两款商业 D3D12 游戏（虚幻引擎 5 与 Capcom RE Engine）上共完成 **68 / 68** 轮“注入 → 运行 → 卸载”，C++ DLL 与 Lua 适配器交替。每一轮目标进程都存活、模块都已移除，运行时日志中 warn / error 为 **0** 行。
  - 在《鬼泣 5》上，同一进程里还加载着第三方 **REFramework**（`dinput8.dll`），并且挂在同一个 `Present` 上，依然全部通过（53 / 53 轮）。
- **可热重载的 C++ DLL 与 Lua 适配器。** `IGameAdapter` 插件加载前会做影子拷贝（原 DLL 仍可重新编译）；Lua 脚本运行在 sol2 中，只暴露受控 API。
- **16 槽 VAD 区域安全读缓存 + 短 TTL 负缓存 + 失效熔断。**
  - `LocalMemoryAccessor` 先用 `VirtualQuery` 校验，再在 SEH 保护下拷贝：已释放 / guard / 不可访问页面返回 `AccessDenied`，绝不崩溃；被消耗的 `PAGE_GUARD` 会重新装上。
  - 校验过的区域缓存在 16 个槽里。在两款商业游戏上，缓存读 p50 为 **32.1–53.0 ns**，而每次都走 `VirtualQuery` 的读 p50 为 **549–997 ns**：p50 快 **13.7×–21.4×**（Jusant 17.1×，《鬼泣 5》首次运行 17.4×），平均快 **64×–427×**，原因是在 1.7 万–2.2 万个区域、8–10 GiB 的进程里 `VirtualQuery` 长尾很重（p99 最高 205 µs）。
  - **负缓存**（TTL 100 ms，`negative_cache_ttl_ms = 0` 关闭）：不可读区域（`MEM_FREE`、`MEM_RESERVE`、`PAGE_NOACCESS`、`PAGE_GUARD`）记为 Invalid 槽，落进该区域的读直接失败，不发系统调用、不解引用。在受控的 `VirtualFree` 故障注入测试中（先读 300 次、释放、再读 800 次），释放后的 `VirtualQuery` 调用从 **799 次降到 1 次**（约 800×），失败读 p50 从约 350–490 ns 降到约 85–107 ns。
  - **失效熔断**（`max_consecutive_failures = 3`，0 关闭）：探针地址连续失败 N 次即退役，一个失效地址最多造成 N 次读失败（同一测试中为 3 次，而不是 1,600 次）。
- **SIMD 特征码扫描。** 支持 IDA 风格通配符，scalar / SSE2 / AVX2 三种内核命中结果始终一致：合成缓冲区上最高 9.14 GiB/s；在《鬼泣 5》69.3 MiB 代码上为 6.1–8.8 GiB/s（相对 scalar 7.5–13.6×）。
- **联机改造层。** 无锁 64 字节对齐 SPSC `NetBridge`（游戏线程开销 p50 8.0 µs，直接 I/O 为 63.0 µs）、ENet / Steamworks P2P / 带损伤注入的回环传输、`StateSyncBus`、epoch 栅栏 `SceneTransitionBarrier`（300 次故障注入试验 0 死锁）。

## 实机引擎结果

所有目标都是未修改的零售版本，由人正常启动；测试脚本只附着到正在运行的进程上。“回调”指每次 `Present`（或 `wglSwapBuffers`）中 Vespera 整条流水线的耗时。

| | Godot 4.3（OpenGL） | Jusant — 虚幻引擎 5（D3D12） | 《鬼泣 5》— RE Engine（D3D12，加载了 REFramework） | Silver Pines — Unity 6 IL2CPP（C# 分层重构，v1.0.0） |
|---|---|---|---|---|
| 进程 / 构建规模 | — | 22,298 个 VAD 区域，已提交 8,120 MiB | 17,405–18,728 个区域，9,164–10,658 MiB | Steam 构建 `26489514`（`GameAssembly.dll`，AppID 2333000） |
| 特征码扫描（代码大小，命中数） | — | 104.1 MiB，35,620 | 69.3 MiB，23,571 | 不适用（IL2CPP 元数据兼容检查 131 / 131 通过） |
| 扫描吞吐 scalar → SSE2 / AVX2 | — | 0.73 → 3.78 / 4.33 GiB/s | 0.49–0.94 → 6.1–7.6 / 6.1–8.8 GiB/s | 不适用（BepInEx 6 IL2CPP 托管宿主） |
| 缓存读 / 非缓存读 p50 | — | 32.1 / 548.6 ns | 34.7–53.0 / 592.9–996.5 ns | 不适用（793 LoC 纯 .NET `Net/Core` + 63 LoC `CoopHost`） |
| 探测期间帧率 / 实机验证 | 290–296 FPS | 105.6 FPS | 139.9–264.5 FPS | 实机双开联机通过（0 运行时错误） |
| 回调 p50 / p95 / 平均 | 5.9–7.1 / 16.6–17.5 / 9.1–9.3 µs | 7.6 / 12.9 / 8.55 µs | 8.1–15.8 / 13.2–27.0 / 8.9–17.6 µs | 100% 兼容 Protocol 6；48 / 48 离线单元测试通过 |
| 回调占帧时间 / 联机负载 | ≈ 0.26–0.27 % | ≈ 0.09 % | ≈ 0.2–0.3 % | 后台 UDP 桥接 + 81,573 字符完整存档同步与场景重载 |
| Clean Unload 轮数 | 20 / 20 | 15 / 15 | 53 / 53（15 + 15 + 15 + 4 + 4） | 干净断开验证通过（BepInEx 托管生命周期） |
| 单轮卸载耗时 | 97–147 ms | 125–178 ms | 111–176 ms | 不适用（托管生命周期） |

如实说明：

- **《鬼泣 5》上的读失败。** 第一次运行时（负缓存和熔断还不存在），帧探针出现了 1,662 次读失败：8 秒观测窗口里，游戏释放了 6 个采样堆块中的一个。所有失败都是安全的（无崩溃、无写入），但每次都要走一次 `VirtualQuery`，探针开销翻倍（p50 10.6 µs，无失败时为 4.8 µs）。之后的 4 次运行（2 × 8 秒、2 × 60 秒战斗，约 3.06 万帧）都没有再遇到探针地址被释放，因此这两项缓解措施**没有**在真实游戏中被触发过；其效果来自上面的受控测试，以及一个自行释放了堆块的 D3D12 替身进程。在没有失败的情况下，开启它们没有可测量的开销。
- D3D12 下 `native_device` 为 `nullptr`（D3D12 交换链没有 `ID3D11Device`），属于预期行为。
- C++ 适配器的首帧在注入后 280–620 ms 才到达，因为它在挂钩之前要枚举约 2 万个 VAD 区域；渲染线程从不被阻塞。Lua 适配器首帧为 120–290 ms，每帧回调约为 C++ 的 2–3 倍（每次读都要跨一次语言边界）。

### 架构迁移验证：Unity 6 IL2CPP（`Silver Pines Coop` v1.0.0）

除原生 C++ 引擎注入外，我们还将 Vespera 的分层架构直接迁移到了商业 **Unity 6000.3.15f1 IL2CPP** 游戏（*Silver Pines*，Steam AppID 2333000），将原本单体的 v0.7.0 联机 Mod（共 5,603 LoC，其中 2,296 LoC / 41.0% 为与游戏无关的网络、挂钩与测试管道代码）重构为 **v1.0.0**：

- **分层解耦**：消除了 1,137 LoC 的单体 `SteamNetManager` 和 100 LoC 的 `LocalLink`，拆分为 **793 LoC 纯 .NET、零 Unity 依赖的 `Net/Core`**（`ITransport`、无锁 `SpscQueue`、双模式 `NetBridge`、`CoopSession`）、三种可插拔传输层（`SteamLobbyTransport`、`LocalUdpTransport`、`LoopbackTransport`）以及仅 **63 LoC** 的薄层 `CoopHost` MonoBehaviour。
- **实测与兼容性验证**：与 v0.7.0 保持 **100% 字节级 Protocol 6 协议兼容**，解锁 **48 / 48 项离线 .NET 单元测试**（此前必须启动 Unity 才能测），通过 **131 / 131** 项 `GameAssembly.dll` IL2CPP 元数据兼容性检查，并在 Steam 版本 `26489514` 上通过**实机双开联机验证**（后台线程 UDP 桥接、房间同步、双向传送、81,573 字符完整存档跨场景重载与干净断开，零错误）。

### 安全读取受控实验（`safe_read_stress`，Tier 1）

**`VirtualQuery` 校验到底贵在哪里**（[`results/virtualquery_cost_sweep.csv`](results/virtualquery_cost_sweep.csv)，Fig. 10）。决定开销的是被查询地址**之后**连续驻留、属性相同的页面长度（内核要沿页表走完它才能报告 `RegionSize`），而不是 VAD 数量。按页查询的 `QueryWorkingSetEx` 不往后走，所以开销恒定：

| 变量 | 每次读都 `VirtualQuery`（p50） | 每次读按页查询（p50） | 区域缓存（p50） |
|---|---:|---:|---:|
| 302 → 65,586 个 VAD（4 KiB 区域） | 250 → 281 ns（基本不变） | | 31 ns |
| + 4 个线程反复 `VirtualAlloc`/`VirtualFree` | 0.4–0.6 µs | | 38–50 ns |
| 驻留长度 4 KiB → 1 MiB → 16 MiB → 64 MiB | 356 ns → 2.2 µs → 57 µs → **682 µs** | **300–306 ns（不变）** | 31–38 ns |
| 64 个区域轮流挤 16 个槽位（容量溢出） | 253 ns | | 308 ns（缺失率 1.0，慢 17–22%） |

**并发 `PAGE_GUARD` 竞争**（[`results/guard_race_stress.csv`](results/guard_race_stress.csv)、[`results/guard_period_sweep.csv`](results/guard_period_sweep.csv)，Fig. 12）。宿主线程给页面加 guard 后自己去碰，预期恰好触发一次；再撤掉 guard 后去碰，预期不触发。4 个读线程同时读同一页。271 轮共 8,160,500 个宿主周期，0 崩溃、0 错值。对抗场景（背靠背切换，约 26 µs 一个周期）：

| 读取策略（4 读线程） | 漏掉的绊线（不限速） | 漏掉（300 FPS 突发） | 可用率（300 FPS） |
|---|---:|---:|---:|
| 只用 SEH，不重新布防 | 99.96% | 1.57% | 96.9% |
| 每次读都 `VirtualQuery` + 重新布防 | 1.18% | 0.048% | 48.3% |
| 区域缓存，TTL 0 | 49.7% | 0.91% | 75.7% |
| 区域缓存，TTL 1 / 10 / 100 ms | 2.11% / 0.25% / 0.021% | 0.31% / 0.12% / 0.016% | 31.4% / 10.9% / 1.1% |
| **Guard 哨兵 + TTL 100 ms（默认）** | **1.19%** | **0.059%** | **67.7%** |

重新布防是必要的但不够：读线程消耗掉的 guard 里仍有 23–77% 会被并发探测的宿主漏掉，所以“保住宿主 guard”只能是**有界**性质。一个不含拟合参数的干扰模型（[`scripts/fit_guard_model.py`](scripts/fit_guard_model.py) → [`results/guard_model_fit.csv`](results/guard_model_fit.csv)）只用 TTL 0 的测量就能预测可用率 `A = A0 / (1 + qT/P)` 和漏掉的绊线 `M = (m q / A0) · A`。由此可知，负缓存不管 TTL 取多少，都只能沿一条固定直线移动：300 FPS 下各 TTL 的 `M/A` 都在 0.010–0.014。**Guard 哨兵**能跳出这条线，`M/A` 降到 0.0009，和每次读都 `VirtualQuery` 一样。做法是：凡是见过 guard 的区域都移出缓存，之后每次读都先用 `QueryWorkingSetEx` 按页检查，绝不碰带 guard 的页。在切换周期扫描（P = 0.1–200 ms）中，哨兵始终保持 ≥ 95% 可用率，151,500 个周期只漏 20 次（大约每个区域一次）；而普通 TTL-100 缓存漏 252 次，还会拒绝最多 90% 的读取。

```powershell
out\build\msvc-x64-release\bin\Release\safe_read_stress.exe --mode vq --csv results
out\build\msvc-x64-release\bin\Release\safe_read_stress.exe --mode guard --csv results
out\build\msvc-x64-release\bin\Release\safe_read_stress.exe --mode period --csv results
python scripts\fit_guard_model.py
```

### 外部竞品同条件对比：Vespera vs. Frida 16.7.19

在同一 60 Hz 宿主目标（`dummy_game_tick`）上执行**等价的 16 次 `uint32` 只读负载**（每模式 $n=10$ 轮独立进程，见 [`results/frida_vs_vespera_equiv16.csv`](results/frida_vs_vespera_equiv16.csv) 及端到端/20 轮生命周期 CSV）：

| 等价 16 读模式（$n=10$ 轮） | p50 (µs) | 95% Bootstrap CI (µs) | p99 (µs) | 相对 Vespera Lua | 精确 Mann-Whitney 检验与效应量 |
|---|---:|---|---:|---:|---|
| 未注入基线 | 1.05 | `[1.00, 1.15]` | 3.65 | — | — |
| **Vespera Lua**（16 次 VAD 缓存安全读） | **23.55** | **`[22.20, 24.20]`** | **68.70** | **1.00×** | — |
| Frida 16.7.19（原始 `readU32`） | 46.85 | `[44.50, 47.80]` | 145.85 | 1.99× 慢 | $U=0,\; p=1.08\times 10^{-5},\; \delta=+1.00$ |
| Frida 16.7.19（`readU32` 包 `try/catch`） | 47.45 | `[45.70, 48.00]` | 145.45 | 2.01× 慢 | $U=0,\; p=1.08\times 10^{-5},\; \delta=+1.00$ |
| Frida 16.7.19（加载时缓存内存区域） | 66.65 | `[63.70, 67.45]` | 195.40 | 2.83× 慢 | $U=0,\; p=1.08\times 10^{-5},\; \delta=+1.00$ |
| Frida 16.7.19（每次读实时 `findRangeByAddress`） | 1,389.30 | `[1,366.2, 1,440.5]` | 2,262.45 | 58.99× 慢 | $U=0,\; p=1.08\times 10^{-5},\; \delta=+1.00$ |

两边读取的是同一组 16 个地址（用同一个字节特征定位）。Frida 的 `readU32` 遇到访问违例本身就会抛异常，所以主结论是对异常保护版和区域缓存版的约 2× 差距；每次实时查询的版本只作为朴素校验开销的上界。

在端到端对比（`frida_vs_vespera_frame.csv`）中，Vespera C++ 适配器（13.8 µs p50）甚至快过 Frida 空钩子（17.0 µs）。在 20 轮生命周期压测中，两者均实现 20 / 20 进程存活且模块彻底卸载；需注意两者卸载语义不同——Frida 仅脱离 JS 会话（1.7 ms），不含后台网络线程排空与 50 ms 静默宽限期，而 Vespera 用一次性的 227.4 ms 确定性 7 步卸载换取卸载安全保障与高频帧热路径上相对 Frida 异常保护读约 2× 的持续加速。

## 架构

| 模块 | 内容 |
|---|---|
| `vespera::memory` | `LocalMemoryAccessor`（带缓存、SEH 保护）、`ExternalMemoryAccessor`、`PatternScanner`（scalar/SSE2/AVX2）、`PointerChain`、`MemoryWatcher`、`AddressProbeSet`（失效熔断） |
| `vespera::hook` | SafetyHook 内联 / 虚表挂钩，每个挂钩带 `InFlightGuard`；`Dx11FrameHost`（DXGI `Present`）、`OpenGlFrameHost`（`wglSwapBuffers`）、`GenericTickHost` |
| `vespera::net` | SPSC `NetBridge`、`ITransport`（ENet、Steamworks P2P、回环 + 损伤注入）、`StateSyncBus`、`SceneTransitionBarrier` |
| `vespera::script` | `IGameAdapter` C++ 插件 ABI（影子拷贝热重载）、沙箱化 Lua 5.4 / sol2 宿主 |
| `RuntimeContext` | 持有全部子系统（无全局单例），读取 `vespera.ini`，执行 7 步 Clean Unload |
| `vespera_runtime.dll` / `vespera_injector.exe` | 可注入的运行时，以及基于 `CreateRemoteThread`/`LoadLibraryW` 的注入器（支持 `--unload`、`--check-loaded`） |

工程约束：`/std:c++20 /W4 /WX` 零警告；错误用 `Result<T>` 返回（异常不跨越宿主边界）；SEH 只放在纯 C 辅助函数里；无全局可变业务状态。

## 构建与测试（Windows x64，Visual Studio 2022）

```powershell
cmake --preset msvc-x64-release
cmake --build --preset msvc-x64-release
ctest --preset msvc-x64-release --output-on-failure   # 92 个 Catch2 测试
```

依赖（SafetyHook、Zydis、ENet、Lua、sol2、spdlog、Catch2）由 CMake 自动拉取。可选的 Steamworks P2P 后端需要在配置前设置 `$env:STEAMWORKS_SDK_DIR`。

### 运行时配置（`vespera.ini`）

运行时读取 `%VESPERA_CONFIG%`，否则读取 `vespera_runtime.dll` 同目录下的 `vespera.ini`：

```ini
[hook]
hook_mode = dx11              ; dx11（DXGI Present，也适用于 D3D12）| opengl | generic_tick
[script]
plugin_dll = ue5_probe.dll    ; 或：lua_script = ue5_dx11_probe.lua
[runtime]
log_file = vespera_{pid}.log
enable_hotkey = true          ; END 键触发 Clean Unload
[memory]
negative_cache_ttl_ms = 100   ; 0 关闭负缓存
max_consecutive_failures = 3  ; 0 关闭探针熔断
```

## 复现实验

合成与仓库内基准：

```powershell
powershell -ExecutionPolicy Bypass -File tests/e2e_smoke.ps1      # 示例游戏，50 轮 Clean Unload
python scripts/plot_architecture.py
python scripts/plot_paper_figures.py                             # 从 results/*.csv 生成 paper/figures
```

实机基准需要你自己拥有的游戏，并**由你自己启动**（脚本绝不启动、结束或修改游戏；只附着到正在运行的进程、只读，结束后删除临时文件）：

```powershell
# Jusant（UE5，D3D12）：从 Steam 启动并进入主菜单后运行
powershell -ExecutionPolicy Bypass -File tests/ue5_jusant_bench.ps1
# 《鬼泣 5》（RE Engine）：启动并进入菜单或 3D 场景后运行
powershell -ExecutionPolicy Bypass -File tests/reengine_dmc5_bench.ps1
# 消融：两项缓解措施都关闭
powershell -ExecutionPolicy Bypass -File tests/reengine_dmc5_bench.ps1 -NegativeCacheTtlMs 0 -MaxConsecutiveFailures 0 -OutDir out\bench_m7_off
```

退出码：0 全部通过；1 有检查失败；2 游戏未运行或尚未开始渲染；3 缺少构建产物；4（仅《鬼泣 5》脚本）Phase 1 注入或挂钩被拒绝，此时脚本会先卸载、打印原始错误并停止，不做任何重试。

## 仓库结构

```
include/vespera/   公共头文件              core/        核心库源码
backends/          ENet / Steam / 挂钩      runtime_dll/ vespera_runtime.dll
plugins/           dummy_coop、godot4_coop、ue5_probe（引擎无关的只读探针）
tools/injector/    vespera_injector         examples/    示例游戏与基准
tests/             Catch2 测试 + 基准脚本
results/           归档的基准 CSV（见 results/README.md）
paper/             IEEE 论文与图表            scripts/     绘图脚本
```

## 适用范围与伦理

Vespera 用于观测和诊断你自己拥有的软件：单机游戏、遗留软件插桩、自动化 QA，以及单机游戏的联机改造。它不包含任何反作弊绕过、内核驱动、代码完整性规避或混淆手段；注入或挂钩被拒绝时，它会停止并报告错误，而不是想办法绕过。请勿将其用于在线或竞技类游戏，或违反游戏服务条款的场景。

## 引用

见 [`CITATION.cff`](CITATION.cff)（软件 DOI [10.5281/zenodo.24630217](https://doi.org/10.5281/zenodo.24630217)，论文 DOI [10.5281/zenodo.24630412](https://doi.org/10.5281/zenodo.24630412)）。

## 许可证

[MIT](LICENSE) © 2026 Siyuan Li

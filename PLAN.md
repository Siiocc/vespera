# Vespera — 分阶段串行开发任务清单 (`PLAN.md`)

> **使用方式**：每次只向 Claude CLI 交接**一个 Milestone**，附带 `SPEC.md` 与对应 Milestone 段落。当前 Milestone 全部 Acceptance Criteria 通过编译与自动化测试后，再提交 git commit 并进入下一阶段。

---

## Milestone 1 (M1): 工程骨架、`vespera::memory` 与 `vespera::hook` 底座

### 输入前提与依赖
- 参照 `SPEC.md` 第 2、3.0、3.1、3.2、4 节。
- 工具链：Windows 10/11 x64、CMake 3.25+、MSVC 2022（或 Clang-cl）。
- 依赖（通过 `cmake/Dependencies.cmake` `FetchContent` 引入）：`safetyhook`（含 Zydis）、`spdlog`、`Catch2` v3。

### 待实现文件列表
1. 根配置：`CMakeLists.txt`、`CMakePresets.json`、`cmake/Dependencies.cmake`
2. Core 基础：
   - `include/vespera/core/result.hpp`
   - `include/vespera/core/spsc_queue.hpp`（无锁 SPSC 环形队列）
   - `include/vespera/core/log.hpp`
3. Memory 模块：
   - `include/vespera/memory/{types.hpp, accessor.hpp, scanner.hpp, pointer_chain.hpp, watcher.hpp}`
   - `core/src/memory/accessor_local.cpp`（基于 `VirtualQuery` + SEH `__try/__except` 的进程内安全读写）
   - `core/src/memory/accessor_external.cpp`（基于 `ReadProcessMemory` / `WriteProcessMemory` / `VirtualQueryEx`）
   - `core/src/memory/scanner_simd.cpp`（AVX2/SSE2 掩码特征码扫描 + RIP-relative 解析）
   - `core/src/memory/pointer_chain.cpp`
   - `core/src/memory/watcher.cpp`
4. Hook 模块：
   - `include/vespera/hook/{hook_handle.hpp, hook_manager.hpp, frame_loop.hpp}`
   - `core/src/hook/hook_manager.cpp`（集成 SafetyHook + `InFlightGuard` + VTable 槽位替换与 `VirtualProtect` 还原）
5. 测试：`tests/test_memory.cpp`、`tests/test_hook.cpp`

### 验收标准 (Acceptance Criteria)
- [ ] `cmake --preset msvc-x64-release && cmake --build --preset msvc-x64-release` 零错误、无 `/W4` 高危告警。
- [ ] `Pattern::compile` 与 `PatternScanner` 正确处理通配符 `?` / `??`，AVX2 路径与标量路径结果完全一致。
- [ ] `PointerChain::resolve` 能正确解析至少 4 级嵌套指针，遇到中间空指针或无效地址时安全返回 `ErrorCode::NullPointerDereference` / `AccessDenied`，不崩溃。
- [ ] `MemoryWatcher::poll()` 能准确捕获目标地址值变更并触发回调，无变化时不触发。
- [ ] `HookManager` 的 Inline Hook 与 VTable Hook 均支持 RAII 自动还原；卸载后调用原函数恢复原始行为。
- [ ] `ctest --preset msvc-x64-release --output-on-failure` 全部通过（涵盖 `SpscQueue` 多线程压测、Memory、Hook）。

### 验证方法
- 运行 Catch2 单元测试集：在测试进程内构造一块含已知字节签名与 4 级堆指针的结构体、一个带虚函数的测试类，验证扫描、指针链解引用、内存监控、Inline/VTable Hook 劫持与析构还原。

---

## Milestone 2 (M2): 抽象网络层 `vespera::net`、双后端与论文级遥测基准

### 输入前提与依赖
- 依赖 M1 完成的 `vespera_core`（`Result<T>` / `ok()`、`SpscQueue`、`Logger`、`vespera::compile_options` `/W4 /WX`）。
- 参照 `SPEC.md` 第 3.3 节。
- 新增依赖：`enet`（`FetchContent`，`SYSTEM` 隔离，Windows 链接 `ws2_32`、`winmm`）；`cmake/FindSteamworks.cmake`（探测环境变量或 CMake 变量 `STEAMWORKS_SDK_DIR`，未设置时自动将 `VESPERA_ENABLE_STEAM` 设为 `OFF` 而不中断构建）。

### 待实现文件列表
1. 公共接口、遥测指标与线程桥接：
   - `include/vespera/net/{types.hpp, metrics.hpp, transport.hpp, net_bridge.hpp}`
   - `include/vespera/net/loopback_transport.hpp`（内存直连 + 可选确定性弱网损伤模拟 `LinkProfile`：丢包/延迟/抖动/乱序）
   - `core/src/net/transport_loopback.cpp`
   - `core/src/net/net_bridge.cpp`（管理 `std::jthread` Network Thread、双 `SpscQueue`、无锁微秒级遥测计数与队列高水位统计）
2. ENet 后端：
   - `backends/net_enet/CMakeLists.txt`
   - `backends/net_enet/include/vespera/net/enet_transport.hpp`
   - `backends/net_enet/src/enet_transport.cpp`（含同进程多实例安全的 `enet_initialize` 引用计数保护、通道标志映射与 `TransportStats` 采集）
3. Steamworks P2P 后端：
   - `cmake/FindSteamworks.cmake`
   - `backends/net_steam/CMakeLists.txt`
   - `backends/net_steam/include/vespera/net/steam_p2p_transport.hpp`
   - `backends/net_steam/src/steam_p2p_transport.cpp`（基于 `ISteamMatchmaking` Lobby + `ISteamNetworkingMessages` P2P，自动生成/读取 `steam_appid.txt` 默认 480，支持 `pump_on_game_thread` 开关）
4. 测试与论文级基准验证工具：
   - `tests/test_net.cpp`（`ITransport` 契约测试 + `LinkProfile` 弱网确定性测试 + `NetBridge` 10,000 条并发压测 + 遥测计数校验）
   - `examples/net_echo_cli/main.cpp`（支持交互模式 `--backend enet|steam --host|--join <addr>` 与自动化论文基准导出模式 `--bench --csv <dir>`）

### 验收标准 (Acceptance Criteria)
- [ ] 未安装 Steamworks SDK 时，CMake 自动跳过 `vespera_net_steam`，其余目标在 `/W4 /WX` 下零错误零警告编译通过；配置 `STEAMWORKS_SDK_DIR` 后 `vespera_net_steam` 正常编译。
- [ ] `LoopbackTransport` 与 `EnetTransport` 均通过同一套 `ITransport` 契约测试（连接、Reliable/Unreliable 收发、广播、断线检测、同进程双实例启停）。
- [ ] `LoopbackTransport` 的 `LinkProfile` 支持可复现随机种子（固定 seed）的丢包/基础延迟/抖动模拟，Reliable 通道在丢包场景下仍可正确交付或准确统计丢包（按传输层语义明确验证）。
- [ ] `NetBridge` 在模拟 Game Thread (60Hz) 与 Network Thread 并发收发 10,000 条消息时零丢包（Reliable）、零数据竞争、退出时 `jthread` 干净回收，且 `BridgeMetrics` 准确记录收发包数、字节数、队列丢弃数、队列高水位及 Game Thread `drain/enqueue` 耗时分位数（P50/P95/P99/Max）。
- [ ] 运行 `net_echo_cli --bench --csv <dir>` 自动产出两份可直接用于论文画图的 CSV：
  1. `bridge_isolation.csv`：对比 **Game Thread 同步直调 ENet** vs **双 SPSC `NetBridge` 解耦** 的帧耗时分布（P50/P95/P99/Max μs）；
  2. `transport_impairment.csv`：不同网络条件（干净本机 ENet 与 0%/5%/10% 丢包+抖动模拟）下的 RTT（P50/P95/P99）、有效送达率与协议字节开销。
- [ ] `ctest --preset msvc-x64-release --output-on-failure`（M1 + M2 全量测试）100% 通过。

### 验证方法
- 自动化：`ctest` 运行 `test_memory`、`test_hook`、`test_net`；执行 `net_echo_cli --bench --csv out/bench_m2` 校验 CSV 产出非空、表头完整且数据合理；启动双进程 `net_echo_cli --backend enet` 验证本机回环收发与优雅断开。
- 手工（可选，需本机登录 Steam）：启动 `net_echo_cli --backend steam --host` 创建 AppID 480 Lobby，另一端加入验证 P2P 通信。

---

## Milestone 3 (M3): 扩展层 `vespera::script`、带纪元屏障的过图同步总线与论文级评测基准

### 输入前提与依赖
- 依赖 M1（Memory/Hook/`vespera::compile_options`）与 M2（`vespera::net` / `LoopbackTransport` + `LinkProfile` / `NetBridge` / `LatencySampler`）。
- 参照 `SPEC.md` 第 3.3（`StateSyncBus`）、3.4 节（`vespera::script`）。
- 新增依赖：`lua` (5.4) + `sol2`（通过 `FetchContent` 引入，均以 `SYSTEM` 方式隔离头文件，Lua 静态库不挂载 `/W4 /WX`）。

### 待实现文件列表
1. 状态与带纪元（Epoch-Fenced）过图同步总线：
   - `include/vespera/net/sync_bus.hpp`
   - `core/src/net/sync_bus.cpp`（紧凑二进制帧协议 `[MsgType:1B][Epoch:4B][KeyOrSceneId:4B][PayloadLen:4B][Payload...]`；双通道分离——高频属性默认 Unreliable、过图控制帧强制 Reliable；实现 `SceneTransitionBarrier` 多人过图状态机，支持中途 Peer 断线动态重算仲裁、过图超时自动中止恢复、过期 Epoch 包丢弃及内置 `SyncBusMetrics`）
2. 热重载 C++ 插件与 Lua 脚本宿主：
   - `include/vespera/script/{game_adapter.hpp, plugin_loader.hpp, lua_host.hpp}`
   - `core/src/script/plugin_loader.cpp`（Shadow-Copy `.dll` 及同目录 `.pdb` 至唯一临时目录后 `LoadLibraryW`，附带 `vespera_adapter_abi_version()` ABI 校验，支持连续热重载且原文件无锁）
   - `core/src/script/lua_host.cpp`（基于 Lua 5.4 + Sol2 暴露 `vespera.memory`、`vespera.pointer_chain`、`vespera.watch`、`vespera.sync`、`vespera.log` 及 `on_tick` / `on_scene_change` 回调；全部脚本调用经 `sol::protected_function` 故障隔离）
3. 测试与论文级基准导出工具：
   - `tests/fixtures/sample_plugin.cpp`（编译为独立测试插件 DLL，验证加载/ABI 校验/Tick/连续热重载/卸载）
   - `tests/fixtures/sample_adapter.lua`
   - `tests/test_script_sync.cpp`
   - `examples/script_sync_bench/main.cpp`（支持 `--csv <dir>` 自动产出 `scene_barrier_eval.csv` 与 `script_overhead.csv`）

### 验收标准 (Acceptance Criteria)
- [ ] `StateSyncBus` 在 **3 节点（Host + 2 Clients）** 拓扑下完成高频属性同步与 `SceneTransitionBarrier` 过图握手（`InWorld -> Transitioning -> WaitingForPeers -> InWorld`），并通过全部异常注入测试：
  1. 非对称加载耗时（如 50ms vs 500ms）正常同步收敛；
  2. 过图中途某 Client 掉线时，其余在线节点自动重算仲裁并恢复 `InWorld`，绝不死锁；
  3. 某节点永久挂起超过 `transition_timeout_ms` 时触发安全 Abort 恢复，且滞后的过期 Epoch 报文被安全丢弃；
  4. 在 M2 `LoopbackTransport` **10% 丢包 + 50±10ms 抖动**弱网下，3 节点过图收敛率 100%。
- [ ] `HotReloadPluginLoader` 加载 `sample_plugin.dll` 期间原始 DLL 文件可被覆盖重写，ABI 版本不匹配时安全返回错误，连续执行 20 次 `reload()` 全部成功且无句柄/内存泄漏。
- [ ] `LuaScriptHost` 成功运行 `sample_adapter.lua`（完成多级指针链解析、内存监控、属性与过图同步），且语法错误、运行时异常、`nil` 解引用均被隔离为 `Result` / 日志，宿主不崩溃。
- [ ] 运行 `script_sync_bench.exe --csv out/bench_m3` 自动产出两份论文级 CSV：
  1. `scene_barrier_eval.csv`：干净 / 5% 丢包 / 10% 丢包 / 断线异常 / 超时中止场景下的过图收敛耗时（p50/p95/p99）与无死锁恢复率；
  2. `script_overhead.csv`：同等 4 级指针链 + MemoryWatcher + StateSync 发布任务下，**Native C++ `IGameAdapter`** vs **Lua Sol2 Adapter** 的单帧耗时（p50/p95/p99 μs）以及各自的热重载延迟（ms）。
- [ ] `ctest --preset msvc-x64-release --output-on-failure`（M1 + M2 + M3 全量测试）在 `/W4 /WX` 下 100% 通过。

### 验证方法
- 自动化：`ctest` 全量通过；执行 `script_sync_bench.exe --csv out/bench_m3` 校验两份 CSV 产出完整、数值合理。

---

## Milestone 4 (M4): 注入载体、渲染/逻辑挂载、双开靶机联机与端到端论文评测

### 输入前提与依赖
- 依赖 M1–M3 全部核心库、网络后端与脚本/插件宿主（`/W4 /WX`、C++20、零全局业务单例）。
- 参照 `SPEC.md` 第 4 节（`DllMain` 无 Loader Lock 初始化与 7 步 Clean Unload 完整生命周期）。

### 待实现文件列表
1. 核心总控与注入载体：
   - `include/vespera/core/runtime.hpp`、`core/src/runtime.cpp`（组装 `LocalMemoryAccessor`、`MemoryWatcher`、`HookManager`、`IFrameLoopHost`、`ITransport`、`NetBridge`、`StateSyncBus`、`HotReloadPluginLoader` / `LuaScriptHost`；支持从 `VESPERA_CONFIG` 环境变量或同目录 `vespera.ini` 读取轻量键值配置，内置每帧 Hook 开销 `LatencySampler` 遥测）
   - `runtime_dll/CMakeLists.txt`、`runtime_dll/src/dll_main.cpp`（`DLL_PROCESS_ATTACH` 内严禁 `std::thread`/日志/网络，仅 `DisableThreadLibraryCalls` + Win32 `CreateThread`；支持 `END` 热键与命名事件 `Local\VesperaShutdown_<pid>` 触发严格 7 步 Clean Unload 并以 `FreeLibraryAndExitThread` 退出）
2. 渲染与通用帧循环挂载后端（`backends/hook_render/`）：
   - `backends/hook_render/CMakeLists.txt`（目标 `vespera_hook_render` / `vespera::hook_render`，链接 `d3d11`、`dxgi`）
   - `backends/hook_render/include/vespera/hook/dx11_frame_host.hpp` & `src/dx11_frame_host.cpp`（创建临时隐藏窗口 + Dummy `D3D11CreateDeviceAndSwapChain`，支持硬件设备不可用时回退 `D3D_DRIVER_TYPE_WARP`；提取 `IDXGISwapChain::Present` VTable 槽位后先销毁临时对象再挂载 `HookManager`，Detour 入口强制使用 `InFlightGuard`）
   - `backends/hook_render/include/vespera/hook/generic_tick_host.hpp` & `src/generic_tick_host.cpp`（支持按模块导出符号或特征码直接 Hook 宿主主循环函数，附带 Unity `PlayerLoop` / `UnityPlayer.dll` 挂载接入模板注释）
3. 注入与远程卸载工具（`tools/injector/`）：
   - `tools/injector/CMakeLists.txt`、`tools/injector/main.cpp`（支持 `vespera_injector.exe --pid <pid> --dll <path>` 注入与 `--pid <pid> --unload [--timeout-ms 5000]` 触发命名事件并校验模块卸载完成，附带 `--check-loaded --pid <pid> --module vespera_runtime.dll` 模块存在性检查）
4. 端到端联机靶机与双形态适配器：
   - `examples/dummy_game/main.cpp`（独立 60Hz Win32 靶机：维护 3 级堆指针指向 `PlayerState { float x, y, z; uint32_t scene_id; }` 与 `RemotePlayerState` 槽位；导出/标注可特征码扫描的 `dummy_game_tick()`；支持交互模式 WASD/`N` 切图以及无头自动化模式 `--headless --role host|client --script-input --log <file> --metrics-csv <file>` 输出本地/远端坐标、场景状态、心跳与每帧耗时统计）
   - `plugins/dummy_coop/`：同时提供 **C++ 原生插件 `dummy_coop.dll`** 与 **等价 Lua 脚本 `dummy_coop.lua`**，均通过特征码/多级指针链定位 `dummy_game.exe` 的本地与远端槽位，完成实时 3D 坐标同步与过图同步，并在 `on_detach()` / 卸载时彻底注销所有注册项
5. 测试与论文级端到端验证：
   - `tests/test_runtime.cpp`（覆盖配置解析、`Dx11FrameHost` 在 WARP SwapChain 上的真实 `Present` 劫持/回调/卸载、`GenericTickHost`、`RuntimeContext` 启停闭环）
   - `tests/e2e_smoke.ps1`（端到端冒烟与论文评测脚本：自动双开联机验证 + 对比无注入/C++插件/Lua脚本帧开销 + 连续多次注入/Clean Unload 零崩溃压测，导出 `out/bench_m4/e2e_frame_overhead.csv` 与 `out/bench_m4/clean_unload_stress.csv`）

### 验收标准 (Acceptance Criteria)
- [ ] 全量编译产出 `vespera_runtime.dll`、`vespera_injector.exe`、`dummy_game.exe`、`dummy_coop.dll`、`dummy_coop.lua` 以及所有单元测试，`/W4 /WX` 零错误零警告。
- [ ] `test_runtime` 通过（含真实 `D3D11 WARP` `IDXGISwapChain::Present` 挂载、回调触发与安全摘除）。
- [ ] **双开联机验证（C++ 插件与 Lua 脚本均通过）**：启动两个 `dummy_game.exe`（Host 与 Client），注入 `vespera_runtime.dll`：
  1. Host 移动坐标后，Client 远端槽位实时同步更新（本机同步延迟 < 30ms）；
  2. Host 发起切图后，触发 `SceneTransitionBarrier` 协调过图并恢复同步。
- [ ] **Clean Unload 连续压测**：在持续运行的 `dummy_game.exe` 上连续执行 **至少 30 次（默认脚本支持 `--cycles 50`）**“注入 `vespera_runtime.dll` -> 挂载并稳定运行若干帧 -> 触发 Clean Unload -> 校验 DLL 从进程模块列表彻底消失 -> 校验 `dummy_game.exe` 持续存活无崩溃”，成功率 100%。
- [ ] `tests/e2e_smoke.ps1` 自动产出两份论文级 CSV（`out/bench_m4/e2e_frame_overhead.csv` 与 `out/bench_m4/clean_unload_stress.csv`），且全部 `ctest` 与 `e2e_smoke.ps1` 退出码均为 `0`。

### 验证方法
- 自动化：`ctest --preset msvc-x64-release --output-on-failure`（M1–M4 全部通过）；执行 `powershell -ExecutionPolicy Bypass -File tests/e2e_smoke.ps1` 完成双开联机、帧开销对比与 Clean Unload 连续压测。

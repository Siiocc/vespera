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

## Milestone 3 (M3): 扩展层 `vespera::script` 与状态/过图同步总线

### 输入前提与依赖
- 依赖 M1（Memory/Hook）与 M2（Net/LoopbackTransport/NetBridge）。
- 参照 `SPEC.md` 第 3.3（`StateSyncBus`）、3.4 节。
- 新增依赖：`lua` (5.4) + `sol2`（通过 `FetchContent` 引入）。

### 待实现文件列表
1. 状态与过图同步总线：
   - `include/vespera/net/sync_bus.hpp`
   - `core/src/net/sync_bus.cpp`（二进制协议封包：`[MsgType:1B][Key/SceneId:4B][Payload...]`；实现属性增量同步与 `SceneTransitionBarrier` 多人过图握手）
2. 插件与脚本宿主：
   - `include/vespera/script/{game_adapter.hpp, plugin_loader.hpp, lua_host.hpp}`
   - `core/src/script/plugin_loader.cpp`（Shadow-Copy `.dll` 到 `%TEMP%\vespera_shadow\` 后 `LoadLibraryW`，支持运行时 `reload()` 卸载旧 DLL 并加载新版本）
   - `core/src/script/lua_host.cpp`（向 Lua 暴露 `vespera.memory`、`vespera.pointer_chain`、`vespera.watch`、`vespera.sync`、`vespera.log` 及 `on_tick` / `on_scene_change` 回调）
3. 测试：
   - `tests/test_script_sync.cpp`
   - `tests/fixtures/sample_plugin.cpp`（编译为测试用插件 DLL，验证加载/Tick/热重载/卸载）
   - `tests/fixtures/sample_adapter.lua`

### 验收标准 (Acceptance Criteria)
- [ ] `StateSyncBus` 在两台模拟节点（通过 `LoopbackTransport` 连接）之间完成属性同步（如 `pos_x/pos_y/pos_z`）与过图屏障同步：Host 发起 `begin_scene_transition(2)` -> 双方进入 `Transitioning` -> 双方 `mark_local_scene_loaded(2)` -> 自动恢复 `InWorld`。
- [ ] `HotReloadPluginLoader` 成功加载 `sample_plugin.dll`，原路径 DLL 文件在加载期间**不被系统文件锁占用**（可覆盖写入），调用 `reload()` 后新回调生效且无内存泄漏。
- [ ] `LuaScriptHost` 成功执行 `sample_adapter.lua`：脚本内定义多级指针链、读取宿主进程测试变量、通过 `vespera.sync` 广播更新，且 Lua 运行时错误被捕获为 `Result::error` 不崩溃宿主。

### 验证方法
- 自动化：`ctest` 运行 `test_script_sync`，完整覆盖 `StateSyncBus` 过图状态机、C++ 插件 Shadow-Copy 热重载、Lua 绑定与错误隔离。

---

## Milestone 4 (M4): 注入载体、渲染/逻辑挂载与双开靶机联机 Demo

### 输入前提与依赖
- 依赖 M1–M3 全部核心库与后端。
- 参照 `SPEC.md` 第 4 节（`DllMain` 与 Clean Unload 完整生命周期）。

### 待实现文件列表
1. 核心总控与注入载体：
   - `include/vespera/core/runtime.hpp`、`core/src/runtime.cpp`（组装 Memory / Hook / NetBridge / SyncBus / PluginLoader / LuaHost，读取同目录 `vespera.toml` 或 `vespera.json` 配置）
   - `runtime_dll/CMakeLists.txt`、`runtime_dll/src/dll_main.cpp`（严格遵守无 Loader Lock 初始化 + `END` 热键触发 Clean Unload + `FreeLibraryAndExitThread`）
2. 渲染与逻辑帧挂载后端：
   - `backends/hook_render/dx11_frame_host.cpp`（Dummy SwapChain 获取 `IDXGISwapChain::Present` VTable 地址并安全挂载 `IFrameLoopHost`）
   - `backends/hook_render/generic_tick_host.cpp`（通过特征码/导出函数地址直接挂载目标游戏主循环，同时附带 Unity `PlayerLoop` 挂载模板注释）
3. 注入工具：
   - `tools/injector/main.cpp`（支持 `vespera_injector.exe --pid <pid> --dll vespera_runtime.dll`，采用 `VirtualAllocEx` + `WriteProcessMemory` + `CreateRemoteThread(LoadLibraryW)` 并校验注入结果）
4. 端到端联机靶机与适配器：
   - `examples/dummy_game/main.cpp`（独立 60Hz 循环的 Win32 控制台/窗口靶机：持有 3 级堆指针指向 `PlayerState { float x, y, z; uint32_t scene_id; }`，支持键盘 WASD 移动、按 `N` 切换场景、打印本地与远端镜像坐标）
   - `plugins/dummy_coop/`（针对 `dummy_game.exe` 的适配器：特征码定位全局指针 -> 监控本地坐标与 `scene_id` -> 通过 ENet/Steam 同步至另一实例并写入远端玩家槽位）

### 验收标准 (Acceptance Criteria)
- [ ] 编译产出 `vespera_runtime.dll`、`vespera_injector.exe`、`dummy_game.exe`、`dummy_coop.dll`。
- [ ] **双开联机验证**：启动两个 `dummy_game.exe` 实例（Host 与 Client），使用 `vespera_injector.exe` 分别注入 `vespera_runtime.dll`：
  1. 在 Host 端按 WASD 移动，Client 端实时显示同步后的远端坐标（延迟 < 30ms）。
  2. Host 端按 `N` 切换场景，触发 `SceneTransitionBarrier`，两端协调完成过图并恢复同步。
- [ ] **Clean Unload 验证**：在 `dummy_game.exe` 运行期间按下卸载热键（`END`），日志完整记录卸载 7 步流程，`vespera_runtime.dll` 从进程模块列表中消失，**`dummy_game.exe` 继续正常运行不崩溃**，且支持再次重新注入。

### 验证方法
- 编写 PowerShell 自动化冒烟脚本 `tests/e2e_smoke.ps1`：自动启动两个 `dummy_game.exe`（支持 `--headless --script-input` 参数自动移动与切图），调用 `vespera_injector.exe` 注入，校验两端日志出现远端坐标同步与 Clean Unload 成功记录后返回退出码 `0`。

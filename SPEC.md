# Vespera — Architecture & Interface Specification (`SPEC.md`)

## 1. 项目定位与设计原则

**Vespera** 是一个面向 Windows (x64) 平台的非侵入式内存探针与联机注入引擎（C++20 SDK / Runtime）。核心设计原则：

1. **零全局单例（No Global Singletons）**：所有子系统（Memory / Hook / Net / Script）均由显式的 `vespera::RuntimeContext` 组合持有，通过依赖注入传递引用，确保可测试性与确定性析构（Clean Unload）。
2. **显式错误处理（Zero-Exception Core）**：DLL 注入环境下跨越 SEH / 第三方游戏模块边界抛 C++ 异常极易导致宿主进程崩溃。核心接口统一返回 `vespera::Result<T>`（C++20 下封装兼容 `std::expected` 语义的轻量模板，不依赖 C++23）。
3. **RAII 资源绑定**：所有 Inline Hook、VTable Hook、内存句柄、网络会话均返回不可拷贝、可移动的 RAII Handle，析构时自动安全还原字节与释放资源。
4. **线程边界严格隔离**：Game Thread（被劫持的游戏主循环）禁止阻塞 I/O；Network Thread 禁止直接读写游戏对象内存；跨线程通信全部通过无锁 SPSC 环形队列完成。

---

## 2. 现代 CMake 目录结构树

采用 **CMake 3.25+ + `CMakePresets.json` + `FetchContent`（开源依赖）+ 可选本地 SDK（Steamworks）** 混合管理模式，确保 MSVC 2022 / Clang-cl 开箱即编译，不强依赖外部 vcpkg 全局环境（同时保留 `vcpkg.json` 兼容）。

```text
vespera/
├── CMakeLists.txt                  # 根工程，定义编译选项 (/std:c++20, /W4, SIMD)
├── CMakePresets.json               # msvc-x64-debug / msvc-x64-release / clangcl-x64
├── cmake/
│   ├── Dependencies.cmake          # FetchContent: safetyhook, enet, sol2, lua, spdlog, catch2
│   └── FindSteamworks.cmake        # 可选探测 STEAMWORKS_SDK_DIR；缺失时自动降级跳过 Steam 后端
├── include/
│   └── vespera/
│       ├── core/
│       │   ├── result.hpp          # Result<T, Error> (C++20 expected) & ErrorCode
│       │   ├── spsc_queue.hpp      # 无锁单生产者单消费者环形队列
│       │   ├── runtime.hpp         # RuntimeContext 生命周期总控
│       │   └── log.hpp             # 异步/文件日志封装 (spdlog)
│       ├── memory/
│       │   ├── types.hpp           # Address, MemoryRegion, ProtectFlags
│       │   ├── accessor.hpp        # IMemoryAccessor (In-Process / External)
│       │   ├── scanner.hpp         # Pattern & SIMD PatternScanner (AVX2/SSE2)
│       │   ├── pointer_chain.hpp   # PointerChain 高速解析与缓存
│       │   └── watcher.hpp         # MemoryWatch 运行时差值监控
│       ├── hook/
│       │   ├── hook_handle.hpp     # RAII InlineHookHandle / VTableHookHandle
│       │   ├── hook_manager.hpp    # HookManager & IHookBackend (SafetyHook/MinHook)
│       │   └── frame_loop.hpp      # IFrameLoopHost (DX11/DX12/OpenGL/Unity PlayerLoop)
│       ├── net/
│       │   ├── types.hpp           # PeerId, ChannelId, SendFlags, NetEvent
│       │   ├── transport.hpp       # ITransport 抽象传输接口
│       │   ├── net_bridge.hpp      # Network Thread <-> Game Thread SPSC 桥接器
│       │   └── sync_bus.hpp        # StateSyncBus & SceneTransitionBarrier (过图同步)
│       └── script/
│           ├── game_adapter.hpp    # IGameAdapter (C++ 插件 ABI 基类)
│           ├── plugin_loader.hpp   # Shadow-Copy 热重载 C++ DLL 加载器
│           └── lua_host.hpp        # Sol2 Lua 嵌入式脚本宿主
├── core/                           # 静态库 vespera_core (无 DLL 入口，可直接链接单测)
│   ├── CMakeLists.txt
│   └── src/
│       ├── runtime.cpp
│       ├── memory/                 # accessor_local.cpp, accessor_external.cpp, scanner_simd.cpp, pointer_chain.cpp, watcher.cpp
│       ├── hook/                   # hook_manager.cpp, backend_safetyhook.cpp
│       ├── net/                    # net_bridge.cpp, sync_bus.cpp, transport_loopback.cpp
│       └── script/                 # plugin_loader.cpp, lua_host.cpp
├── backends/                       # 可插拔传输与渲染挂载后端
│   ├── net_enet/                   # vespera_net_enet (ENet UDP 直连/中继)
│   ├── net_steam/                  # vespera_net_steam (Steamworks P2P, AppID 480 支持)
│   └── hook_render/                # vespera_hook_dx11, vespera_hook_unity_loop
├── runtime_dll/                    # 注入载体 vespera_runtime.dll (包含安全 DllMain)
│   ├── CMakeLists.txt
│   └── src/dll_main.cpp
├── tools/
│   └── injector/                   # vespera_injector.exe (命令行注入/卸载工具)
├── plugins/                        # 业务游戏适配器 (换游戏只改这里)
│   └── dummy_coop/                 # 针对测试靶机的最小联机适配器 (C++ + Lua 配置)
├── examples/
│   ├── net_echo_cli/               # M2 网络双端命令行验证工具
│   └── dummy_game/                 # 独立 Win32 控制台/DX11 靶机 (模拟多级指针 + 场景切换)
└── tests/                          # Catch2 自动化单元测试
    ├── test_memory.cpp
    ├── test_hook.cpp
    ├── test_net.cpp
    ├── test_script_sync.cpp
    └── e2e_smoke.ps1
```

---

## 3. 核心接口头文件草案（C++20）

### 3.0 公共基础：`vespera/core/result.hpp`

```cpp
#pragma once
#include <cstdint>
#include <string>
#include <variant>
#include <utility>

namespace vespera {

enum class ErrorCode : uint32_t {
    Ok = 0,
    InvalidArgument,
    AccessDenied,
    NotFound,
    OutOfBounds,
    NullPointerDereference,
    HookInstallFailed,
    HookAlreadyActive,
    NetNotInitialized,
    NetSendFailed,
    NetPeerNotFound,
    ScriptLoadFailed,
    ScriptRuntimeError,
    Timeout,
    InternalError
};

struct Error {
    ErrorCode code{ErrorCode::InternalError};
    std::string message;
};

template <typename T>
class Result {
public:
    Result(T value) : storage_(std::move(value)) {}
    Result(Error err) : storage_(std::move(err)) {}

    [[nodiscard]] bool has_value() const noexcept { return std::holds_alternative<T>(storage_); }
    [[nodiscard]] explicit operator bool() const noexcept { return has_value(); }

    [[nodiscard]] T& value() & { return std::get<T>(storage_); }
    [[nodiscard]] const T& value() const& { return std::get<T>(storage_); }
    [[nodiscard]] T&& value() && { return std::get<T>(std::move(storage_)); }
    [[nodiscard]] const Error& error() const& { return std::get<Error>(storage_); }

private:
    std::variant<T, Error> storage_;
};

template <>
class Result<void> {
public:
    Result() = default;
    Result(Error err) : error_(std::move(err)), ok_(false) {}

    [[nodiscard]] bool has_value() const noexcept { return ok_; }
    [[nodiscard]] explicit operator bool() const noexcept { return ok_; }
    [[nodiscard]] const Error& error() const& { return error_; }

private:
    Error error_{ErrorCode::Ok, {}};
    bool ok_{true};
};

inline Error make_error(ErrorCode code, std::string msg) {
    return Error{code, std::move(msg)};
}

} // namespace vespera
```

---

### 3.1 `vespera::memory` — 内存读写、SIMD 特征码与多级指针链

```cpp
#pragma once
#include "vespera/core/result.hpp"
#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace vespera::memory {

using Address = std::uintptr_t;

enum class MemoryProtect : uint32_t {
    None    = 0,
    Read    = 1 << 0,
    Write   = 1 << 1,
    Execute = 1 << 2,
};

struct MemoryRegion {
    Address base{0};
    std::size_t size{0};
    uint32_t protect_mask{0};   // Bitwise OR of MemoryProtect
    bool is_private{false};     // MEM_PRIVATE vs MEM_IMAGE / MEM_MAPPED
};

struct RegionFilter {
    uint32_t required_protect{static_cast<uint32_t>(MemoryProtect::Read)};
    bool include_image{true};
    bool include_private{true};
    bool include_mapped{false};
    std::size_t min_size{0};
};

// 底层内存访问抽象：统一进程内 (LocalMemoryAccessor) 与跨进程 (ExternalMemoryAccessor)
class IMemoryAccessor {
public:
    virtual ~IMemoryAccessor() = default;

    [[nodiscard]] virtual Result<void> read_bytes(Address addr, std::span<std::byte> out) const = 0;
    [[nodiscard]] virtual Result<void> write_bytes(Address addr, std::span<const std::byte> data) = 0;

    [[nodiscard]] virtual Result<Address> get_module_base(std::string_view module_name) const = 0;
    [[nodiscard]] virtual Result<MemoryRegion> get_module_region(std::string_view module_name) const = 0;
    [[nodiscard]] virtual Result<std::vector<MemoryRegion>> enumerate_regions(const RegionFilter& filter) const = 0;

    template <typename T>
        requires std::is_trivially_copyable_v<T>
    [[nodiscard]] Result<T> read(Address addr) const {
        T val{};
        auto bytes = std::as_writable_bytes(std::span<T, 1>{&val, 1});
        if (auto res = read_bytes(addr, bytes); !res) return res.error();
        return val;
    }

    template <typename T>
        requires std::is_trivially_copyable_v<T>
    [[nodiscard]] Result<void> write(Address addr, const T& val) {
        auto bytes = std::as_bytes(std::span<const T, 1>{&val, 1});
        return write_bytes(addr, bytes);
    }
};

// 预编译 IDA 风格特征码："48 8B 05 ? ? ? ? 48 85 C0"
class Pattern {
public:
    [[nodiscard]] static Result<Pattern> compile(std::string_view ida_pattern);

    [[nodiscard]] std::span<const uint8_t> bytes() const noexcept { return bytes_; }
    [[nodiscard]] std::span<const uint8_t> mask() const noexcept { return mask_; } // 0xFF=match, 0x00=wildcard
    [[nodiscard]] std::size_t anchor_index() const noexcept { return anchor_idx_; } // 首非通配符字节索引，用于 SIMD 加速

private:
    std::vector<uint8_t> bytes_;
    std::vector<uint8_t> mask_;
    std::size_t anchor_idx_{0};
};

class PatternScanner {
public:
    explicit PatternScanner(const IMemoryAccessor& accessor) : accessor_(accessor) {}

    // 在指定区域内使用 AVX2/SSE2 加速扫描
    [[nodiscard]] Result<std::vector<Address>> scan_region(
        const MemoryRegion& region, const Pattern& pattern, std::size_t max_results = 64) const;

    [[nodiscard]] Result<Address> scan_module_first(
        std::string_view module_name, const Pattern& pattern) const;

    // 针对 RIP-relative 指令 (如 mov rax, [rip+disp32]) 自动解析目标绝对地址
    [[nodiscard]] Result<Address> resolve_rip_relative(
        Address instruction_addr, std::size_t disp_offset, std::size_t instruction_len) const;

private:
    const IMemoryAccessor& accessor_;
};

// 多级指针链高速解析器（抽象自 mem-pointer-lab）
class PointerChain {
public:
    PointerChain(std::string module_name, std::ptrdiff_t base_offset, std::vector<std::ptrdiff_t> offsets);
    PointerChain(Address absolute_base, std::vector<std::ptrdiff_t> offsets);

    // 逐级安全解引用并校验可读范围；支持缓存基址以减少 GetModuleHandle 开销
    [[nodiscard]] Result<Address> resolve(const IMemoryAccessor& accessor) const;
    void invalidate_cache() noexcept;

private:
    std::string module_name_;
    Address static_base_{0};
    std::ptrdiff_t base_offset_{0};
    std::vector<std::ptrdiff_t> offsets_;
    mutable Address cached_module_base_{0};
};

// 运行时内存差值监控（Game Thread 每帧轮询，无堆分配热路径）
using WatchId = uint32_t;
using WatchCallback = std::function<void(WatchId id, std::span<const std::byte> old_val, std::span<const std::byte> new_val)>;

class MemoryWatcher {
public:
    explicit MemoryWatcher(const IMemoryAccessor& accessor);

    [[nodiscard]] WatchId add_watch(PointerChain chain, std::size_t value_size, WatchCallback cb);
    bool remove_watch(WatchId id);
    void poll(); // 在 Game Thread 调用，检测字节变化并触发回调

private:
    const IMemoryAccessor& accessor_;
    struct Entry;
    std::vector<Entry> entries_;
    WatchId next_id_{1};
};

} // namespace vespera::memory
```

---

### 3.2 `vespera::hook` — 函数劫持、虚表 Hook 与渲染/逻辑帧循环挂载

```cpp
#pragma once
#include "vespera/core/result.hpp"
#include "vespera/memory/types.hpp"
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>

namespace vespera::hook {

// 用于 Clean Unload 时统计当前仍在执行中的 Hook 回调数量
class InFlightGuard {
public:
    explicit InFlightGuard(std::atomic<uint32_t>& counter) noexcept : counter_(counter) {
        counter_.fetch_add(1, std::memory_order_acquire);
    }
    ~InFlightGuard() noexcept {
        counter_.fetch_sub(1, std::memory_order_release);
    }
    InFlightGuard(const InFlightGuard&) = delete;
    InFlightGuard& operator=(const InFlightGuard&) = delete;
private:
    std::atomic<uint32_t>& counter_;
};

// RAII Inline Hook 句柄（析构自动摘除）
class InlineHookHandle {
public:
    InlineHookHandle() = default;
    ~InlineHookHandle();
    InlineHookHandle(InlineHookHandle&& other) noexcept;
    InlineHookHandle& operator=(InlineHookHandle&& other) noexcept;
    InlineHookHandle(const InlineHookHandle&) = delete;
    InlineHookHandle& operator=(const InlineHookHandle&) = delete;

    [[nodiscard]] bool active() const noexcept;
    [[nodiscard]] void* original_trampoline() const noexcept;

    template <typename FnPtr>
    [[nodiscard]] FnPtr original() const noexcept {
        return reinterpret_cast<FnPtr>(original_trampoline());
    }

    Result<void> disable();
    Result<void> enable();
    void reset(); // 彻底卸载并释放

private:
    friend class HookManager;
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// RAII VTable Hook 句柄（支持单槽位安全替换与还原）
class VTableHookHandle {
public:
    VTableHookHandle() = default;
    ~VTableHookHandle();
    VTableHookHandle(VTableHookHandle&&) noexcept;
    VTableHookHandle& operator=(VTableHookHandle&&) noexcept;
    VTableHookHandle(const VTableHookHandle&) = delete;
    VTableHookHandle& operator=(const VTableHookHandle&) = delete;

    [[nodiscard]] void* original_fn() const noexcept;
    void reset();

private:
    friend class HookManager;
    void** vtable_slot_{nullptr};
    void* original_fn_{nullptr};
};

class HookManager {
public:
    HookManager();
    ~HookManager();

    [[nodiscard]] Result<InlineHookHandle> create_inline(memory::Address target, void* detour);
    [[nodiscard]] Result<VTableHookHandle> create_vtable(void* instance_or_vtable, std::size_t index, void* detour, bool is_instance = true);

    // 卸载阶段调用：等待所有活跃 Hook 回调退出
    [[nodiscard]] std::atomic<uint32_t>& in_flight_counter() noexcept { return in_flight_; }
    bool wait_until_quiescent(uint32_t timeout_ms) const noexcept;

private:
    std::atomic<uint32_t> in_flight_{0};
};

// 通用游戏主循环挂载点抽象（DX11 Present / DX12 / OpenGL / Unity PlayerLoop / 通用函数）
struct FrameContext {
    uint64_t frame_index{0};
    double delta_seconds{0.0};
    void* native_device{nullptr}; // 如 ID3D11Device*，非渲染 Hook 为 nullptr
};

using FrameCallback = std::function<void(const FrameContext&)>;

class IFrameLoopHost {
public:
    virtual ~IFrameLoopHost() = default;
    [[nodiscard]] virtual Result<void> attach(HookManager& hooks, FrameCallback on_frame) = 0;
    virtual void detach() = 0;
};

} // namespace vespera::hook
```

---

### 3.3 `vespera::net` — 双后端传输层与过图状态同步总线

```cpp
#pragma once
#include "vespera/core/result.hpp"
#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace vespera::net {

using PeerId = uint64_t;     // SteamID64 或 ENet Peer ID
using ChannelId = uint8_t;

enum class SendFlags : uint8_t {
    Reliable          = 0,
    Unreliable        = 1,
    UnreliableNoDelay = 2,
};

enum class NetEventType : uint8_t {
    PeerConnected,
    PeerDisconnected,
    PacketReceived,
    LobbyCreated,
    LobbyJoined,
};

struct NetEvent {
    NetEventType type{NetEventType::PacketReceived};
    PeerId peer{0};
    ChannelId channel{0};
    uint64_t lobby_id{0};
    std::vector<std::byte> payload;
};

struct TransportConfig {
    std::string bind_address{"0.0.0.0"};
    uint16_t port{7777};
    uint32_t max_peers{16};
    uint32_t steam_app_id{480}; // 默认兼容 Spacewar AppID 480
    bool pump_on_game_thread{false};
};

// 统一网络传输抽象（ENet / Steamworks P2P / Loopback 均实现此接口）
class ITransport {
public:
    virtual ~ITransport() = default;

    [[nodiscard]] virtual Result<void> start_host(const TransportConfig& cfg) = 0;
    [[nodiscard]] virtual Result<void> connect(std::string_view endpoint_or_lobby_id) = 0;
    virtual void shutdown() = 0;

    [[nodiscard]] virtual Result<void> send(
        PeerId peer, ChannelId channel, std::span<const std::byte> data, SendFlags flags) = 0;
    [[nodiscard]] virtual Result<void> broadcast(
        ChannelId channel, std::span<const std::byte> data, SendFlags flags) = 0;

    // 非阻塞轮询，将收到的网络事件写入 out_events
    virtual void poll(std::vector<NetEvent>& out_events) = 0;

    [[nodiscard]] virtual PeerId local_peer_id() const noexcept = 0;
    [[nodiscard]] virtual bool is_host() const noexcept = 0;
};

// 场景/过图同步屏障（抽象自 silver-pines-coop 过图同步实战）
enum class SceneSyncState : uint8_t {
    InWorld,
    Transitioning,
    WaitingForPeers,
};

class StateSyncBus {
public:
    using PropertyKey = uint32_t; // FNV-1a hash of property name
    using StateApplyCallback = std::function<void(PeerId from, PropertyKey key, std::span<const std::byte> data)>;

    void register_property(PropertyKey key, StateApplyCallback on_remote_update);
    void publish_local_state(PropertyKey key, std::span<const std::byte> data, SendFlags flags = SendFlags::Unreliable);

    // 过图同步：广播切图请求并等待所有在线 Peer 就绪
    void begin_scene_transition(uint32_t target_scene_id);
    void mark_local_scene_loaded(uint32_t loaded_scene_id);
    [[nodiscard]] SceneSyncState scene_state() const noexcept;

    // 在 Game Thread 每帧驱动：消费来自 NetBridge 的事件并发送待发队列
    void tick_game_thread();
};

} // namespace vespera::net
```

---

### 3.4 `vespera::script` — 热重载 C++ 插件与 Lua 扩展层

```cpp
#pragma once
#include "vespera/core/result.hpp"
#include "vespera/hook/frame_loop.hpp"
#include "vespera/memory/accessor.hpp"
#include "vespera/net/sync_bus.hpp"
#include <filesystem>
#include <memory>
#include <string_view>

namespace vespera::script {

struct AdapterContext {
    memory::IMemoryAccessor& memory;
    hook::HookManager& hooks;
    net::StateSyncBus& sync_bus;
};

// 特定游戏的 C++ 插件接口（换游戏只需实现此接口并编译为插件 DLL）
class IGameAdapter {
public:
    virtual ~IGameAdapter() = default;
    [[nodiscard]] virtual std::string_view name() const noexcept = 0;
    [[nodiscard]] virtual Result<void> on_attach(AdapterContext& ctx) = 0;
    virtual void on_game_tick(const hook::FrameContext& frame) = 0;
    virtual void on_detach() = 0;
};

// 插件 DLL 导出符号约定：
// extern "C" __declspec(dllexport) vespera::script::IGameAdapter* vespera_create_adapter();
// extern "C" __declspec(dllexport) void vespera_destroy_adapter(vespera::script::IGameAdapter*);

// Shadow-Copy 热重载加载器：复制 DLL 至临时目录再 LoadLibrary，允许游戏运行时重新编译原 DLL
class HotReloadPluginLoader {
public:
    explicit HotReloadPluginLoader(AdapterContext& ctx);
    ~HotReloadPluginLoader();

    [[nodiscard]] Result<void> load(const std::filesystem::path& dll_path);
    [[nodiscard]] Result<void> reload();
    void unload();
    void dispatch_tick(const hook::FrameContext& frame);

private:
    AdapterContext& ctx_;
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Sol2 Lua 嵌入式脚本宿主（用于快速定义偏移、特征码与同步规则）
class LuaScriptHost {
public:
    explicit LuaScriptHost(AdapterContext& ctx);
    ~LuaScriptHost();

    [[nodiscard]] Result<void> load_file(const std::filesystem::path& lua_path);
    [[nodiscard]] Result<void> reload();
    void dispatch_tick(const hook::FrameContext& frame);

private:
    AdapterContext& ctx_;
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace vespera::script
```

---

## 4. 生命周期与线程模型

### 4.1 架构与数据流拓扑

```mermaid
flowchart LR
    subgraph OS["Windows Loader"]
        DllMain["DllMain (DLL_PROCESS_ATTACH)\n仅 DisableThreadLibraryCalls + CreateThread"]
    end

    subgraph Bootstrap["Bootstrap Thread (所有者)"]
        RT["vespera::RuntimeContext\n(栈上/unique_ptr 持有所有子系统)"]
    end

    subgraph GameThread["Game Thread (Hooked Present / PlayerLoop)"]
        Watch["MemoryWatcher::poll()"]
        Adapter["IGameAdapter / Lua on_tick()"]
        Bus["StateSyncBus::tick_game_thread()"]
    end

    subgraph Queues["Lock-Free SPSC Queues"]
        Q_Out["game_to_net_queue_"]
        Q_In["net_to_game_queue_"]
    end

    subgraph NetThread["Network Thread (std::jthread)"]
        Transport["ITransport (ENet / Steam P2P)"]
    end

    DllMain -->|"CreateThread"| Bootstrap
    Bootstrap -->|"挂载 Hook"| GameThread
    Bootstrap -->|"启动 jthread"| NetThread
    Watch --> Adapter --> Bus
    Bus -->|"push outbound"| Q_Out -->|"pop & send"| Transport
    Transport -->|"poll & push"| Q_In -->|"pop & apply"| Bus
```

### 4.2 关键安全约束

1. **`DllMain` 安全初始化**：
   - 在 `DLL_PROCESS_ATTACH` 内**严禁**创建 `std::thread`、初始化 spdlog、加载其他 DLL 或调用 `SteamAPI_Init()`（会触发 Windows OS Loader Lock 死锁）。
   - 仅执行 `DisableThreadLibraryCalls(hModule)` 并调用 Win32 原生 `CreateThread(..., bootstrap_thread_proc, hModule, ...)` 后立即 `CloseHandle` 并返回 `TRUE`。
2. **主循环同步点（Game Thread vs Network Thread）**：
   - **Game Thread**（处于被 Hook 的渲染 `Present` 或 Unity `PlayerLoop` 中）执行 `InFlightGuard` 计数 -> 消费 `net_to_game_queue_` 并将远端状态写入目标内存 -> 轮询 `MemoryWatcher` -> 执行插件/Lua `on_game_tick()` -> 将本地增量状态推入 `game_to_net_queue_`。
   - **Network Thread** 独立循环：消费 `game_to_net_queue_` 调用 `ITransport::send()`，并周期性调用 `ITransport::poll()` 推入 `net_to_game_queue_`。
   - *Steamworks 线程特别说明*：若目标游戏自身未初始化 SteamAPI，Vespera 的 `SteamP2PTransport` 在 Network Thread 独占调用 `SteamAPI_RunCallbacks()`；若目标游戏已内置 Steamworks，则提供配置项 `pump_on_game_thread = true` 切换至 Game Thread 同步泵，避免双线程并发回调竞争。
3. **安全卸载（Clean Unload）严格时序**：
   当触发卸载热键（默认 `END`）或外部 IPC 命令时，由 Bootstrap Thread 按以下顺序执行：
   1. 置位 `shutdown_requested_` 原子标志，通知 Game Thread 回调跳过业务逻辑。
   2. 停止 Network Thread（`net_thread_.request_stop(); net_thread_.join();`），调用 `ITransport::shutdown()`。
   3. 卸载上层扩展：调用 `LuaScriptHost` 与 `HotReloadPluginLoader::unload()`（触发 `on_detach()`）。
   4. 摘除所有 Hook：`IFrameLoopHost::detach()` 与 `HookManager` 释放所有 Handle。
   5. **静止屏障（Quiescent Wait）**：调用 `HookManager::wait_until_quiescent(2000)` 等待 `in_flight_ == 0`，随后额外 `Sleep(50)` 确保挂起线程完全离开本 DLL 的 `.text` 代码段。
   6. 销毁 `RuntimeContext`（刷盘日志、释放堆内存）。
   7. 调用 `FreeLibraryAndExitThread(hModule, 0)` 安全退出并从宿主进程卸载模块。

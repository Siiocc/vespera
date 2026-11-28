# Vespera — Claude CLI Engineering Rules

本项目为 Windows x64 C++20 开源项目 **Vespera**（非侵入式内存探针与联机注入引擎）。
所有架构与接口定义以 `SPEC.md` 为准，阶段拆分与验收标准以 `PLAN.md` 为准。

## 硬性工程铁律
1. **严格按阶段执行**：每次只实现当前指定 Milestone 的范围，绝不提前编写后续 Milestone 的业务代码。
2. **零全局单例**：禁止新增全局单例或静态可变业务状态；子系统通过构造函数注入引用并由 `RuntimeContext` 统一持有。
3. **无异常核心边界**：对外接口统一使用 `vespera::Result<T>` 返回错误，不向调用方或宿主进程抛出未捕获 C++ 异常。
4. **Windows / MSVC 避坑规范**：
   - 所有包含 `<windows.h>` 的编译单元统一定义 `WIN32_LEAN_AND_MEAN` 与 `NOMINMAX`，且 `<winsock2.h>` 必须在 `<windows.h>` 之前引入。
   - **SEH 与 C++ 析构隔离（防止 C2712 编译错误）**：使用 `__try / __except` 的内存安全读写逻辑必须隔离在不含任何需析构 C++ 对象（如 `std::string`、`Result`）的独立纯 C 辅助函数内，再由外层 C++ 函数包装为 `Result`。
   - 严格使用 `/std:c++20`（不要误用 C++23 的 `<expected>`）；开启 `/W4` 且新代码零警告。
5. **交付前必跑验证**：每次修改后必须实际执行 `cmake --build` 与 `ctest`，所有测试全部通过且无崩溃后才能结束本轮任务。

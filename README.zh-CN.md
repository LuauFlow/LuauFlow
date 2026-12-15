# LuauFlow

[English](./README.md) | **简体中文**

[![License](https://img.shields.io/badge/License-Apache_2.0-blue.svg)](./LICENSE)
[![C++20](https://img.shields.io/badge/C%2B%2B-20-00599C.svg)](./CMakeLists.txt)
[![Luau](https://img.shields.io/badge/Luau-0.750-blueviolet.svg)](./Tools/luau_version.json)
[![Unreal Engine](https://img.shields.io/badge/UE%20Plugin-5.8%2B-313131.svg)](./UserGuide/zh-CN/05-UE-Integration.md)
[![.NET Standard](https://img.shields.io/badge/.NET%20Standard-2.1%20Protocol-512BD4.svg)](./csharp/LuauFlow.Protocol)

> **基于二进制 Buffer 协议的跨引擎 Luau 行为驱动与脚本集成内核 —— 提供高性能 Luau ↔ C++20 批量二进制通信协议、`--!strict` HFSM/协程运行时、确定性锁步子系统与三端代码生成器。**

LuauFlow 以**高性能 Luau ↔ C++ 二进制通信协议**为底座，通过清晰的三层职责划分将**脚本逻辑编排**、**宿主接入**与**项目动作执行**彻底解耦，可统一驱动玩家玩法、NPC AI、载具控制、技能流程、ECS 大规模单位（如 UE Mass、Unity DOTS、自研 ECS）与各类仿真实体：

- **二进制 Buffer 协议与通用内核（本仓库）**：100% 引擎无关的纯 C++20 运行时（零异常、零 RTTI）+ 薄 C ABI（[`include/luauflow/c_api.h`](./include/luauflow/c_api.h)）+ Luau 0.750 VM + [`*.buffer.yaml`](./Protocols)（`schema: 1`）三端代码生成器（C++ / Luau / C# `.NET Standard 2.1`）+ 内置 `--!strict` HFSM 与协程调度框架 + 可选受限同步数值公式求值入口 + 确定性锁步子系统。
- **Unreal Engine 插件套件（[LuauFlowUEPlugin](https://github.com/LuauFlow/LuauFlowUEPlugin)）**：面向 Unreal Engine 5.8+（同时以兼容 UE 5.4–5.7 为目标）的模块化插件（含共享 Virtual `ULuauFlowScriptBinding` 的 `LuauFlowCore`、`LuauFlowActor`、`LuauFlowMass`，以及按需扩展 `LuauFlowActorGAS`［`UAbilityTask_RunLuauScript` / `ApplyEffectToTarget` / `ULuauFlowGameplayEffectExecutionCalculation`］、`LuauFlowMassStandard`、`LuauFlowMassActorBridge`），不强绑任何移动、动画或网络方案。
- **C# 宿主与 Unity**。[`LuauFlow.Runtime`](./csharp/LuauFlow.Runtime) 通过 ABI 1 调用原生共享库。Object 与 ECS 两个独立宿主通过 [LuauFlowUnity](https://github.com/LuauFlow/LuauFlowUnity/tree/v0.2.0) 接入 GameObject 和 Unity Entities。参见 [C# 源码](./csharp)与[Unity 接入](./UserGuide/zh-CN/07-Unity-Integration.md)。
- **项目执行层**：定义自定义项目通信协议（`0x8000..0xFFFF`），由实体绑定的执行器解释高层意图（移动、动作、技能、载具操控、场景交互等）并提交不可变回执凭据。

---

## 核心特性

- **高性能 Luau ↔ C++ 双向二进制 Buffer 通信协议（`schema: 1`）**：在 `*.buffer.yaml` 单点定义跨边界事件（`Inbound`）与意图（`Outbound`），同时支持纯定长 POD 与扩展复合类型（`struct`、`oneof`、有界 `repeated`、`map<K, V>` 严格键升序及声明式 `required` 句柄），自动生成 C++20 头文件、Luau `buffer` 编解码与零 GC / 无 `unsafe` 的 C#（`.NET Standard 2.1` `Span<byte>`）代码，内置自动 `ValidatePayload`、`VisitHandles` 与 64 位 FNV-1a `SchemaHash` 一致性校验。
- **每帧单次编排步进 + 可选受限同步数值求值**：双向二进制 Buffer 在每个逻辑帧仅执行一次编排 `lua_resume` 完成整批实体更新（稳态 Luau GC 分配 `< 1 KB/帧`）；非确定性权威 World 可按需启用受限同步数值公式求值（`lua_pcall`），运行在彻底隔离的只读公式线程、AST 白名单与独立安全点预算内，适配 GAS `ExecutionCalculation` 等高频同步计算。
- **通用实体与 Virtual 宿主行为驱动（HFSM 与解耦协程调度器）**：内置 `--!strict` [`@luauflow/hfsm`](./Scripts/LuauFlow/hfsm.luau) 与 [`@luauflow/scheduler`](./Scripts/LuauFlow/scheduler.luau)，提供协程对象池、单调 `ActionToken` + `HostEpoch` 幽灵事件拦截、退出状态自动取消在途动作、实体预留终态可靠交付，以及可选 16 字节 POD 表现状态镜像（[`@luauflow/presentation`](./Scripts/LuauFlow/presentation.luau)），同一套脚本可复用于玩家、NPC、载具、各类 ECS 单位及逻辑/技能宿主（在 UE 中涵盖 `Actor`、`UWorldSubsystem`、GAS `GameplayAbility` 与 UE Mass 实体）。
- **跨平台逐比特确定性与回放**：内置可选确定性沙盒（AST 静态护栏、53 位定点数学库、每实体 Xoshiro256\*\* PRNG、1,024 帧 FNV-1a Hash 环、二进制录像回放与分叉转储），实测 Win64 MSVC 与 Linux GCC 连续 **10,000 帧逐比特一致**。
- **独立 C++/C 嵌入与 UE 插件同步**：既可通过 CMake / C ABI 嵌入任意引擎，也可通过 [`Tools/BuildLuau.py`](./Tools/BuildLuau.py) 与 [`Tools/SyncToUE.py`](./Tools/SyncToUE.py) 与 [`LuauFlowUEPlugin`](https://github.com/LuauFlow/LuauFlowUEPlugin) 仓库协同使用。

---

## 方案对比（优缺点与边界）

没有银弹，选型应结合团队架构与热更/性能诉求客观权衡：

| 维度 | LuauFlow | 传统 Lua 反射方案（UnLua / xLua 等） | 引擎自带方案（UE 蓝图·StateTree / Unity C#·DOTS） |
| --- | --- | --- | --- |
| **编写方式** | `+` 纯文本 `--!strict` HFSM + 协程，易 Diff / Code Review<br>`-` 跨边界交互须先定义 YAML 协议并实现执行器，不如反射随手即用 | `+` 可直接调用引擎海量已导出 API，上手快<br>`-` 动态类型 + 隐式反射依赖，大项目重构风险偏高 | `+` 与编辑器、调试器深度集成，零额外框架<br>`-` 蓝图二进制资产难合并，C++ 迭代偏慢 |
| **架构适配（Object / ECS）** | `+` 一份脚本通吃 Object 与各类 ECS（如 UE Mass、Unity DOTS、自研 ECS）<br>`-` 仅管高层逻辑编排，项目须维护执行器与组件/数据映射 | `+` 对 `UObject` / `MonoBehaviour` 贴合度最高、开箱即用<br>`-` 强绑定对象反射，难以直接接入无对象 ECS | `+` Object 与 ECS 各自生态最完整<br>`-` 两套体系的逻辑通常割裂、难以直接复用 |
| **热更新** | `+` 脚本层支持开发期事务式热重载（保留黑板、失败零改动）与发布期 `.luauc` 字节码分发<br>`-` **仅限脚本层**：C++ 执行器 Bug 或修改 YAML 协议结构（`SchemaHash` 变更）无法热更，须重编 | `+` 脚本层可热更，且有时可组合已导出 API 应急修补<br>`-` 原生 C++ 缺陷或未导出接口仍须重编 | `+` 编辑器内蓝图 / C# 迭代流畅<br>`-` 线上原生逻辑热更受平台与编译限制大 |
| **性能边界** | `+` 每帧单次 `lua_resume` + 批量二进制 Buffer，热路径零分配（CI 门禁：稳态 `< 1 KB/帧`、空 Step P95 `< 0.02 ms`）<br>`-` 异步批处理天然有 **1 帧级延迟**，不适合密集数值/物理计算 | `+` 低频调用开销可控<br>`-` 大规模高频逐调用跨边界易产生反射查表与 GC 抖动 | `+` 原生 C++ / Burst 算力上限最高、零跨语言延迟<br>`-` 蓝图 VM 仍有解释开销 |
| **AI 编程友好** | `+` 全纯文本 + `--!strict` + 窄 YAML 契约 + 独立无引擎单测闭环<br>`-` Luau 公开训练语料少于标准 Lua / C#，需提供项目协议与框架文档上下文 | `+` 语料丰富<br>`-` 动态类型 + 庞大隐式反射 API，AI 较易产生接口幻觉 | `+` C# / C++ 语料极丰富<br>`-` 蓝图/状态树等二进制可视化资产，AI 难直接读写与 Diff |

---

## 为什么选择 Luau 而不是标准 Lua / LuaJIT？

| 维度 | Luau | 标准 Lua（5.1–5.4） | LuaJIT |
| --- | --- | --- | --- |
| **类型系统** | 原生渐进式强类型（`--!strict`）+ 成熟 `luau-lsp`，编译期拦下拼写与类型错 | 纯动态类型，需依赖第三方注解工具 | 纯动态类型 |
| **二进制协议与向量** | 原生 `buffer` 与 `vector` 值类型，脚本零分配读写协议 | 无原生 `buffer` / `vector`，依赖 userdata 装箱或 C 扩展 | 依赖 FFI `cdata`，跨平台一致性受限 |
| **沙盒与确定性基础** | 原生 `luaL_sandbox` 隔离 + 开放 `Luau.Ast`，加载前可静态禁用非确定性 API | 需自行封装环境与外部静态分析 | 同左，且 FFI 难以做严格沙盒 |
| **平台与运行态** | 全平台一致的现代 VM + 可选 Native CodeGen，Roblox 持续维护（MIT） | 跨平台极佳，但纯解释性能有限 | 主机/移动端/ARM64 常受架构与内存限制，上游演进停滞 |
| **代价与限制** | **第三方库生态远小于标准 Lua；无 LuaJIT FFI**，底层能力须经 C API / 协议显式桥接 | 生态最成熟，嵌入简单 | FFI 直调 C 函数极方便 |

---

## 快速开始

### 1. 独立构建与测试 C++20 通用核心

**前置依赖**：CMake 3.28+、C++20 编译器（Windows 使用 MSVC ABI，Linux 使用 GCC 或 Clang）、Python 3.10+，完整托管测试还需 .NET 10 SDK 和 .NET 8 运行时。

```powershell
# 克隆仓库
git clone https://github.com/LuauFlow/LuauFlow
cd LuauFlow

# 1. 校验 / 生成三端 Buffer 协议代码（C++ / Luau / C#）
python Tools/LuauFlowBufferGen.py --scan Protocols --check

# 2. 编译 LuauFlow C++20 内核并运行无引擎单元测试
cmake -S . -B build
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure

# 3. （可选）运行 Python 生成器测试与 C# .NET Standard 2.1 往返测试
pytest Tools/tests
dotnet test csharp/LuauFlow.Protocol.Tests
```

### 2. 配合 Unreal Engine 插件（`LuauFlowUEPlugin`）使用

1. 将配套插件仓库 [LuauFlowUEPlugin](https://github.com/LuauFlow/LuauFlowUEPlugin) 克隆到 `<YourUEProject>/Plugins/`。
2. 编译预编译 Luau 静态库并同步通用核心至 `LuauFlowCore`：
   ```powershell
   # 开发模式（Windows 目录联接 Junction）
   python Tools/BuildLuau.py --output "<YourUEProject>/Plugins/LuauFlowCore/Source/LuauThirdParty/Win64"
   python Tools/SyncToUE.py --plugin "<YourUEProject>/Plugins/LuauFlowCore"

   # 或打包自包含副本（适合独立分发或提交至 Fab）
   python Tools/SyncToUE.py --plugin "<YourUEProject>/Plugins/LuauFlowCore" --bundle
   ```

完整分步教程、自定义 Buffer 协议定义与最小代码示例请参阅 [快速开始](./UserGuide/zh-CN/03-Getting-Started.md)和 [Unreal Engine 接入](./UserGuide/zh-CN/05-UE-Integration.md)。

---

## 安装 Unity 包

按[Unity 接入](./UserGuide/zh-CN/07-Unity-Integration.md)中的 Git 配置安装 [LuauFlowUnity](https://github.com/LuauFlow/LuauFlowUnity/tree/v0.2.0)。各包统一固定到 `v0.2.0`。需要多个独立逻辑世界时，参见[Runtime 隔离与扩展](./UserGuide/zh-CN/08-Runtime-Isolation-and-Extensibility.md)。所有组合保留 [Core](https://github.com/LuauFlow/LuauFlowUnity/tree/v0.2.0/Packages/com.luauflow.core)，按需加装 [Object](https://github.com/LuauFlow/LuauFlowUnity/tree/v0.2.0/Packages/com.luauflow.object) 或 [Entities](https://github.com/LuauFlow/LuauFlowUnity/tree/v0.2.0/Packages/com.luauflow.entities)。Core 提供 Win64 和 Linux x64 运行库、内置脚本与裁剪规则。项目入口为 `Assets/StreamingAssets/LuauFlow/Scripts/Game/main.luau`。

主验 Unity 6000.3.18f1，Core 和 Object 同时验证 2022.3.14f1。默认由 UPM 解析 Entities 依赖。复现 ECS 测试基线时，在项目清单中将 `com.unity.entities` 固定到 1.3.14，最低 Editor 版本为 2022.3.20f1。独立源码构建可在原生开发者终端运行 [`python Tools/RunHostTests.py`](./Tools/RunHostTests.py)。

## 用户指南

查看 **[用户指南总入口](./UserGuide/README.md)** 或直接跳转对应章节：

| 章节 | 标题 | 内容摘要 |
| --- | --- | --- |
| 01 | [概览](./UserGuide/zh-CN/01-Overview.md) | 核心理念、功能清单、适用场景与核心术语 |
| 02 | [架构设计](./UserGuide/zh-CN/02-Architecture.md) | 三层职责边界、模块依赖关系、单帧流程、线程与生命周期模型 |
| 03 | [快速开始](./UserGuide/zh-CN/03-Getting-Started.md) | 独立 Core 构建、UE 插件接入、自定义 Buffer 协议与代码生成、最小守卫巡逻示例 |
| 04 | [Luau 脚本编写](./UserGuide/zh-CN/04-Luau-Scripting.md) | HFSM 状态机、协程调度器、动作封装、可选表现镜像与零 GC 最佳实践 |
| 05 | [Unreal Engine 接入](./UserGuide/zh-CN/05-UE-Integration.md) | `LuauFlowCore`、共享 Virtual `ScriptBinding`、`LuauFlowActor`、GAS（`AbilityTask` / `ApplyEffectToTarget` / `ExecutionCalculation`）、`LuauFlowMass` 与 Actor↔Mass 重绑 |
| 06 | [高级主题](./UserGuide/zh-CN/06-Advanced-Topics.md) | C/C++ 嵌入、同步数值求值、分阶段 Watchdog 与加载耗时、联机与确定性锁步回放、编辑器工具链与混合 `.luauc` 打包 |
| 07 | [Unity 接入](./UserGuide/zh-CN/07-Unity-Integration.md) | Git UPM 安装、Object 与 ECS 示例、混合宿主、AOT、统计与锁步 |
| 08 | [Runtime 隔离与扩展](./UserGuide/zh-CN/08-Runtime-Isolation-and-Extensibility.md) | 多实例、模块访问、授权、资源配额和故障恢复 |

---

## 开源协议与署名说明

LuauFlow 采用 **Apache License 2.0** 协议开源（免费且可商用），详见 [`LICENSE`](./LICENSE) 与 [`NOTICE`](./NOTICE)。

根据 **Apache License 2.0 第 4(d) 条**，分发包含 LuauFlow 的产品或衍生作品（含商业游戏）时，请保留 `NOTICE` 文件或在文档、第三方开源许可列表、游戏内 Credits / 关于界面中注明以下信息：

```text
本产品使用了 LuauFlow（Copyright 2026 TXH Cat, https://github.com/LuauFlow/LuauFlow），
遵循 Apache License 2.0 开源协议。
LuauFlow 内嵌了 Luau（MIT License, Copyright (c) Roblox Corporation）。
```

---

## 参与贡献

欢迎提交 [Issue](https://github.com/LuauFlow/LuauFlow/issues) 或 [Pull Request](https://github.com/LuauFlow/LuauFlow/pulls)。提交前请确认：

1. 本仓库保持严格引擎无关（C++20、零异常、零 RTTI、不引入任何 UE/Unity/Godot 头文件）。
2. 禁止手改任何 `*.buffer.gen.*` 文件——请修改对应 [`*.buffer.yaml`](./Protocols) 后运行 `python Tools/LuauFlowBufferGen.py --scan Protocols --check`。
3. 确保 `ctest`、`pytest Tools/tests` 与 `dotnet test csharp/LuauFlow.Protocol.Tests` 全部通过。
4. 向本仓库提交的所有贡献默认遵循 Apache License 2.0（第 5 条）。

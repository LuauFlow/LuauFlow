# 01 · 概览

[English](../en/01-Overview.md) · **简体中文** · [目录](../README.md)

[简介](#overview) · [阅读路线](#routes) · [能力](#capabilities) · [场景](#use-cases) · [术语](#glossary)

<a name="overview"></a>

## 1.1 什么是 LuauFlow？

**LuauFlow** 用 Luau 描述行为，由宿主执行动作。例如，守卫脚本发出 `MoveTo`，项目的导航系统负责移动，完成后用动作票据提交结果。行为脚本可以在使用相同协议和动作语义的多个宿主间复用。

每个逻辑步批量收发事件和意图，减少逐实体跨语言调用。项目按以下三层分工。

- **二进制通信协议与通用内核（`LuauFlow`）**：以 `*.buffer.yaml` 单点定义 Luau ↔ C++（及 C#）的强类型线协议，每帧仅一次 `lua_resume` 批量收发事件与意图，并在协议之上提供内置 HFSM、协程调度与异步回执契约；
- **宿主接入层**。[`LuauFlowUEPlugin`](https://github.com/LuauFlow/LuauFlowUEPlugin) 负责 Actor 与 Mass，[LuauFlowUnity](https://github.com/LuauFlow/LuauFlowUnity/tree/v0.2.0) 通过 C# 宿主连接 GameObject 与 Unity Entities。适配器管理生命周期、句柄解析、帧驱动和意图分发。
- **项目执行层**：负责解释高层意图、执行具体动作并返回结果（玩家动作、NPC 寻路、载具控制、技能系统或锁步仿真）。

<a name="routes"></a>

## 1.2 选择阅读路线

| 你的目标 | 推荐顺序 |
|---|---|
| 初次了解框架 | [01 · 概览](01-Overview.md) → [02 · 架构设计](02-Architecture.md) |
| 编写 Luau 行为 | [03 · 快速开始](03-Getting-Started.md) → [04 · Luau 脚本编写](04-Luau-Scripting.md) |
| 接入 UE 项目 | [03 · 快速开始](03-Getting-Started.md) → [04 · Luau 脚本编写](04-Luau-Scripting.md) → [05 · Unreal Engine 接入](05-UE-Integration.md) |
| 接入 Unity 项目 | [04 · Luau 脚本编写](04-Luau-Scripting.md) → [06 · Unity 接入](06-Unity-Integration.md) |
| 嵌入自定义引擎 | [02 · 架构设计](02-Architecture.md) → [03 · 快速开始](03-Getting-Started.md) → [07 · 高级主题](07-Advanced-Topics.md) |
| 多实例与确定性模拟 | [02 · 架构设计](02-Architecture.md) → [07 · 高级主题](07-Advanced-Topics.md) |

<a name="capabilities"></a>

## 1.3 核心能力一览

| 能力领域 | 说明 |
| --- | --- |
| **Luau ↔ C++ 二进制 Buffer 通信协议（`schema: 1`）** | 通过 [`*.buffer.yaml`](../../Protocols) 单点定义跨边界消息，同时支持纯定长 POD 与扩展复合类型（`struct`、`oneof`、有界 `repeated`、严格键升序有界 `map<K, V>` 与 `required` 句柄）；[`LuauFlowBufferGen.py`](../../Tools/LuauFlowBufferGen.py) 自动生成 C++20 头文件、Luau `buffer` 编解码与零 GC / 无 `unsafe` 的 C#（`.NET Standard 2.1` `Span<byte>`）代码，内置自动 `ValidatePayload`、`VisitHandles` 与 64 位 FNV-1a `SchemaHash` 跨端校验 |
| **每帧单次编排步进 + 可选受限同步数值求值** | 双向二进制 Buffer（`Inbound` 宿主→Luau 事件、`Outbound` Luau→宿主意图）每个逻辑帧仅 1 次编排 `lua_resume` 完成整批实体更新（稳态 Luau GC 分配 `< 1 KB/帧`）；非确定性权威 World 可按需启用受限同步数值公式求值（`lua_pcall`），在隔离只读公式线程、AST 白名单与独立安全点预算下执行 |
| **引擎无关 C++20 核心与 C ABI** | `namespace lf` 零异常、零 RTTI、零引擎依赖，同时提供平展 C ABI（[`luauflow/c_api.h`](../../include/luauflow/c_api.h)）供外部 C/C++/Rust/C# 宿主嵌入与同步数值求值 |
| **内置 `--!strict` 行为编排框架** | 提供 [`@luauflow/hfsm`](../../Scripts/LuauFlow/hfsm.luau)（声明式层级状态机）、[`@luauflow/scheduler`](../../Scripts/LuauFlow/scheduler.luau)（对象池化协程、异步动作与预留终态可靠交付）、[`@luauflow/actions`](../../Scripts/LuauFlow/actions.luau)（通用移动封装）、[`@luauflow/presentation`](../../Scripts/LuauFlow/presentation.luau)（可选 16 字节 POD 表现状态镜像） |
| [UE 宿主](05-UE-Integration.md) | 核心、Actor 和 Mass 可配合 GAS、标准 Mass 扩展及 Actor ↔ Mass 桥接。同一实例内重绑保留 EntityId 与黑板，更新 HostEpoch。 |
| [Unity 宿主](06-Unity-Integration.md) | 按需安装 Core、Object 和 Entities。同一 Runtime 的两类宿主共用 VM 和逻辑时钟。 |
| [隔离与扩展](07-Advanced-Topics.md#isolation) | 同一引擎世界可容纳多套独立的 VM、访问策略、预算及恢复流程。 |
| [确定性模拟](07-Advanced-Topics.md#determinism) | 固定步长、AST 校验、53 位定点数学、按实体分配的 `Xoshiro256**` 随机流、帧哈希及回放分歧定位。 |
| 开发工具 | [UE 工具链](05-UE-Integration.md#tools)提供类型导出、DAP 和 VisLog。[Unity 工具链](06-Unity-Integration.md#tools)提供脚本重载、统计、构建与验证。 |

<a name="use-cases"></a>

## 1.4 适用场景

- **通用 C++ ↔ Luau 高性能脚本通信层**：替代传统逐属性反射/FFI 绑定，用强类型二进制 Buffer 协议批量交换高频玩法事件与命令。
- **跨单位行为与状态控制（玩家 / NPC / 载具 / 机关 / 技能）**：利用 HFSM + 协程线性编写玩家攀爬/翻越、NPC 巡逻/追击、载具状态机、技能连段与场景交互，并在 PIE 中热重载实时调优。
- **大规模人群 / 城市交通 / 战场单位（2,000+ 实体）**：驱动数千 ECS 单位，并支持按 LOD 升降级切换表现载体（例如在 UE 中配合 `LuauFlowMass` 驱动远景集群，近景按需经 `LuauFlowMassActorBridge` 升级为高模 Actor）。
- **联机服务端权威逻辑**：仅在 Dedicated Server 运行 Luau VM（`LuauFlowEditor` 严格隔离不进入 Server Target），通过可选 16 字节 `SyncedState` 高效同步表现状态。
- **RTS / 锁步对战 / 跨引擎无头仿真**：启用 `CoreDeterministic` 模式与 `CoreDeterminism` 协议，实现跨平台逐比特一致的行为仿真与录像分叉定位；或直接通过 CMake 链接 `LuauFlow` 核心，零引擎依赖运行。

---

<a name="glossary"></a>

## 1.5 核心术语速查

| 术语 | 含义 |
| --- | --- |
| **Core（通用核心）** | `LuauFlow/` 下的引擎无关 C++20 内核、C ABI、内置 Luau 框架与协议工具链 |
| **Host** | 绑定实体的宿主，如 Actor、Mass Entity、GameObject 或 Unity Entity。 |
| **RuntimeKey / RuntimeId** | 前者选择逻辑实例，后者识别本次运行世代。键 0 表示默认实例。 |
| **Handle / EntityId** | 64 位句柄的低 48 位在同一 Runtime 内标识实体。跨实例保存引用时同时记录 RuntimeId。 |
| **Inbound / Outbound** | 宿主批量写入事件，Luau 消费事件并发出意图。 |
| **Step / StepDriver** | 一个 Runtime 由一个驱动者按自己的逻辑帧序推进。 |
| **ActionToken & HostEpoch** | 异步动作单调递增令牌与宿主重绑纪元号，用于彻底拦截过期/滞留的幽灵完成事件 |
| **ActionTicket（不可变凭据）** | 派发异步意图时签发的 `FLuauFlowActionTicket(RuntimeId, Handle, Token, StartEpoch)`，宿主/执行器完成动作时必须凭此票据提交 `SubmitActionDone` |
| **Executor（执行器）** | 绑定到实体的项目侧意图解释器（`ILuauFlowActorIntentExecutor` / `ILuauFlowMassIntentExecutor` / `ILuauFlowVirtualIntentExecutor`），声明自己支持的消息 ID 并实际执行动作 |
| **ScriptBinding（Virtual 绑定）** | `LuauFlowRuntime` 提供的 `ULuauFlowScriptBinding`，使 `UWorldSubsystem`、`UAbilityTask_RunLuauScript` 等非 Actor UObject 宿主共用一套 `Virtual` 实体生命周期与意图分发 |
| **Numeric Formula（同步数值公式）** | 纯 Luau 数值函数（`return function(...): number`），仅在非确定性权威 World 的 `{Idle, Dispatching}` 窗口内，于隔离只读线程经受限 `lua_pcall` 同步求值 |
| **SchemaHash** | 协议结构的 64 位 FNV-1a 指纹，确保 C++、Luau、C# 三端编译产物布局严格一致 |

---

[目录](../README.md) · [下一章 · 架构设计](02-Architecture.md)

# 01 · 概览

[English](../en/01-Overview.md) | **简体中文** | [返回目录](../README.md)

---

## 1. 什么是 LuauFlow？

**LuauFlow** 是一套**基于二进制 Buffer 协议的跨引擎 Luau 行为驱动与脚本集成内核**，由 **100% 引擎无关的 C++20 通用内核（[`LuauFlow`](../../README.zh-CN.md)）** 与 **面向 Unreal Engine 5.8+ 的模块化插件套件（[`LuauFlowUEPlugin`](https://github.com/LuauFlow/LuauFlowUEPlugin)）** 组成。插件也以兼容 UE 5.4–5.7 为目标。

传统脚本与 C++ 引擎的集成方案常常面临两类痛点：
1. **跨语言通信风暴**：每个实体每帧多次跨 C++/脚本边界读写属性或触发回调，在大规模单位场景下（如数百 Actor 或数千 ECS 实体）迅速遇到 FFI、反射与 GC 瓶颈。
2. **脚本与宿主强耦合**：脚本直接调用具体引擎 API（如某个移动组件、动画蓝图或特定网络框架），导致逻辑无法在玩家角色、NPC、载具、ECS 集群（如 UE Mass、Unity DOTS、自研 ECS）之间复用，更无法移植到无头服务端或确定性锁步环境。

LuauFlow 以**双向二进制 Buffer 通信协议**为核心底座，并通过**三层职责解耦**解决上述问题：

- **二进制通信协议与通用内核（`LuauFlow`）**：以 `*.buffer.yaml` 单点定义 Luau ↔ C++（及 C#）的强类型线协议，每帧仅一次 `lua_resume` 批量收发事件与意图，并在协议之上提供内置 HFSM、协程调度与异步回执契约；
- **宿主接入层**。[`LuauFlowUEPlugin`](https://github.com/LuauFlow/LuauFlowUEPlugin) 负责 Actor 与 Mass，[LuauFlowUnity](https://github.com/LuauFlow/LuauFlowUnity/tree/v0.2.0) 通过 C# 宿主连接 GameObject 与 Unity Entities。适配器管理生命周期、句柄解析、帧驱动和意图分发。
- **项目执行层**：负责解释高层意图、执行具体动作并返回结果（玩家动作、NPC 寻路、载具控制、技能系统或锁步仿真）。

同一份 Luau 脚本无需修改即可控制不同类型、不同表现载体的单位行为。

---

## 2. 核心能力一览

| 能力领域 | 说明 |
| --- | --- |
| **Luau ↔ C++ 二进制 Buffer 通信协议（`schema: 1`）** | 通过 [`*.buffer.yaml`](../../Protocols) 单点定义跨边界消息，同时支持纯定长 POD 与扩展复合类型（`struct`、`oneof`、有界 `repeated`、严格键升序有界 `map<K, V>` 与 `required` 句柄）；[`LuauFlowBufferGen.py`](../../Tools/LuauFlowBufferGen.py) 自动生成 C++20 头文件、Luau `buffer` 编解码与零 GC / 无 `unsafe` 的 C#（`.NET Standard 2.1` `Span<byte>`）代码，内置自动 `ValidatePayload`、`VisitHandles` 与 64 位 FNV-1a `SchemaHash` 跨端校验 |
| **每帧单次编排步进 + 可选受限同步数值求值** | 双向二进制 Buffer（`Inbound` 宿主→Luau 事件、`Outbound` Luau→宿主意图）每个逻辑帧仅 1 次编排 `lua_resume` 完成整批实体更新（稳态 Luau GC 分配 `< 1 KB/帧`）；非确定性权威 World 可按需启用受限同步数值公式求值（`lua_pcall`），在隔离只读公式线程、AST 白名单与独立安全点预算下执行 |
| **引擎无关 C++20 核心与 C ABI** | `namespace lf` 零异常、零 RTTI、零引擎依赖，同时提供平展 C ABI（[`luauflow/c_api.h`](../../include/luauflow/c_api.h)）供外部 C/C++/Rust/C# 宿主嵌入与同步数值求值 |
| [07 · Unity 接入](./07-Unity-Integration.md) | Core、Object、Entities 三包按需安装。两类宿主共用一个 VM、帧驱动和动作契约。 |
| [08 · Runtime 隔离与扩展](./08-Runtime-Isolation-and-Extensibility.md) | 多实例、模块访问、授权、资源配额和故障恢复 |
| **内置 `--!strict` 行为编排框架** | 提供 [`@luauflow/hfsm`](../../Scripts/LuauFlow/hfsm.luau)（声明式层级状态机）、[`@luauflow/scheduler`](../../Scripts/LuauFlow/scheduler.luau)（对象池化协程、异步动作与预留终态可靠交付）、[`@luauflow/actions`](../../Scripts/LuauFlow/actions.luau)（通用移动封装）、[`@luauflow/presentation`](../../Scripts/LuauFlow/presentation.luau)（可选 16 字节 POD 表现状态镜像） |
| **模块化 UE 5.8+ 插件套件** | 必选 [`LuauFlowCore`](https://github.com/LuauFlow/LuauFlowUEPlugin/tree/main/LuauFlowCore)（含供 `UWorldSubsystem` / `UGameplayAbility` 共用的 Virtual `ULuauFlowScriptBinding`）+ 按需宿主插件 [`LuauFlowActor`](https://github.com/LuauFlow/LuauFlowUEPlugin/tree/main/LuauFlowActor) / [`LuauFlowMass`](https://github.com/LuauFlow/LuauFlowUEPlugin/tree/main/LuauFlowMass) + 默认关闭的可选扩展 [`LuauFlowActorGAS`](https://github.com/LuauFlow/LuauFlowUEPlugin/tree/main/LuauFlowActorGAS)（`UAbilityTask_RunLuauScript`、`ApplyEffectToTarget`、`ULuauFlowGameplayEffectExecutionCalculation`）、[`LuauFlowMassStandard`](https://github.com/LuauFlow/LuauFlowUEPlugin/tree/main/LuauFlowMassStandard)、[`LuauFlowMassActorBridge`](https://github.com/LuauFlow/LuauFlowUEPlugin/tree/main/LuauFlowMassActorBridge) |
| **无损 Object ↔ ECS 重绑** | 在保持 48 位 `EntityId` 与黑板状态不变的前提下，将实体在 Object 与 ECS 宿主之间动态切换（例如 UE 中的 Actor ↔ Mass），自动递增 `HostEpoch` 并过滤旧宿主滞留回执 |
| **联机与跨平台逐比特确定性** | 支持三大正交联机维度配置；内置可选确定性模式（AST 静态护栏、53 位定点数学、每实体 Xoshiro256\*\* PRNG、逐帧 Hash 环、录像回放与分叉转储），Win64 MSVC 与 Linux GCC 连续 10,000 帧逐比特一致 |
| **完整编辑器工具链** | 依赖图原子热重载（保留黑板、语法错回滚）、Unreal Visual Logger 行为回放、`luau-lsp` 类型导出、VSCode TCP DAP 断点调试、`.luauc` 纯字节码独立打包 |

---

## 3. 适用场景

- **通用 C++ ↔ Luau 高性能脚本通信层**：替代传统逐属性反射/FFI 绑定，用强类型二进制 Buffer 协议批量交换高频玩法事件与命令。
- **跨单位行为与状态控制（玩家 / NPC / 载具 / 机关 / 技能）**：利用 HFSM + 协程线性编写玩家攀爬/翻越、NPC 巡逻/追击、载具状态机、技能连段与场景交互，并在 PIE 中热重载实时调优。
- **大规模人群 / 城市交通 / 战场单位（2,000+ 实体）**：驱动数千 ECS 单位，并支持按 LOD 升降级切换表现载体（例如在 UE 中配合 `LuauFlowMass` 驱动远景集群，近景按需经 `LuauFlowMassActorBridge` 升级为高模 Actor）。
- **联机服务端权威逻辑**：仅在 Dedicated Server 运行 Luau VM（`LuauFlowEditor` 严格隔离不进入 Server Target），通过可选 16 字节 `SyncedState` 高效同步表现状态。
- **RTS / 锁步对战 / 跨引擎无头仿真**：启用 `CoreDeterministic` 模式与 `CoreDeterminism` 协议，实现跨平台逐比特一致的行为仿真与录像分叉定位；或直接通过 CMake 链接 `LuauFlow` 核心，零引擎依赖运行。

---

## 4. 核心术语速查

| 术语 | 含义 |
| --- | --- |
| **Core（通用核心）** | `LuauFlow/` 下的引擎无关 C++20 内核、C ABI、内置 Luau 框架与协议工具链 |
| **Host（宿主）** | 承载实体的引擎侧载体，如 UE Actor、UE Mass Entity 或自定义仿真对象 |
| **Handle / EntityId** | 64 位实体句柄：高 8 位为 `HostType`（Object / ECS / Virtual / Custom，在 UE 中对应 Actor / Mass / Virtual / Custom），中间 8 位为保留/标志位，低 48 位为跨宿主重绑保持不变的逻辑身份 `EntityId` |
| **Inbound / Outbound** | `Inbound` = 宿主写入、Luau 消费的事件流；`Outbound` = Luau 写入、宿主执行的意图流 |
| **Step / StepDriver** | 每个逻辑帧一次的推进调用；每个 Runtime 启动前仅绑定一个独占 `StepDriver`（`DefaultWorldTick`、`MassPhase` 或 `ExternalLogicFrame`） |
| **ActionToken & HostEpoch** | 异步动作单调递增令牌与宿主重绑纪元号，用于彻底拦截过期/滞留的幽灵完成事件 |
| **ActionTicket（不可变凭据）** | 派发异步意图时签发的 `FLuauFlowActionTicket(RuntimeId, Handle, Token, StartEpoch)`，宿主/执行器完成动作时必须凭此票据提交 `SubmitActionDone` |
| **Executor（执行器）** | 绑定到实体的项目侧意图解释器（`ILuauFlowActorIntentExecutor` / `ILuauFlowMassIntentExecutor` / `ILuauFlowVirtualIntentExecutor`），声明自己支持的消息 ID 并实际执行动作 |
| **ScriptBinding（Virtual 绑定）** | `LuauFlowRuntime` 提供的 `ULuauFlowScriptBinding`，使 `UWorldSubsystem`、`UAbilityTask_RunLuauScript` 等非 Actor UObject 宿主共用一套 `Virtual` 实体生命周期与意图分发 |
| **Numeric Formula（同步数值公式）** | 纯 Luau 数值函数（`return function(...): number`），仅在非确定性权威 World 的 `{Idle, Dispatching}` 窗口内，于隔离只读线程经受限 `lua_pcall` 同步求值 |
| **SchemaHash** | 协议结构的 64 位 FNV-1a 指纹，确保 C++、Luau、C# 三端编译产物布局严格一致 |

---

下一章：[02 · 架构设计](./02-Architecture.md)

# 02 · 架构设计

[English](../en/02-Architecture.md) · **简体中文** · [目录](../README.md)

[职责](#layers) · [模块](#modules) · [单帧流程](#step) · [句柄与票据](#handles) · [线程与驱动](#threading)

<a name="layers"></a>

## 2.1 三层职责边界

| 层级 | 负责的工作 | 典型接口 |
|---|---|---|
| 项目 | 编写 Luau 状态机，解释意图，调用导航、动画、技能或仿真系统，提交终态 | 行为脚本、项目协议、动作执行器 |
| 宿主 | 绑定实体，驱动逻辑帧，解析句柄并按实体路由意图 | [UE Actor / Mass / Virtual](05-UE-Integration.md)、[Unity Object / Entities](06-Unity-Integration.md) |
| 通用核心 | 每个实例维护 VM、模块缓存、名称表、协议、动作票据、调度器与确定性状态 | [C++ Runtime](../../include/luauflow/runtime.hpp)、[C ABI](../../include/luauflow/c_api.h)、[内置脚本](../../Scripts/LuauFlow) |

同一个引擎世界可以承载多个 Runtime。各实例拥有独立逻辑帧号、脚本根、策略和资源预算。宿主注册表按 `RuntimeKey` 查找实例，默认键为 0，显式查找失败时不回退。每个具体宿主对象或 ECS 实体同时只能绑定一个 Runtime。

**关键解耦原则**：
- **坐标系与单位无关**：通用核心与内置 Luau 脚本不假设 Z-up/Y-up 或 cm/m，`vec3` 原样透传宿主数值。
- **意图与执行分离**：消息 ID 回答“**这是什么意图**”，实体绑定执行器回答“**这个实体由谁、如何执行该意图**”。
- **单向数据流**：宿主禁止主动拉取 Luau 黑板；如需要同步表现状态，通过可选 `CorePresentation` 协议在 Dirty 时单向推送 16 字节 `SyncedState`。

---

<a name="modules"></a>

## 2.2 模块与插件依赖关系

### 通用核心（`LuauFlow/`）

- **[`LuauFlowCore`](../../CMakeLists.txt)（C++20 静态/动态库）**：仅依赖 C++20 标准库与 Luau 0.750 静态库（`Luau.Common`、`Luau.Ast`、`Luau.Bytecode`、`Luau.Compiler`、`Luau.CodeGen`、`Luau.VM` + 异常隔离桥接 `LuauFlowThirdPartyBridge`）。核心自身**零异常、零 RTTI**，VM 启用 `LUA_USE_LONGJMP=1`，且所有可能分配内存或抛错的 Luau 调用均运行在受保护的 Trampoline 之内。
- **托管宿主**。[`LuauFlow.Protocol`](../../csharp/LuauFlow.Protocol) 读写线协议。[`LuauFlow.Runtime`](../../csharp/LuauFlow.Runtime) 经 P/Invoke 封装 ABI 1，管理回调句柄、协议握手和 Step 借用窗口。[`LuauFlow.Object`](../../csharp/LuauFlow.Object) 和 [`LuauFlow.ECS`](../../csharp/LuauFlow.ECS) 各自依赖 Runtime。四个程序集均采用 .NET Standard 2.1 和 C# 9。
- **Unity 适配层**。只有 [`com.luauflow.entities`](https://github.com/LuauFlow/LuauFlowUnity/tree/v0.2.0/Packages/com.luauflow.entities) 依赖 Unity Entities。混合世界由 Entities 固定步组驱动共享 Runtime，GameObject 执行器和 ECS 批执行器使用相同的意图契约。参见[06 · Unity 接入](./06-Unity-Integration.md)。

### Unreal Engine 插件物理拆分

[UE 插件套件](https://github.com/LuauFlow/LuauFlowUEPlugin)采用**1 个必选核心 + 2 个按需宿主插件 + 3 个独立可选扩展插件**（扩展插件默认 `EnabledByDefault: false`，不勾选则完全不参与 UBT 编译）：

```text
LuauFlowCore (必选底座 — 严禁依赖 AIModule / GAS / Mass*)
 ├── LuauThirdParty   (External: 预编译 Luau 静态库 + 异常隔离适配层)
 ├── LuauFlowNative   (Runtime: 直接编译 LuauFlow/src，零 UE 头文件)
 ├── LuauFlowRuntime  (Runtime: ULuauFlowSubsystem、StepDriver、QueryContext、ULuauFlowScriptBinding、组合 Virtual 路由器、同步数值公式转发、ILuauFlowMigrationTarget)
 └── LuauFlowEditor   (Editor Only: 热重载、VisLog、类型导出、DAP；绝不进入 Server/Game Target)

LuauFlowActor (按需启用 — 最小 Object 宿主接入，不依赖 Mass / GAS)
 └── 依赖: LuauFlowRuntime

LuauFlowActorGAS (独立可选扩展, EnabledByDefault: false)
 └── 依赖: GameplayAbilities, GameplayTags, GameplayTasks, LuauFlowActor, LuauFlowRuntime
     (ULuauFlowGASBridge、UAbilityTask_RunLuauScript、ApplyEffectToTarget、ULuauFlowGameplayEffectExecutionCalculation)

LuauFlowMass (按需启用 — 最小 ECS 宿主接入，不依赖 LuauFlowActor / MassMovement / VAT / Bubble)
 └── 依赖: MassEntity, MassCommon, MassSignals, MassSpawner, LuauFlowRuntime

LuauFlowMassStandard (独立可选扩展, EnabledByDefault: false)
 └── 依赖: MassLOD, MassMovement, MassNavigation, MassRepresentation, MassReplication, LuauFlowMass, LuauFlowRuntime

LuauFlowMassActorBridge (独立可选扩展, EnabledByDefault: false — 不链接 LuauFlowActor!)
 └── 依赖: MassActors, MassRepresentation, LuauFlowMass, LuauFlowRuntime
     (通过 LuauFlowRuntime 的 UINTERFACE ILuauFlowMigrationTarget 与 Actor 交互)
```

---

<a name="step"></a>

## 2.3 单帧执行流程（Single-Step Frame Flow）

每个运行中的实例在一个逻辑步内只恢复一次编排协程。

1. 宿主在 Owner 线程排空回执，收集创建、销毁、重绑和业务事件。驱动者校验凭据与帧序，`BeginStep` 封存 Inbound。
2. `lua_resume` 唤醒 Luau。框架用 Token 和 HostEpoch 检查终态，分发 HFSM 事件、恢复等待中的协程，并将意图和选用的 Dirty 表现快照写入 Outbound。
3. Core 校验协议与实体引用，执行[意图授权](07-Advanced-Topics.md#intents)。只有合法的宿主异步动作才取得完成票据。确定性模拟由指定完成权所有者推进。
4. 宿主按 HostType、实体及消息 ID 分发。缺失执行器或受理失败时，由完成权所有者报告一次 `Failed`。执行中产生的回执与新事件进入下一帧队列。
5. 每次成功的 `BeginStep` 都要配对 `EndStep`。借用窗口关闭后，仅保留已复制的动作参数与票据。

<a name="handles"></a>

## 2.4 句柄、纪元与完成权模型

### 64 位句柄编码

`FLuauFlowHandle` / `lf::Handle` 为 8 字节值类型：
- **高 8 位（Bit 56–63）**：`HostType`（`0 = Invalid`、`1 = Object`［UE 中为 Actor］、`2 = ECS`［UE 中为 Mass］、`3 = Virtual`、`128+ = Custom`）。
- **低 48 位**。EntityId 包含槽位与世代，在所属 Runtime 内解析。同一实例重绑保留 EntityId 并更新 HostType 和 HostEpoch。不同实例可产生相同的句柄值，跨实例索引要携带 [RuntimeId](07-Advanced-Topics.md#identity)。
- Outbound 中所有实体引用均通过低 48 位经 `HandleRegistry::ResolveById()` 解析，不直接信任历史高位。

### 不可变动作凭据与幽灵事件拦截

每个异步动作（由协议 YAML 的 `async_token_field` 标记）具备三重防线：
1. **单调递增 `ActionToken`**（跳过 0）：状态退出时调度器自动发出 `CancelAction` 并立即废止旧 Token。
2. **递增 `HostEpoch`**：每次宿主重绑递增；旧宿主滞留的回执因 Epoch 过期被静默丢弃。
3. **不可变 `FLuauFlowActionTicket(RuntimeId, Handle, Token, StartEpoch)`**：执行器异步完成时必须凭派发时的票据调用 `SubmitActionDone`，彻底杜绝对象池复用 Actor 后误唤醒新实体。

---

<a name="threading"></a>

## 2.5 线程模型与唯一帧驱动者

- **单线程 VM 与受限同步数值求值**：Luau VM 严格限定在主线程 / UE GameThread 访问。行为编排始终坚持每逻辑帧仅 1 次 `lua_resume`；在非确定性权威 World 显式开启 `EnableNumericEval` 后，允许在 `{FramePhase::Idle, FramePhase::Dispatching}` 窗口内（含派发 `ApplyEffectToTarget` 同步触发 GAS `ExecutionCalculation` 的路径）经受限 `lua_pcall` 调用预注册的纯数值公式。公式运行于彻底隔离的只读公式线程（无主 `_G` 回退、AST 白名单校验、解释执行、拒绝重入与求值期 `CollectGarbage()`），并使用与主 `WatchdogMs` 解耦的独立安全点预算。
- **Mass 并发安全**：Mass 后台并行处理器（Worker Thread）严禁直接接触 Luau VM；外部事件先写入线程安全的 `InboundStaging` 缓冲，在主线程合并入 `Inbound`；`Outbound` 分发阶段严格受限在 GameThread 并在已冻结的 `FLuauFlowMassAccessRegistry` 权限范围内操作 Fragment。
- **唯一驱动者**。同一实例的 Object 与 ECS 共用时钟。UE 通过 `StepDriverMode` 选择 `DefaultWorldTick`、`MassPhase` 或 `ExternalLogicFrame`。Unity 选择 `EnginePlayerLoop`、`EcsSystemGroup` 或 `ExternalLogicFrame`。每个实例独立认领驱动凭据。
- **串行与隔离**。同一驱动阶段按 RuntimeKey 顺序推进。Worker 只暂存候选回执，Owner 线程校验后提交。禁止从 Step 或反向回调递归推进其他实例。跨实例通信由项目复制必要值，等接收方的下一合法帧边界再投递。详见[实例边界](07-Advanced-Topics.md#isolation)。

---

[上一章 · 概览](01-Overview.md) · [目录](../README.md) · [下一章 · 快速开始](03-Getting-Started.md)

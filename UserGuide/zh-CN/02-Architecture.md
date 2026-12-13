# 02 · 架构设计

[English](../en/02-Architecture.md) | **简体中文** | [返回目录](../README.md)

---

## 1. 三层职责边界

LuauFlow 严格遵守以下三层架构契约：

```text
+-----------------------------------------------------------------------+
|  Layer 3 · 项目层（游戏 / 模拟业务）                                    |
|  - 编写业务 Luau 脚本（HFSM 状态机与行为编排）                          |
|  - 定义自定义项目协议（0x8000..0xFFFF）                                |
|  - 实现实体绑定执行器（寻路、载具、攀爬、技能、LOD 迁移策略）            |
+-----------------------------------+-----------------------------------+
                                    | 意图分发 / SubmitActionDone(Ticket)
+-----------------------------------v-----------------------------------+
|  Layer 2 · 宿主接入层（UE 插件套件 / 自定义宿主）                       |
|  - LuauFlowCore: 薄桥接、StepDriver 凭据、查询上下文、Editor 工具链     |
|  - LuauFlowActor / LuauFlowMass: 生命周期绑定、句柄解析、一级路由       |
|  - 可选扩展: LuauFlowActorGAS / LuauFlowMassStandard / Bridge           |
+-----------------------------------v-----------------------------------+
                                    | Inbound / Outbound 双向二进制 Buffer
+-----------------------------------v-----------------------------------+
|  Layer 1 · LuauFlow 通用核心（LuauFlow/，100% 引擎无关）                |
|  - C++20 内核 (lf::Runtime, HandleRegistry, SchemaRegistry, Debugger)  |
|  - 薄 C ABI (luauflow/c_api.h) & 确定性子系统 (AST/定点/PRNG/Replay)    |
|  - 内置 Luau 框架 (@luauflow/hfsm, scheduler, actions, presentation)   |
+-----------------------------------------------------------------------+
```

**关键解耦原则**：
- **坐标系与单位无关**：通用核心与内置 Luau 脚本不假设 Z-up/Y-up 或 cm/m，`vec3` 原样透传宿主数值。
- **意图与执行分离**：消息 ID 回答“**这是什么意图**”，实体绑定执行器回答“**这个实体由谁、如何执行该意图**”。
- **单向数据流**：宿主禁止主动拉取 Luau 黑板；如需要同步表现状态，通过可选 `CorePresentation` 协议在 Dirty 时单向推送 16 字节 `SyncedState`。

---

## 2. 模块与插件依赖关系

### 2.1 通用核心（`LuauFlow/`）

- **[`LuauFlowCore`](../../CMakeLists.txt)（C++20 静态/动态库）**：仅依赖 C++20 标准库与 Luau 0.748 静态库（`Luau.Common`、`Luau.Ast`、`Luau.Bytecode`、`Luau.Compiler`、`Luau.CodeGen`、`Luau.VM` + 异常隔离桥接 `LuauFlowThirdPartyBridge`）。核心自身**零异常、零 RTTI**，VM 启用 `LUA_USE_LONGJMP=1`，且所有可能分配内存或抛错的 Luau 调用均运行在受保护的 Trampoline 之内。
- **托管宿主**。[`LuauFlow.Protocol`](../../csharp/LuauFlow.Protocol) 读写线协议。[`LuauFlow.Runtime`](../../csharp/LuauFlow.Runtime) 经 P/Invoke 封装 ABI 1，管理回调句柄、协议握手和 Step 借用窗口。[`LuauFlow.Object`](../../csharp/LuauFlow.Object) 和 [`LuauFlow.ECS`](../../csharp/LuauFlow.ECS) 各自依赖 Runtime。四个程序集均采用 .NET Standard 2.1 和 C# 9。
- **Unity 适配层**。只有 [`com.luauflow.entities`](https://github.com/LuauFlow/LuauFlowUnity/tree/v0.1.0/Packages/com.luauflow.entities) 依赖 Unity Entities。混合世界由 Entities 固定步组驱动共享 Runtime，GameObject 执行器和 ECS 批执行器使用相同的意图契约。参见[07 · Unity 接入](./07-Unity-Integration.md)。

### 2.2 Unreal Engine 插件物理拆分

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

## 3. 单帧执行流程（Single-Step Frame Flow）

每个逻辑帧内，Luau VM 仅被唤醒一次：

```text
1. [逻辑帧开始前] 宿主各子系统写入 Inbound（实体创建/销毁、业务事件、ActionDone 回执、Rebind）
       │  ※ 步进期间新产生的事件自动写入“下一帧队列”，绝不被当帧清空
       ▼
2. [StepDriver 驱动] 调用 Runtime::BeginStep(dt, frameIndex) / StepFrame
       │  - 封帧当帧 Inbound，校验唯一 StepDriver 凭据与非重入
       │  - 单次 lua_resume 唤醒 Luau Step 协程
       ▼
3. [Luau 内部批量执行]
       │  - 消费 Inbound：处理 Spawn/Despawn/Rebind、HFSM 事件分发、校验 (Token, HostEpoch) 唤醒协程
       │  - 执行定时器和挂起恢复，产出 Outbound 意图命令（MoveTo / PlayAction / CancelAction / 自定义意图）
       │  - 刷新可选表现镜像 Dirty 列表（SetSyncedState）
       │  - 帧尾 coroutine.yield 交还控制权，记录可选帧 Hash
       ▼
4. [宿主分发 Outbound]
       │  - 一级路由按 HostType / 协议段分发至 Actor/Mass/自定义 Dispatcher
       │  - 解析低 48 位 EntityId → 找到实体缓存的 Executor
       │  - 异步意图由 Runtime 签发不可变 FLuauFlowActionTicket 交给 Executor
       │  - 受理失败（缺执行器 / !SupportsIntent / 队列满）统一回写一次 ActionDone(Failed)
       ▼
5. [逻辑帧收尾] Runtime::EndStep() 释放只读 Outbound 借用窗口，触发调试/VisLog 观测回调
```

---

## 4. 句柄、纪元与完成权模型

### 4.1 64 位句柄编码

`FLuauFlowHandle` / `lf::Handle` 为 8 字节值类型：
- **高 8 位（Bit 56–63）**：`HostType`（`0 = Invalid`、`1 = Object`［UE 中为 Actor］、`2 = ECS`［UE 中为 Mass］、`3 = Virtual`、`128+ = Custom`）。
- **低 48 位（Bit 0–47）**：全局唯一、单调分配的 `EntityId`。实体在 ECS 与 Object 宿主间重绑时（如 UE 的 Mass ↔ Actor），低 48 位保持不变，仅高 8 位与 `HostEpoch` 更新。
- Outbound 中所有实体引用均通过低 48 位经 `HandleRegistry::ResolveById()` 解析，不直接信任历史高位。

### 4.2 不可变动作凭据与幽灵事件拦截

每个异步动作（由协议 YAML 的 `async_token_field` 标记）具备三重防线：
1. **单调递增 `ActionToken`**（跳过 0）：状态退出时调度器自动发出 `CancelAction` 并立即废止旧 Token。
2. **递增 `HostEpoch`**：每次宿主重绑递增；旧宿主滞留的回执因 Epoch 过期被静默丢弃。
3. **不可变 `FLuauFlowActionTicket(RuntimeId, Handle, Token, StartEpoch)`**：执行器异步完成时必须凭派发时的票据调用 `SubmitActionDone`，彻底杜绝对象池复用 Actor 后误唤醒新实体。

---

## 5. 线程模型与唯一帧驱动者

- **单线程 VM 与受限同步数值求值**：Luau VM 严格限定在主线程 / UE GameThread 访问。行为编排始终坚持每逻辑帧仅 1 次 `lua_resume`；在非确定性权威 World 显式开启 `EnableNumericEval` 后，允许在 `{FramePhase::Idle, FramePhase::Dispatching}` 窗口内（含派发 `ApplyEffectToTarget` 同步触发 GAS `ExecutionCalculation` 的路径）经受限 `lua_pcall` 调用预注册的纯数值公式。公式运行于彻底隔离的只读公式线程（无主 `_G` 回退、AST 白名单校验、解释执行、拒绝重入与求值期 `CollectGarbage()`），并使用与主 `WatchdogMs` 解耦的独立安全点预算。
- **Mass 并发安全**：Mass 后台并行处理器（Worker Thread）严禁直接接触 Luau VM；外部事件先写入线程安全的 `InboundStaging` 缓冲，在主线程合并入 `Inbound`；`Outbound` 分发阶段严格受限在 GameThread 并在已冻结的 `FLuauFlowMassAccessRegistry` 权限范围内操作 Fragment。
- **唯一逻辑帧驱动者（StepDriver）**：每个 `ULuauFlowSubsystem` 实例在启动前由配置指定**唯一**的帧驱动者（`DefaultWorldTick`、`MassPhase` 或 `ExternalLogicFrame`），并获得独占的移动语义凭据 `FLuauFlowStepDriverToken`。加载 `LuauFlowMass` 等插件不会自动篡改已有 World 的驱动模式。

---

上一章：[01 · 概览](./01-Overview.md) | 下一章：[03 · 快速开始](./03-Getting-Started.md)

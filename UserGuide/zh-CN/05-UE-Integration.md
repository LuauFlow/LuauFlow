# 05 · Unreal Engine 接入

[English](../en/05-UE-Integration.md) | **简体中文** | [返回目录](../README.md)

---

GameObject 和 Unity Entities 的接入见[07 · Unity 接入](./07-Unity-Integration.md)。UE Actor 与 Mass 共享动作契约。UE 复制、GAS 和宿主迁移属于 UE 专用能力。

## 1. 插件组合选型

根据项目技术栈按需启用 [UE 插件](https://github.com/LuauFlow/LuauFlowUEPlugin)（3 个可选扩展插件默认 `EnabledByDefault: false`，未启用时完全不编入工程）：

| 场景 | 必选插件 | 按需启用的插件 |
| --- | --- | --- |
| 纯 Actor NPC / 载具 AI | [`LuauFlowCore`][LuauFlowCore] | [`LuauFlowActor`][LuauFlowActor] |
| Actor + Gameplay Ability System (GAS) | [`LuauFlowCore`][LuauFlowCore] | [`LuauFlowActor`][LuauFlowActor], [`LuauFlowActorGAS`][LuauFlowActorGAS] |
| 自定义 ECS / 锁步 Mass 仿真 | [`LuauFlowCore`][LuauFlowCore] | [`LuauFlowMass`][LuauFlowMass] |
| 标准 UE Mass 人群（自带移动/VAT/Bubble） | [`LuauFlowCore`][LuauFlowCore] | [`LuauFlowMass`][LuauFlowMass], [`LuauFlowMassStandard`][LuauFlowMassStandard] |
| 大规模 Mass 远景 ↔ 高模 Actor 近景动态切换 | [`LuauFlowCore`][LuauFlowCore] | [`LuauFlowActor`][LuauFlowActor], [`LuauFlowMass`][LuauFlowMass], [`LuauFlowMassActorBridge`][LuauFlowMassActorBridge]（可选 [`LuauFlowMassStandard`][LuauFlowMassStandard]） |

---

## 2. `LuauFlowCore`：核心子系统与配置

### 2.1 `ULuauFlowSubsystem`（WorldSubsystem）

`ULuauFlowSubsystem` 负责管理当前 `UWorld` 内的 `lf::Runtime` 生命周期：
- **唯一帧驱动者（`StepDriver`）**：通过 `FLuauFlowWorldConfig::StepDriver` 选择 `DefaultWorldTick`、`MassPhase` 或 `ExternalLogicFrame`。若是自定义驱动模式，外部驱动者启动前申请独占的 `FLuauFlowStepDriverToken`，每帧凭票据调用 `StepFrame`。
- **统一完成权入口**：所有异步意图完成后（无论是 Actor、Mass 还是自定义系统），必须在 GameThread 凭派发时收到的不可变凭据调用：
  ```cpp
  Subsystem->SubmitActionDone(Ticket, static_cast<uint8>(lf::gen::Core::ActionResult::Succeeded));
  ```
- **只读查询注入（`ILuauFlowQueryProvider`）**：通过 `RegisterQueryProvider` 向 Luau `LF.query.*` 暴露只读世界查询（如距离探测、阵营判断、地形射线）；所有查询严禁修改世界状态。
- **可选 `ULuauFlowActionCatalog`**：如果启用了 `CorePresentation` 协议，在配置中指定共享的 `ActionCatalog` 资产，使 Actor 与 Mass 共享同一套 `NameId → uint8 ActionId` 映射。
- **共享 Virtual 脚本绑定（`ULuauFlowScriptBinding` 与 `ILuauFlowVirtualIntentExecutor`）**：非 Actor 的 UObject 宿主（如项目 `UWorldSubsystem` 遭遇/波次控制器或 `UAbilityTask_RunLuauScript`）均可持有 `ULuauFlowScriptBinding`，配置 `ScriptModule` 与 `Executor` 后调用 `Start(World)`、`PostSignal(...)` / `PostMessage(...)` 与 `Stop()`。`ULuauFlowSubsystem` 内部维护组合式 `Virtual` 路由器按句柄分发意图（与自定义 `Virtual` dispatcher 和平共存），并广播 `OnRuntimeUnavailableDelegate`（`BootFailed` / `Faulted` / `Reset` / `WorldTeardown`），便于宿主清理旧句柄并调用 `ResetForRebind()` 重绑。
- **可选同步数值公式转发**：在 `FLuauFlowWorldConfig` 中开启 `bEnableNumericFormulaEval`（与 `bDeterministicExecution` 互斥）并配置 `NumericFormulaSafepointBudget`，在 Boot 阶段注册公式模块后，可在 `{Idle, Dispatching}` 窗口内调用 `ULuauFlowSubsystem::EvaluateNumericFormula(...)`（内置 `STAT_LuauFlow_NumericEval` 统计）。

### 2.2 `LuauFlowUEConvert.h`

通用核心生成的 `*.buffer.gen.hpp` 使用引擎无关的 `lf::Vec3` 等 POD 类型。在 UE C++ 中包含 `LuauFlowUEConvert.h` 即可零开销内联转换为 `FVector`、`FRotator` 等 UE 类型。

### 2.3 在 PIE 中配置 Watchdog

调用 `BootWithConfig` 之前，可按需设置 `FLuauFlowWorldConfig` 中的以下字段。预算类控制台变量默认均为 `-1`，表示继承 World 配置。修改预算在下一次 Boot 生效。

| World 字段 | 控制台变量 | 默认值 |
| --- | --- | --- |
| `ScriptWatchdogMs` | `luauflow.watchdog.Ms` | 常规帧 50 ms |
| `BootWatchdogMs` | `luauflow.watchdog.BootMs` | 2000 ms |
| `HotReloadWatchdogMs` | `luauflow.watchdog.HotReloadMs` | 1000 ms |
| `FirstStepWatchdogMs` | `luauflow.watchdog.FirstStepMs` | 继承最终生效的常规帧预算 |

若 Mass 在首帧集中激活大量实体，可在现有配置上设置 `Config.FirstStepWatchdogMs = 1000u;`。后续帧沿用常规预算。启动后通过 `ULuauFlowSubsystem::GetWorldConfig()` 查看生效值。

Shipping 与确定性 World 关闭全部墙钟保护。确定性预设要求主开关为零。World 显式设置 `ScriptWatchdogMs = 0` 后，正值控制台覆写无法重新开启保护。`luauflow.watchdog.Ms 0` 同样全局禁用。单独将某个阶段的预算设为零只关闭该阶段。

进入 PIE 前执行 `luauflow.watchdog.LogTimings 1`，即可在输出日志查看成功启动和热重载的耗时。设为 `0` 关闭成功摘要，失败诊断始终保留。遇到 `Watchdog exceeded` 时，先看 `Phase` 和 `Budget`。Boot 和 HotReload 的超时摘要还会给出 `Elapsed`、`CurrentModule` 与 `SlowestModule`。详见[分阶段 Watchdog 与加载耗时](./06-Advanced-Topics.md#13-分阶段-watchdog-与加载耗时)。

---

## 3. `LuauFlowActor`：Object / Actor 宿主接入

`LuauFlowActor` 提供最小化的 Actor 绑定层，不强绑 `AAIController`、`UCharacterMovementComponent` 或 `UMotionWarpingComponent`：

1. **挂载 `ULuauFlowComponent`**：在需要由 Luau 驱动的 Actor 上添加 `ULuauFlowComponent`，配置 `ScriptName`（对应 Luau 中 `HFSM.register(LF.name(...))` 的名称）。
2. **注册执行器工厂**：在项目初始化期通过 `ULuauFlowActorSubsystem::RegisterExecutorFactory` 注册项目侧 `ILuauFlowActorIntentExecutor` 工厂，根据 Actor 类型（角色、载具、炮塔等）返回对应的执行器实例。
3. **实现 `ILuauFlowActorIntentExecutor`**：
   - `SupportsIntent(uint16 MessageId)`：声明支持的意图 ID；不支持的异步意图由 Runtime 自动回写 `ActionDone(Failed)`。
   - `ExecuteIntent(LogicalHandle, OptionalComponent, Msg, OptionalTicket)`：拷贝所需 payload 字段与 `*OptionalTicket` 后启动异步行为。
   - `CancelAction(LogicalHandle, OptionalComponent, Token)`：中止匹配 `Token` 的在途任务并释放旧票据。
   - `OnEntityUnbinding(...)`：实体解绑或归池前取消所有在途任务与委托，防止悬空回调。
   - `HandleRequestDespawn(...)`：响应脚本的 `LF.requestDespawn`，由项目决定立即 `Destroy()`、播放死亡动画还是归还对象池。
4. **可选表现镜像**：若启用 `CorePresentation`，可搭配 `ULuauFlowComponent` 的 16 字节 `FLuauFlowSyncedState` 复制字段与 `ULuauFlowAnimInstance` 驱动动画状态机与 `ULuauFlowActionSet` Montage 映射。

---

## 4. `LuauFlowActorGAS`：可选 GAS 集成

启用 `LuauFlowActorGAS`（默认 `EnabledByDefault: false`）可获得三层互补的 Gameplay Ability System 集成能力：

### 4.1 Actor GAS 桥接（`ULuauFlowGASSubsystem` 与 `ULuauFlowGASBridge`）
- 按 `GameplayTag` 将 Luau 意图映射为 `UGameplayAbility` 激活，并在技能结束/取消时自动凭保存的 `FLuauFlowActionTicket` 回传 `Succeeded` / `Cancelled` / `Failed`；
- 将指定 `GameplayTag` 变更同步回 Luau `Inbound` 事件，让 HFSM 无需直接接触 `UAbilitySystemComponent` 即可编排技能连段与打断逻辑。

### 4.2 技能脚本编排任务（`UAbilityTask_RunLuauScript`）
- 同时暴露给蓝图（`Run Luau Script`）与 C++（`UAbilityTask_RunLuauScript::RunLuauScript`），直接复用 `LuauFlowRuntime` 的 `ULuauFlowScriptBinding` 基础设施。
- 每次技能激活创建独立的 `Virtual` 脚本实例，投递 `AbilityScriptStarted` 启动事件（携带施法者、目标、`ParamTag`、`Magnitude`、`TargetSlotCount` 与动态标量表 `CustomScalars: map<name, f32>`），并监听脚本的 `AbilityScriptFinished` 终态通知触发 `OnCompleted` / `OnFailed` / `OnCancelled`。
- 技能结束、取消或 Runtime 故障/重置时自动撤销 `(RuntimeId, Handle)` 执行资格并清理在途动作与委托，防止技能永久挂起。

### 4.3 来源/目标 GameplayEffect 施加（`ApplyEffectToTarget`，`0x1284`）
- 保留既有 `ApplyEffect` 的自身施加语义，新增可等待的 `ApplyEffectToTarget` 意图（[`ActorGAS.buffer.yaml`](https://github.com/LuauFlow/LuauFlowUEPlugin/blob/main/LuauFlowActorGAS/Protocols/ActorGAS.buffer.yaml) / [`@luauflow-gas/gas`](https://github.com/LuauFlow/LuauFlowUEPlugin/blob/main/LuauFlowActorGAS/Scripts/gas.luau)）：
  - **`EffectTarget`（`oneof`）**：支持 `Entity`（`handle`、`required: true`，由生成的 `VisitHandles` 自动解析）或 `Slot`（`u16`，1-based 索引指向扁平化且严格保洞的 `FGameplayAbilityTargetDataHandle` 目标槽，上限 32 槽，允许命中无 LuauFlow 实体的纯 ASC Actor）。
  - **归池防串扰与权限门禁**：捕获目标槽时，对挂载 `ULuauFlowComponent` 的目标额外快照 `(RuntimeId, Handle, HostEpoch)`，对象池重绑后旧槽自动返回 `Failed`；Actor 与 Ability 两条路径均在构建 Spec 前校验来源 ASC 权威性。
  - **来源上下文与动态 `SetByCaller`**：Ability 路径对 `Ability->MakeEffectContext(...)` 执行 `Duplicate()`（保留 `Instigator`、`EffectCauser`、`Ability`、`SourceObject`），按需补入槽内 `FHitResult` 值副本，叠加白名单内的 `SetByCaller: map<name, f32>`（最多 64 项），并按 `AppliedHandle.WasSuccessfullyApplied()` 真值表回写 `ActionDone`（Instant / Duration / Periodic 成功为 `Succeeded`，免疫或标签拦截为 `Failed`）。

### 4.4 GAS 执行期同步 Luau 公式结算（`ULuauFlowGameplayEffectExecutionCalculation`）
- 抽象且 `Blueprintable` 的 `UGameplayEffectExecutionCalculation` 基类，**严格保持 CDO 只读配置（零运行态可变状态）**：
  - 配置 `FormulaModulePath`、有序多源输入 `TArray<FLuauFlowExecutionInput>`（支持 `CapturedAttribute`、`SetByCallerTag`、`SpecMeta [Level/StackCount/Period]`、`Constant`）、`OutputAttribute`、`OutputModifierOp`、`bClampOutput` / `MinOutput` / `MaxOutput` 与可选 `SafepointBudgetOverride`。
  - 可重写虚函数 `GatherCustomInputs(const FGameplayEffectCustomExecutionParameters&, TArray<double, TInlineAllocator<16>>& InOutInputs) const`（配合 `CustomInputCount`）追加任意自定义数值输入；派生类显式添加到 `RelevantAttributesToCapture` 的捕获定义在 `RebuildAttributeCaptures()` 时会被保留并去重合并。
- 启动前通过 `ULuauFlowGASSubsystem::RegisterExecutionCalculation(...)` 注册原生或蓝图 Calculation 类。多个 Calculation 可共享同一已编译公式模块并使用各自安全点预算，句柄按 `(RuntimeId, CalculationClass)` 缓存在 World 级子系统中，天然隔离多 PIE World。
- 执行时 `Execute_Implementation` 从 `TargetASC->GetWorld()` 获取 World，入口强制权威门禁（跳过预测客户端），严格遵守 GAS 属性快照与周期结算语义，在 `{Idle, Dispatching}` 窗口同步求值；脚本出错、超预算、返回 NaN 或 OOM 时产出 0 个 modifier 并保持下一帧健康。

---

## 5. `LuauFlowMass` 与 `LuauFlowMassStandard`：Mass ECS 接入

### 5.1 最小 ECS 绑定（`LuauFlowMass`）

`LuauFlowMass` 严格最小化，不自动挂载标准 Mass 移动、VAT 或 Replication Bubble：
1. 在 Entity Config 资产中添加 `UMassLuauFlowTrait`（仅附加 Handle / Epoch Fragment 与脚本标识）。
2. 向 `ULuauFlowMassSubsystem` 注册项目侧 `ILuauFlowMassIntentExecutor`：
   - 在 `RegisterFragmentAccess(FLuauFlowMassAccessRegistry&)` 中声明该执行器需要读写的 Mass Fragment（启动期冻结去重并区分 Direct / Indirect 访问）。
   - 在 `ExecuteIntent(Context, LogicalHandle, OptionalVisualEntity, Message, OptionalTicket)` 中操作对应 Fragment 或通过 `Context.CommandBuffer` 延迟队列执行结构变更。
3. 若使用 Mass 驱动逻辑帧，将 `FLuauFlowWorldConfig::StepDriver` 设为 `MassPhase`（也可保持 `ExternalLogicFrame` 由外部仿真推进）。
4. Mass 并行 Worker 产生的事件通过线程安全的 `InboundStaging` 写入，主线程自动合并入 `Inbound`。

### 5.2 标准 Mass 扩展（`LuauFlowMassStandard`）

如果你希望开箱即用地接入 UE 标准 Mass 移动、VAT 渲染与每客户端 Replication Bubble：
- 在 `.uproject` 启用 `LuauFlowMassStandard`；
- 在 Entity Config 中额外添加标准移动/表现 Trait（如 `UMassLuauFlowStandardMoveTrait`）；
- 标准处理器**仅匹配显式选择它们的实体**，绝不干扰同一 World 中使用自定义模拟的最小 Mass 实体。

---

## 6. `LuauFlowMassActorBridge`：Actor ↔ Mass 无损重绑交接

启用 `LuauFlowMassActorBridge` 后，可在运行时通过 `ULuauFlowMassActorBridgeSubsystem` 在 Mass 实体与 Actor 之间执行显式重绑（`Rebind`）：

- **零链接解耦**：`LuauFlowMassActorBridge` 不直接依赖 `LuauFlowActor` 模块，而是通过 `LuauFlowRuntime` 定义的 `UINTERFACE ILuauFlowMigrationTarget` 与目标 Actor 交互。
- **保留身份与黑板**：重绑前后低 48 位 `EntityId` 与 Luau `ctx.bb` 完整保留，同时递增 `HostEpoch`，使旧宿主任何迟到的回执自动失效。
- **在途动作交接策略（`MigrationHandoffPolicy`）**：由执行器通过 `GetMigrationHandoffPolicy` 声明：
  - `Cancel`（默认）：取消旧宿主的在途动作；
  - `Reemit`：向新宿主重新发送当前意图（同帧多次重绑自动合并为对最终宿主的单次重发）；
  - `ContinueExisting`：若新宿主执行器 `CanAcceptContinuedTicket` 返回 `true`，Runtime 原子签发含新 Handle 与 `NewEpoch` 的替代凭据并经 `NotifyMigrationTicketIssued` / `OnMigrationTicketIssued` 交付。

---

上一章：[04 · Luau 脚本编写](./04-Luau-Scripting.md) | 下一章：[06 · 高级主题](./06-Advanced-Topics.md)

[LuauFlowCore]: https://github.com/LuauFlow/LuauFlowUEPlugin/tree/main/LuauFlowCore
[LuauFlowActor]: https://github.com/LuauFlow/LuauFlowUEPlugin/tree/main/LuauFlowActor
[LuauFlowMass]: https://github.com/LuauFlow/LuauFlowUEPlugin/tree/main/LuauFlowMass
[LuauFlowActorGAS]: https://github.com/LuauFlow/LuauFlowUEPlugin/tree/main/LuauFlowActorGAS
[LuauFlowMassStandard]: https://github.com/LuauFlow/LuauFlowUEPlugin/tree/main/LuauFlowMassStandard
[LuauFlowMassActorBridge]: https://github.com/LuauFlow/LuauFlowUEPlugin/tree/main/LuauFlowMassActorBridge

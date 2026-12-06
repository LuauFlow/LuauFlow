# 05 · Unreal Engine 接入

[English](../en/05-UE-Integration.md) | **简体中文** | [返回目录](../README.md)

---

## 1. 插件组合选型

根据项目技术栈按需启用插件（3 个可选扩展插件默认 `EnabledByDefault: false`，未启用时完全不编入工程）：

| 场景 | 必选插件 | 按需启用的插件 |
| --- | --- | --- |
| 纯 Actor NPC / 载具 AI | `LuauFlowCore` | `LuauFlowActor` |
| Actor + Gameplay Ability System (GAS) | `LuauFlowCore` | `LuauFlowActor`, `LuauFlowActorGAS` |
| 自定义 ECS / 锁步 Mass 仿真 | `LuauFlowCore` | `LuauFlowMass` |
| 标准 UE Mass 人群（自带移动/VAT/Bubble） | `LuauFlowCore` | `LuauFlowMass`, `LuauFlowMassStandard` |
| 大规模 Mass 远景 ↔ 高模 Actor 近景动态切换 | `LuauFlowCore` | `LuauFlowActor`, `LuauFlowMass`, `LuauFlowMassActorBridge`（可选 `LuauFlowMassStandard`） |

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

### 2.2 `LuauFlowUEConvert.h`

通用核心生成的 `*.buffer.gen.hpp` 使用引擎无关的 `lf::Vec3` 等 POD 类型。在 UE C++ 中包含 `LuauFlowUEConvert.h` 即可零开销内联转换为 `FVector`、`FRotator` 等 UE 类型。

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

启用 `LuauFlowActorGAS` 后，可通过 `ULuauFlowGASSubsystem` 与 `FLuauFlowGASBridge` 将 Luau 意图映射为 `UGameplayAbility` 激活：
- 支持按 `GameplayTag` 触发技能，并在技能结束/取消时自动凭保存的 `FLuauFlowActionTicket` 回传 `Succeeded` / `Cancelled` / `Failed`；
- 将指定 GameplayTag 变更同步回 Luau `Inbound` 事件，让 HFSM 无需直接接触 `UAbilitySystemComponent` 即可编排技能连段与打断逻辑。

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

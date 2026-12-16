# 05 · Unreal Engine 接入

[English](../en/05-UE-Integration.md) · **简体中文** · [目录](../README.md)

第一次接入时，先安装 **LuauFlowCore + LuauFlowActor**，用[守卫示例](#actor)跑通脚本、意图和回执。使用 Mass 的项目可以从[实体绑定](#mass)开始。GameObject 与 Unity Entities 见[第 06 章](06-Unity-Integration.md)。

[1 安装](#install) · [2 配置](#runtime) · [3 Actor](#actor) · [4 Virtual](#virtual)

[5 GAS](#gas) · [6 Mass](#mass) · [7 重绑](#rebind) · [8 多实例](#instances)

[9 联机](#network) · [10 工具](#tools) · [11 发布](#cook) · [12 排错](#troubleshooting)

<a name="install"></a>

## 5.1 环境、插件选型与安装

以下使用 UE 5.8.3、Win64 C++ 项目及[核心构建工具](03-Getting-Started.md#requirements)。[插件仓库](https://github.com/LuauFlow/LuauFlowUEPlugin)包含六个独立目录。三个扩展插件 ActorGAS、MassStandard 和 MassActorBridge 默认关闭，请在项目中按需启用。

| 场景 | 必选插件 | 按需启用的插件 |
| --- | --- | --- |
| 纯 Actor NPC / 载具 AI | [`LuauFlowCore`][LuauFlowCore] | [`LuauFlowActor`][LuauFlowActor] |
| Actor + Gameplay Ability System (GAS) | [`LuauFlowCore`][LuauFlowCore] | [`LuauFlowActor`][LuauFlowActor], [`LuauFlowActorGAS`][LuauFlowActorGAS] |
| 自定义 ECS / 锁步 Mass 仿真 | [`LuauFlowCore`][LuauFlowCore] | [`LuauFlowMass`][LuauFlowMass] |
| 标准 UE Mass 人群（自带移动/VAT/Bubble） | [`LuauFlowCore`][LuauFlowCore] | [`LuauFlowMass`][LuauFlowMass], [`LuauFlowMassStandard`][LuauFlowMassStandard] |
| 大规模 Mass 远景 ↔ 高模 Actor 近景动态切换 | [`LuauFlowCore`][LuauFlowCore] | [`LuauFlowActor`][LuauFlowActor], [`LuauFlowMass`][LuauFlowMass], [`LuauFlowMassActorBridge`][LuauFlowMassActorBridge]（可选 [`LuauFlowMassStandard`][LuauFlowMassStandard]） |

### 安装和同步

将 [LuauFlow](https://github.com/LuauFlow/LuauFlow)、插件仓库和项目 `MyGame` 放在同一工作目录。将选中的插件目录直接复制到 `MyGame/Plugins/`，确保 `LuauFlowCore.uplugin` 位于 `MyGame/Plugins/LuauFlowCore/`。保留项目已有插件。关闭占用插件的编辑器后，在共同的父目录执行以下命令。

```powershell
$plugin = "./MyGame/Plugins/LuauFlowCore"
python LuauFlow/Tools/SyncToUE.py --plugin-dir "$plugin" --build-luau
```

开发模式使用 Windows 目录联接，并调用 [BuildLuau.py](../../Tools/BuildLuau.py) 安装锁定版本。CI 可在同一命令中加 `--copy --clean`。如需把插件复制给没有核心源码目录的项目，先构建 `LuauFlowCompiler`，然后改用下面的[独立打包模式](../../Tools/SyncToUE.py)。

```powershell
cmake -S ./LuauFlow -B ./LuauFlow/build
cmake --build ./LuauFlow/build --config Release --target LuauFlowCompiler
python LuauFlow/Tools/SyncToUE.py --plugin-dir "./MyGame/Plugins/LuauFlowCore" --bundle --build-luau
```

### 启用项目模块

在 `<YourUEProject>.uproject` 中启用对应插件（例如仅使用 Actor）：

```json
{
  "Plugins": [
    { "Name": "LuauFlowCore", "Enabled": true },
    { "Name": "LuauFlowActor", "Enabled": true }
  ]
}
```

在游戏模块的 `*.Build.cs` 中添加模块依赖：

```csharp
PublicDependencyModuleNames.AddRange(new string[] {
    "Core", "CoreUObject", "Engine",
    "LuauFlowRuntime", "LuauFlowActor"
});
```

把上述条目合并到现有配置。使用 `AAIController` 时另加 `AIModule`。重新生成项目文件，构建项目 Editor 目标，再打开项目。

<a name="runtime"></a>

## 5.2 Core 子系统、项目配置与帧驱动

打开 **Project Settings → Plugins → LuauFlow**，或在 `Config/DefaultLuauFlow.ini` 配置 `ULuauFlowSettings.WorldConfig`。守卫示例使用以下设置。

| 字段 | 示例值 | 作用 |
|---|---|---|
| `ExecutionPreset` | `UEDefaultReplication` | 单机或权威端驱动宿主 |
| `EntryModule` | `@game/Main` | 默认脚本根下的 `MyGame/Scripts/Main.luau` |
| `bEnableCoreRealtime` | `true` | `MoveTo`, `MoveToEntity`, `StopMove` |
| `StepDriverMode` | `DefaultWorldTick` | 由世界 Tick 推进默认实例 |

`ScriptRoots` 的相对目录从项目根解析。若显式将 `game` 映射为 `Scripts/Game`，请把入口和 AI 子目录一起移到该目录，模块名保持不变。框架与生成协议来自 `LuauFlowCore/Scripts`。按需开启 `bEnableCorePresentation`。

### 帧驱动与回执

从 `World->GetSubsystem<ULuauFlowSubsystem>()` 获取默认入口。每个实例选择一个驱动者。自定义驱动在 Boot 前通过 `RegisterStepDriverProvider` 注册，选中后持有 `FLuauFlowStepDriverToken`。普通驱动调用 `ExecuteStep`，外部逻辑帧使用 `SubmitExternalFrame`。保持帧号单调递增。切换宿主时沿用所属实例的时钟。

- **统一完成权入口**：宿主拥有完成权的异步动作结束时，必须在 GameThread 凭派发时收到的不可变凭据调用：
  ```cpp
  Subsystem->SubmitActionDone(Ticket, lf::gen::Core::ActionResult::Succeeded);
  ```
- **只读查询注入（`ILuauFlowQueryProvider`）**：通过 `FLuauFlowRuntimeBootContext::RegisterQueryProvider` 向 Luau `LF.query.*` 暴露只读世界查询（如距离探测、阵营判断、地形射线）；所有查询严禁修改世界状态。
- **可选 `ULuauFlowActionCatalog`**：如果启用了 `CorePresentation` 协议，在配置中指定共享的 `ActionCatalog` 资产，使 Actor 与 Mass 共享同一套 `NameId → uint8 ActionId` 映射。

`LuauFlowUEConvert.h` 提供 `LuauFlow::ToUE` 和 `LuauFlow::FromUE`，用于 `lf::Vec3f`、句柄及票据转换。

<a name="23-在-pie-中配置-watchdog"></a>

### 在 PIE 中配置 Watchdog

调用 `BootWithConfig` 之前，可按需设置 `FLuauFlowWorldConfig` 中的以下字段。预算类控制台变量默认均为 `-1`，表示继承 World 配置。修改预算在下一次 Boot 生效。

| World 字段 | 控制台变量 | 默认值 |
| --- | --- | --- |
| `ScriptWatchdogMs` | `luauflow.watchdog.Ms` | 常规帧 50 ms |
| `BootWatchdogMs` | `luauflow.watchdog.BootMs` | 2000 ms |
| `HotReloadWatchdogMs` | `luauflow.watchdog.HotReloadMs` | 1000 ms |
| `FirstStepWatchdogMs` | `luauflow.watchdog.FirstStepMs` | 继承最终生效的常规帧预算 |

若 Mass 在首帧集中激活大量实体，可在现有配置上设置 `Config.FirstStepWatchdogMs = 1000u;`。后续帧沿用常规预算。启动后通过 `ULuauFlowSubsystem::GetWorldConfig()` 查看生效值。

Shipping 与确定性 World 关闭全部墙钟保护。确定性预设要求主开关为零。World 显式设置 `ScriptWatchdogMs = 0` 后，正值控制台覆写无法重新开启保护。`luauflow.watchdog.Ms 0` 同样全局禁用。单独将某个阶段的预算设为零只关闭该阶段。

进入 PIE 前执行 `luauflow.watchdog.LogTimings 1`，即可在输出日志查看成功启动和热重载的耗时。设为 `0` 关闭成功摘要，失败诊断始终保留。遇到 `Watchdog exceeded` 时，先看 `Phase` 和 `Budget`。Boot 和 HotReload 的超时摘要还会给出 `Elapsed`、`CurrentModule` 与 `SlowestModule`。详见[分阶段 Watchdog 与加载耗时](07-Advanced-Topics.md#watchdog)。

<a name="actor"></a>

## 5.3 Actor 接入与守卫巡逻追击

给一个可移动、由项目 Tick 驱动的 Actor 添加 `ULuauFlowComponent`，将 `ScriptModule` 设为 `AI.Guard`。它对应 `HFSM.register` 使用的名称。`RuntimeKey` 保持 0。示例在没有障碍物的平地上直线移动，速度档位 1 和 2 由执行器解释。

### 入口与行为脚本

在 `MyGame/Scripts/Main.luau` 加载守卫并返回框架的步进和协议表。

```luau
local boot = require("@luauflow/boot")
require("@game/AI/Guard")
return boot
```

将下面的完整行为模块保存为 `MyGame/Scripts/AI/Guard.luau`。`Perceived` 根据 `Gained` 和 `Other` 切换目标，`Signal` 通过驻留后的 `Name` 识别召回命令。

```luau
local LF = require("@luauflow/core")
local HFSM = require("@luauflow/hfsm")
local Actions = require("@luauflow/actions")
local Scheduler = require("@luauflow/scheduler")
local Core = require("@luauflow-gen/Core.buffer.gen")

local RECALL = LF.name("Recall")
local WALK, RUN = 1, 2
local points = { vector.create(0, 0, 0), vector.create(600, 0, 0), vector.create(600, 600, 0) }

local guard = HFSM.define({
    name = "Guard", initial = "Patrol",
    blackboard = function() return { index = 1, target = 0 } end,
    states = {
        Patrol = {
            on = {
                Perceived = function(ctx, event)
                    if event.Gained and event.Other ~= 0 then
                        ctx.bb.target = event.Other
                        return "Chase"
                    end
                    return nil
                end,
            },
            run = function(ctx)
                while true do
                    local i = ctx.bb.index
                    local result = Actions.moveTo(ctx, points[i], 60, WALK)
                    if result == Core.ActionResult.Succeeded then
                        ctx.bb.index = i % #points + 1
                        Scheduler.wait(ctx, 1.5)
                    else
                        Scheduler.wait(ctx, 0.5)
                    end
                end
            end,
        },
        Chase = {
            on = {
                Perceived = function(ctx, event)
                    if not event.Gained and event.Other == ctx.bb.target then
                        return "Patrol"
                    end
                    return nil
                end,
                Signal = function(_, event)
                    return if event.Name == RECALL then "Patrol" else nil
                end,
            },
            run = function(ctx)
                Actions.moveToEntity(ctx, ctx.bb.target, 120, RUN)
                return "Patrol"
            end,
        },
    },
})
HFSM.register(LF.name("AI.Guard"), guard)
return guard
```

### 解释移动意图

以下是宿主拥有完成权时使用的项目执行器。每个守卫持有独立实例。`ReadAs` 检查消息 ID 和大小，`ReadField` 把打包的嵌套字段复制到自然对齐的局部变量。`Tick` 只使用复制的参数和票据。

```cpp
#include "GameFramework/Actor.h"
#include "LuauFlowActorInterfaces.h"
#include "LuauFlowActorSubsystem.h"
#include "LuauFlowComponent.h"
#include "LuauFlowUEConvert.h"
#include "luauflow/generated/CoreRealtime.buffer.gen.hpp"

class FGuardExecutor final : public ILuauFlowActorIntentExecutor
{
    using Result = lf::gen::Core::ActionResult;
    TWeakObjectPtr<ULuauFlowComponent> Source;
    TOptional<FLuauFlowActionTicket> Active;
    FVector Goal = FVector::ZeroVector;
    uint64 TargetId = 0;
    float Radius = 0, Speed = 0;

    void Finish(Result Outcome)
    {
        if (!Active.IsSet()) return;
        const auto Ticket = Active.GetValue();
        Active.Reset();
        if (auto* C = Source.Get()) C->SubmitActionDone(Ticket, Outcome);
    }

public:
    bool SupportsIntent(uint16 Id) const override
    {
        using namespace lf::gen::CoreRealtime;
        return Id == MoveTo::MessageId || Id == MoveToEntity::MessageId ||
               Id == StopMove::MessageId;
    }

    bool ExecuteIntent(FLuauFlowHandle H, ULuauFlowComponent* C,
        const lf::MessageView& Msg, const FLuauFlowActionTicket* Ticket) override
    {
        using namespace lf::gen::CoreRealtime;
        if (!C || C->GetHandle() != H) return false;
        if (Msg.MessageId == StopMove::MessageId)
        {
            Finish(Result::Cancelled);
            return true;
        }
        if (!Ticket || Ticket->GetHandle() != H || Active.IsSet()) return false;

        if (auto Move = Msg.ReadAs<MoveTo>())
        {
            lf::Vec3f Position{};
            if (!Msg.ReadField(offsetof(MoveTo, Goal), Position)) return false;
            Goal = LuauFlow::ToUE(Position);
            TargetId = 0;
            Radius = Move->AcceptRadius;
            Speed = Move->SpeedMode == 2 ? 520.f : 220.f;
        }
        else if (auto Follow = Msg.ReadAs<MoveToEntity>())
        {
            lf::Handle Target{};
            if (!Msg.ReadField(offsetof(MoveToEntity, GoalEntity), Target)) return false;
            TargetId = Target.GetEntityId();
            if (!TargetId) return false;
            Radius = Follow->AcceptRadius;
            Speed = Follow->SpeedMode == 2 ? 520.f : 220.f;
        }
        else return false;

        Source = C;
        Active = *Ticket;
        return true;
    }

    void Tick(float DeltaSeconds)
    {
        if (!Active.IsSet()) return;
        auto* C = Source.Get();
        if (!C || !C->GetOwner()) { Finish(Result::Failed); return; }
        if (TargetId)
        {
            auto* Actors = ULuauFlowActorSubsystem::Find(C->GetWorld(), C->GetBindingRuntimeKey());
            AActor* Target = Actors ? Actors->ResolveActorByEntityId(TargetId) : nullptr;
            if (!IsValid(Target)) { Finish(Result::Failed); return; }
            Goal = Target->GetActorLocation();
        }
        AActor* Owner = C->GetOwner();
        const FVector From = Owner->GetActorLocation();
        if (FVector::Dist(From, Goal) <= Radius) { Finish(Result::Succeeded); return; }
        const auto Ticket = Active.GetValue();
        const auto Next = FMath::VInterpConstantTo(From, Goal, DeltaSeconds, Speed);
        FHitResult Hit;
        const bool Moved = Owner->SetActorLocation(Next, true, &Hit);
        if (Active.IsSet() && Active->GetToken() == Ticket.GetToken() &&
            Active->GetRuntimeId() == Ticket.GetRuntimeId() && Active->GetHandle() == Ticket.GetHandle() &&
            Active->GetStartEpoch() == Ticket.GetStartEpoch() && (!Moved || Hit.bBlockingHit))
            Finish(Result::Failed);
    }

    void CancelAction(FLuauFlowHandle H, ULuauFlowComponent*, uint32 Token) override
    {
        if (Active.IsSet() && Active->GetHandle() == H && Active->GetToken() == Token)
            Active.Reset();
    }

    void OnEntityUnbinding(FLuauFlowHandle, ULuauFlowComponent*) override
    {
        Active.Reset();
        Source.Reset();
    }

    void HandleRequestDespawn(FLuauFlowHandle, ULuauFlowComponent* C, uint8) override
    {
        if (C && C->GetOwner()) C->GetOwner()->Destroy();
    }
};
```

### 连接到项目 Actor

下面是项目接线片段。让 Actor 持有成员 `TSharedPtr<FGuardExecutor> GuardExecutor`，并把 `FlowComponent` 指向刚才添加的组件。在组件自动注册之前（例如 Actor 的 `PostInitializeComponents`）绑定执行器，保持 `bAutoRegisterOnBeginPlay` 开启。

```cpp
// PostInitializeComponents, after Super
GuardExecutor = MakeShared<FGuardExecutor>();
FlowComponent->BindIntentExecutor(GuardExecutor);

// Tick, after Super
if (GuardExecutor.IsValid()) GuardExecutor->Tick(DeltaSeconds);
```

也可以在绑定前用 `ULuauFlowActorSubsystem::RegisterExecutorFactory` 按 `ExecutorId` 注册工厂。项目仍需保存并推进自己创建的执行器。

1. 启动 PIE，守卫应依次走过三个点。选一个已绑定到同一实例的目标 Actor，由项目感知回调在 GameThread 调用 `FlowComponent->PostPerceived(Target, 0, true)`。守卫会中断巡逻并追击。
2. 目标离开视野时调用 `PostPerceived(Target, 0, false)`，或调用 `PostSignal(TEXT("Recall"))`。守卫取消匹配的旧 Token 并继续巡逻。监测两个入口返回的 `lf::BufferStatus`。
3. 若改接 `AAIController`，项目负责寻路与完成委托。以请求 ID 关联派发时复制的票据。受理失败返回 `false`，受理后在 GT 只提交一次终态。`StopMove` 中止有效移动时回报 `Cancelled`。脚本 `CancelAction` 已撤销旧完成权，只停止匹配任务。解绑或归池前撤销委托，丢弃迟到回调。

**可选表现镜像**：若启用 `CorePresentation`，可搭配 `ULuauFlowComponent` 的 16 字节 `FLuauFlowSyncedState` 复制字段与 `ULuauFlowAnimInstance` 驱动动画状态机与 `ULuauFlowActionSet` Montage 映射。

<a name="virtual"></a>

## 5.4 Virtual ScriptBinding

需要在非 Actor 的 UObject 上运行脚本时，由项目对象持有 `ULuauFlowScriptBinding` 的强引用，例如波次管理器持有一个 `UPROPERTY`。GAS 的脚本任务也使用这条路径。

1. 在 GameThread 设置 `RuntimeKey`、`ScriptModule`、`SpawnFlags`、`Seed` 并将项目的 `ILuauFlowVirtualIntentExecutor` 赋给 `Executor`，再调用 `Start(World)` 并检查返回值。
2. 用 `PostSignal` 或 `PostMessage` 投递事件。每个 Runtime 的组合 Virtual 分发器按逻辑句柄定位绑定，与自定义分发器共存。异步完成使用派发的原票据。
3. 在 `Stop()` 或 `OnRuntimeUnavailable` 时清理任务和委托。Boot 失败、Fault、Reset 或世界销毁都会使原身份失效。复用前在合法时机调用 `ResetForRebind()` 并确认成功。

<a name="gas"></a>

## 5.5 ActorGAS 与同步数值公式

启用 `LuauFlowActorGAS`。使用内置入口 `@luauflow-actor-gas/boot`，或在实例启动前通过所属 `ULuauFlowGASSubsystem` 启用集成，项目入口先加载 [GAS boot](https://github.com/LuauFlow/LuauFlowUEPlugin/blob/main/LuauFlowActorGAS/Scripts/boot.luau)，再加载行为并返回 boot 表。技能任务和同步公式用于非确定性权威实例。

### Actor GAS 桥接（`ULuauFlowGASSubsystem` 与 `ULuauFlowGASBridge`）
- 按 `GameplayTag` 将 Luau 意图映射为 `UGameplayAbility` 激活，并在技能结束/取消时自动凭保存的 `FLuauFlowActionTicket` 回传 `Succeeded` / `Cancelled` / `Failed`；
- 将指定 `GameplayTag` 变更同步回 Luau `Inbound` 事件，让 HFSM 无需直接接触 `UAbilitySystemComponent` 即可编排技能连段与打断逻辑。

### 技能脚本编排任务（`UAbilityTask_RunLuauScript`）
- 同时暴露给蓝图（`Run Luau Script`）与 C++（`UAbilityTask_RunLuauScript::RunLuauScript`），直接复用 `LuauFlowRuntime` 的 `ULuauFlowScriptBinding` 基础设施。
- 每次技能激活创建独立的 `Virtual` 脚本实例，投递 `AbilityScriptStarted` 启动事件（携带施法者、目标、`ParamTag`、`Magnitude`、`TargetSlotCount` 与动态标量表 `CustomScalars: map<name, f32>`），并监听脚本的 `AbilityScriptFinished` 终态通知触发 `OnCompleted` / `OnFailed` / `OnCancelled`。
- 技能结束、取消或 Runtime 故障/重置时自动撤销 `(RuntimeId, Handle)` 执行资格并清理在途动作与委托，防止技能永久挂起。

### 来源/目标 GameplayEffect 施加（`ApplyEffectToTarget`，`0x1284`）
- 保留既有 `ApplyEffect` 的自身施加语义，新增可等待的 `ApplyEffectToTarget` 意图（[`ActorGAS.buffer.yaml`](https://github.com/LuauFlow/LuauFlowUEPlugin/blob/main/LuauFlowActorGAS/Protocols/ActorGAS.buffer.yaml) / [`@luauflow-actor-gas/gas`](https://github.com/LuauFlow/LuauFlowUEPlugin/blob/main/LuauFlowActorGAS/Scripts/gas.luau)）：
  - **`EffectTarget`（`oneof`）**：支持 `Entity`（`handle`、`required: true`，由生成的 `VisitHandles` 自动解析）或 `Slot`（`u16`，1-based 索引指向扁平化且严格保洞的 `FGameplayAbilityTargetDataHandle` 目标槽，上限 32 槽，允许命中无 LuauFlow 实体的纯 ASC Actor）。
  - **归池防串扰与权限门禁**：捕获目标槽时，对挂载 `ULuauFlowComponent` 的目标额外快照 `(RuntimeId, Handle, HostEpoch)`，对象池重绑后旧槽自动返回 `Failed`；Actor 与 Ability 两条路径均在构建 Spec 前校验来源 ASC 权威性。
  - **来源上下文与动态 `SetByCaller`**：Ability 路径对 `Ability->MakeEffectContext(...)` 执行 `Duplicate()`（保留 `Instigator`、`EffectCauser`、`Ability`、`SourceObject`），按需补入槽内 `FHitResult` 值副本，叠加白名单内的 `SetByCaller: map<name, f32>`（最多 64 项），并按 `AppliedHandle.WasSuccessfullyApplied()` 真值表回写 `ActionDone`（Instant / Duration / Periodic 成功为 `Succeeded`，免疫或标签拦截为 `Failed`）。

### GAS 执行期同步 Luau 公式结算（`ULuauFlowGameplayEffectExecutionCalculation`）
- 抽象且 `Blueprintable` 的 `UGameplayEffectExecutionCalculation` 基类，**严格保持 CDO 只读配置（零运行态可变状态）**：
  - 配置 `FormulaModulePath`、有序多源输入 `TArray<FLuauFlowExecutionInput>`（支持 `CapturedAttribute`、`SetByCallerTag`、`SpecMeta [Level/StackCount/Period]`、`Constant`）、`OutputAttribute`、`OutputModifierOp`、`bClampOutput` / `MinOutput` / `MaxOutput` 与可选 `SafepointBudgetOverride`。
  - 可重写虚函数 `GatherCustomInputs(const FGameplayEffectCustomExecutionParameters&, TArray<double, TInlineAllocator<16>>& InOutInputs) const`（配合 `CustomInputCount`）追加任意自定义数值输入；派生类显式添加到 `RelevantAttributesToCapture` 的捕获定义在 `RebuildAttributeCaptures()` 时会被保留并去重合并。
- 启动前通过 `ULuauFlowGASSubsystem::RegisterExecutionCalculation(...)` 注册原生或蓝图 Calculation 类。多个 Calculation 可共享同一已编译公式模块并使用各自安全点预算，句柄按 `(RuntimeId, CalculationClass)` 缓存在 World 级子系统中，天然隔离多 PIE World。
- 执行时 `Execute_Implementation` 从 `TargetASC->GetWorld()` 获取 World，入口强制权威门禁（跳过预测客户端），严格遵守 GAS 属性快照与周期结算语义，在 `{Idle, Dispatching}` 窗口同步求值；脚本出错、超预算、返回 NaN 或 OOM 时产出 0 个 modifier 并保持下一帧健康。

- **可选同步数值公式转发**：在 `FLuauFlowWorldConfig` 中开启 `bEnableNumericFormulaEval`（与 `bDeterministicExecution` 互斥）并配置 `NumericFormulaSafepointBudget`，在 Boot 阶段注册公式模块后，可在 `{Idle, Dispatching}` 窗口内调用 `ULuauFlowSubsystem::EvaluateNumericFormula(...)`（内置 `STAT_LuauFlow_NumericEval` 统计）。 参见[公式求值契约](07-Advanced-Topics.md#numeric)。

<a name="mass"></a>

## 5.6 Mass 与 MassStandard

### 最小 ECS 绑定（`LuauFlowMass`）

`LuauFlowMass` 严格最小化，不自动挂载标准 Mass 移动、VAT 或 Replication Bubble：
1. 在 Entity Config 资产中添加 `UMassLuauFlowTrait`，在 Config 中设置 RuntimeKey、脚本和执行器。
2. 向 `ULuauFlowMassSubsystem` 注册项目侧 `ILuauFlowMassIntentExecutor`：
   - 在 `RegisterFragmentAccess(FLuauFlowMassAccessRegistry&)` 中声明该执行器需要读写的 Mass Fragment（启动期冻结去重并区分 Direct / Indirect 访问）。
   - 在 `ExecuteIntent(Context, LogicalHandle, OptionalVisualEntity, Message, OptionalTicket)` 中操作对应 Fragment 或通过 `Context.CommandBuffer` 延迟队列执行结构变更。
3. 若使用 Mass 驱动逻辑帧，将 `FLuauFlowWorldConfig::StepDriverMode` 设为 `MassPhase`（也可保持 `ExternalLogicFrame` 由外部仿真推进）。
4. Mass 并行 Worker 产生的事件通过线程安全的 `InboundStaging` 写入，主线程自动合并入 `Inbound`。

### 标准 Mass 扩展（`LuauFlowMassStandard`）

如果你希望开箱即用地接入 UE 标准 Mass 移动、VAT 渲染与每客户端 Replication Bubble：
- 在 `.uproject` 启用 `LuauFlowMassStandard`；
- 在 Entity Config 中额外添加标准移动/表现 Trait（如 `UMassLuauFlowStandardMoveTrait`）；
- 标准处理器**仅匹配显式选择它们的实体**，绝不干扰同一 World 中使用自定义模拟的最小 Mass 实体。

`UMassLuauFlowPresentationTrait` 默认使用五个 float 通道，保留行号、起始时间与播放速率，最后两个通道各保存 16 位 StateFlags。材质须与布局一致。[插件说明](https://github.com/LuauFlow/LuauFlowUEPlugin/blob/main/README.zh-CN.md)列出兼容布局与精度限制。

外部驱动需要在同一渲染帧执行多个逻辑步时，在 Mass 处理作用域外的 GT 栅栏逐步提交，完成生产者、刷新结构变更并更新绑定后再进入下一步。

<a name="rebind"></a>

## 5.7 Actor ↔ Mass 重绑交接

启用 `LuauFlowMassActorBridge` 后，可在运行时通过 `ULuauFlowMassActorBridgeSubsystem` 在 Mass 实体与 Actor 之间执行显式重绑（`Rebind`）：

- **零链接解耦**：`LuauFlowMassActorBridge` 不直接依赖 `LuauFlowActor` 模块，而是通过 `LuauFlowRuntime` 定义的 `UINTERFACE ILuauFlowMigrationTarget` 与目标 Actor 交互。
- **保留身份与黑板**：重绑前后低 48 位 `EntityId` 与 Luau `ctx.bb` 完整保留，同时递增 `HostEpoch`，使旧宿主任何迟到的回执自动失效。
- **在途动作交接策略（`MigrationHandoffPolicy`）**：由执行器通过 `GetMigrationHandoffPolicy` 声明：
  - `Cancel`（默认）：取消旧宿主的在途动作；
  - `Reemit`：向新宿主重新发送当前意图（同帧多次重绑自动合并为对最终宿主的单次重发）；
  - `ContinueExisting`：若新宿主执行器 `CanAcceptContinuedTicket` 返回 `true`，Runtime 原子签发含新 Handle 与 `NewEpoch` 的替代凭据并经 `NotifyMigrationTicketIssued` / `OnMigrationTicketIssued` 交付。

双方必须属于同一 Runtime。先排空暂存回执，已接受的终态留给下一步投递。只有仍要执行的宿主动作用新票据续接。单纯替换表现壳时保留逻辑绑定。

<a name="instances"></a>

## 5.8 多 Runtime 的创建、绑定与生命周期

在 GameThread 的安全边界，从 `World->GetSubsystem<ULuauFlowSubsystem>()` 取得默认子系统。下面的项目函数接受[守卫示例的配置](#runtime)，为键 7 单独限制实体数。`CreateRuntime` 只创建上下文，启动前要在该上下文注册配置回调。默认实例的配置委托只处理键 0。

```cpp
#include "LuauFlowSubsystem.h"

bool StartSecondWorld(ULuauFlowSubsystem& Registry, const FLuauFlowWorldConfig& Config)
{
    auto* Instance = Registry.CreateRuntime(7);
    if (!Instance) return false;
    Instance->OnConfigureRuntimeDelegate.AddLambda([](FLuauFlowRuntimeBootContext& Context)
    {
        lf::RuntimePolicy Policy;
        Policy.Limits.MaxEntities = 256;
        if (!Context.SetPolicy(Policy))
            Context.RejectConfiguration(TEXT("Invalid world policy"));
    });
    if (Instance->BootWithConfig(Config)) return true;
    Registry.DestroyRuntime(7);
    return false;
}
```

启动成功后，用 `FindRuntime(7)` 查找实例。用 `RestartRuntime(7)` 重启，或用 `DestroyRuntime(7)` 释放。检查返回值，失败时先确认宿主是否已完成当前工作。

- 给组件、Virtual Binding、Mass Trait 配置相同的键。GAS 通过所属 Actor 查找实例。Mass 访问权限在处理图级别冻结，动态新增实例不能增加已冻结的 Fragment 权限。
- 在 GT 且 Mass 处理作用域外重置和销毁。生产者未完成时保留旧绑定，等到合法栅栏后重试。同一宿主换实例前先解绑再创建。Actor 与 Mass 的 `Rebind` 仅允许同实例交接。

在目标上下文订阅 `OnRuntimeUnavailableDelegate`，按传入的旧 RuntimeId 清理任务。原因包括 `BootFailed`、`Faulted`、`Reset` 和 `WorldTeardown`。若分配 RuntimeId 之前启动失败，收到的 ID 为 0。

默认键为 0。显式查找失败时停止操作。保存跨实例引用时同时记录 RuntimeId，重启后重新获取绑定。详见[实例身份与凭据](07-Advanced-Topics.md#identity)。

<a name="network"></a>

## 5.9 联机配置与执行预设

`FLuauFlowWorldConfig` 先应用 `ExecutionPreset`，再应用显式覆写并校验最终组合。下表列出五个维度的预设值。

| `ExecutionPreset` | `VMNodePolicy` | `EntitySpawnPolicy` | `StepDriverMode` | `bDeterministicExecution` | `CompletionAuthority` |
|---|---|---|---|---|---|
| `UEDefaultReplication` | `AuthorityOnly` | `HostLifecycleAuto` | `DefaultWorldTick` | `false` | `HostExecutor` |
| `ExternalSimulation` | `AuthorityOnly` | `ExternalCommandOnly` | `ExternalLogicFrame` | `false` | `ProjectSimulation` |
| `CoreDeterministic` | `AllSimulationNodes` | `ExternalCommandOnly` | `ExternalLogicFrame` | `true` | `CoreDeterministicSim` |

常规复制下纯客户端进入 Passive，项目可按需把驱动改成 `MassPhase`。外部仿真由项目发生成命令并回报动作。核心锁步还需设置正整数 `FixedDtMs`、相同的种子、协议与动作目录。跨端对齐使用稳定的 RuntimeKey。见[完成权与联机](07-Advanced-Topics.md#authority)。

<a name="tools"></a>

## 5.10 UE 编辑器工具链

在 **Tools → LuauFlow** 中执行下列操作。`LuauFlowEditor` 只随 Editor 目标加载。

宿主子系统可在初始化时调用默认 LuauFlow 子系统的 `ObserveInstances`。它先订阅通知，再从键 0 开始按顺序回放已有实例。每个 Runtime 对象只绑定一次，宿主关闭时移除两个委托句柄。实例销毁后丢弃旧票据，同键重建会分配新的 RuntimeId。若日志提示错过 Boot 配置，在安全帧边界重启对应实例，补齐日志列出的宿主能力。

在 PIE 控制台设置 `luauflow.PIEInstance 0` 和 `luauflow.RuntimeKey 7` 后再调试、导出或热重载。PIE 选择值 `-1` 允许所有符合条件的世界，DAP 只连接其中一个。多世界调试请显式指定 PIE 编号。

| 菜单或入口 | 操作与验证 |
|---|---|
| **Generate Buffer Protocols** / **Validate Protocols (--check)** | 修改 YAML 后生成，再检查生成物是否与[协议定义](03-Getting-Started.md#protocols)一致。 |
| **Sync Native Core to UE** | 仅能定位 `SyncToUE.py` 时显示。同步后在安全的构建窗口重新编译涉及的 C++ 模块。 |
| **Export Luau Type Definitions** | 在目标 PIE 实例配置好查询后导出。检查 `Saved/LuauFlow/luauflow.d.luau`、`.luaurc` 与 `.vscode/settings.json`，在 VS Code 中检查别名和查询签名。 |
| **Run Luau Static Type Check** | 准备 `luau-lsp`，按项目别名运行静态检查，查看输出日志。 |
| **Hot Reload Scripts** | 编辑器监听脚本变更，默认约 150 ms 防抖。也可执行 `luauflow.reload`，或指定 `luauflow.reload @game/AI/Guard`。 |
| **Enable DAP Debugger** | 默认关闭。用 `luauflow.dap.Enable 1` 启用，VS Code 使用支持 TCP DAP 的调试客户端连接 `127.0.0.1:4711`，端口由 `luauflow.dap.Port` 指定。设置断点、单步、查看调用栈、局部变量、`ctx.bb` 和上值。 |
| **Tools → Visual Logger** | 开始录制 PIE，在 `LogLuauFlowVis` 查看状态迁移、3D 意图、取消和动作结果。用 `luauflow.vislog.FilterEntity 42` 聚焦示例实体 42。 |

非确定性实例热重载时，Core 重建受影响的反向依赖并在隔离环境验证。成功后迁移活跃状态机并保留黑板。语法、初始化或 SchemaHash 校验失败时保留旧版本。已注册的同步公式变更会返回 `HotReloadStatus::RestartRequired`，需要重启。启动或重载过慢时，按 [Watchdog 设置](#23-在-pie-中配置-watchdog)开启耗时日志。

<a name="cook"></a>

## 5.11 字节码编译、Cook 与发布

Cooked 项目从 `Content/LuauFlowBytecode` 加载 `.luauc`。先在 `Config/DefaultGame.ini` 的打包设置中加入以下 UFS 目录，保留项目原有配置。[CompileScripts.py](../../Tools/CompileScripts.py) 会在编译前检查此条目。

```ini
[/Script/UnrealEd.ProjectPackagingSettings]
+DirectoriesToAlwaysStageAsUFS=(Path="LuauFlowBytecode")
```

准备 `luau-lsp` 和[安装步骤](#install)中的 `LuauFlowCompiler`。如调整过 `ScriptRoots`，请同步项目 `.luaurc` 的别名。在与安装命令相同的父目录执行以下两条命令之一。

```powershell
python LuauFlow/Tools/CompileScripts.py --project ./MyGame
```

若同一个发布包包含确定性实例和使用伤害公式的非确定性实例，传入已存在的公式模块。

```powershell
python LuauFlow/Tools/CompileScripts.py --project ./MyGame --deterministic --numeric-formula "@game/Formulas/Damage"
```

检查 Cook 后的目录与别名映射。确定性字节码校验 `deterministic_verified.manifest` 或 `det_verified.manifest`，数值公式校验 `numeric_verified.manifest`。清单与字节码应来自同一次编译。同一 Runtime 的确定性执行和同步数值公式互斥。可用 `-LuauFlowBytecodeOnly` 在非 Cooked 环境验证打包目录。

<a name="troubleshooting"></a>

## 5.12 常见问题与排查

- **Boot 找不到模块**。对照 `EntryModule`、`ScriptRoots` 和大小写，确认入口返回 boot 表，检查插件目录与同步产物。
- **实体不移动**。确认当前端运行 VM，检查 `ScriptModule`、`ExecutorId`、`bEnableCoreRealtime`、组件绑定顺序和 Actor Tick。
- **重载或断点落在其他实例**。先选 PIE 编号与 RuntimeKey，再操作工具。
- **Cook 后启动失败**。检查 UFS 中的字节码目录及校验清单，核对编译器版本与运行时版本。

---

[上一章 · Luau 脚本编写](04-Luau-Scripting.md) · [目录](../README.md) · [下一章 · Unity 接入](06-Unity-Integration.md)

[LuauFlowCore]: https://github.com/LuauFlow/LuauFlowUEPlugin/tree/main/LuauFlowCore
[LuauFlowActor]: https://github.com/LuauFlow/LuauFlowUEPlugin/tree/main/LuauFlowActor
[LuauFlowMass]: https://github.com/LuauFlow/LuauFlowUEPlugin/tree/main/LuauFlowMass
[LuauFlowActorGAS]: https://github.com/LuauFlow/LuauFlowUEPlugin/tree/main/LuauFlowActorGAS
[LuauFlowMassStandard]: https://github.com/LuauFlow/LuauFlowUEPlugin/tree/main/LuauFlowMassStandard
[LuauFlowMassActorBridge]: https://github.com/LuauFlow/LuauFlowUEPlugin/tree/main/LuauFlowMassActorBridge

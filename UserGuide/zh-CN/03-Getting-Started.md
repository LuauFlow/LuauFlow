# 03 · 快速开始

[English](../en/03-Getting-Started.md) | **简体中文** | [返回目录](../README.md)

---

## 1. 环境准备

| 组件 | 版本要求 | 用途 |
| --- | --- | --- |
| **C++20 编译器** | Windows 使用 MSVC ABI，Linux 使用 GCC 或 Clang | 编译 `LuauFlow/` 通用核心与 UE 插件 |
| **CMake** | 3.28+ | 独立构建与测试 `LuauFlow/` 核心 |
| **Python** | 3.10+（推荐 3.12+） | 运行 Buffer 代码生成器、编译 Luau 静态库、打包脚本 |
| **Unreal Engine** | 5.8+（源码或二进制发行版） | 仅 UE 插件接入需要。插件也以兼容 UE 5.4–5.7 为目标。 |
| **.NET** | SDK 10 与运行时 8 | Protocol 测试使用 net10.0，其他宿主测试使用 net8.0，分发程序集使用 netstandard2.1 |
| **Unity** | 6000.3.18f1，Core / Object 另支持 2022.3.14f1 | Git UPM 用户可直接阅读[07 · Unity 接入](./07-Unity-Integration.md)。Unity Entities 1.3.14 最低要求 2022.3.20f1 |
| **luau-lsp** | 1.70.1（可选） | VSCode 静态类型检查与补全 |

---

## 2. 独立构建与测试通用核心

如果你希望先验证通用核心、或者将 LuauFlow 嵌入自定义 C++ 引擎，按以下步骤构建：

```powershell
# 1. 克隆通用核心仓库
git clone https://github.com/LuauFlow/LuauFlow
cd LuauFlow

# 2. 校验内置协议（Core / CorePresentation / CoreRealtime / CoreDeterminism）
python Tools/LuauFlowBufferGen.py --scan Protocols --check

# 3. 使用 CMake 编译核心与无引擎单测（首次会自动拉取锁定版本 Luau 0.750）
cmake -S . -B build
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure

# 4. （可选）验证 Python 生成器单测与 C# .NET Standard 2.1 跨语言布局测试
pytest Tools/tests
dotnet test csharp/LuauFlow.Protocol.Tests
```

---

## 3. 将插件接入你的 Unreal Engine 项目

### 步骤 1：获取 UE 插件仓库并同步核心源码与预编译 Luau

将配套插件仓库 **[LuauFlowUEPlugin](https://github.com/LuauFlow/LuauFlowUEPlugin)** 克隆或复制到 `<YourUEProject>/Plugins/`，然后在 [`LuauFlow`](../../README.zh-CN.md) 仓库目录执行：

```powershell
# 1. 编译目标平台预编译 Luau 静态库（含 LUA_USE_LONGJMP=1 与异常隔离桥接）
python Tools/BuildLuau.py --output "<YourUEProject>/Plugins/LuauFlowCore/Source/LuauThirdParty/Win64"

# 2. 同步核心源码与内置脚本至 LuauFlowCore（开发期默认使用 Windows Junction；独立分发加 --bundle）
python Tools/SyncToUE.py --plugin "<YourUEProject>/Plugins/LuauFlowCore" --bundle
```

> 使用 `--bundle` 生成的插件包完全自包含，复制到任意 UE 项目后不再依赖外部 `LuauFlow` 仓库目录。

### 步骤 2：复制并启用所需插件

将以下目录复制到 `<YourUEProject>/Plugins/`：
- **必选**：[`LuauFlowCore`](https://github.com/LuauFlow/LuauFlowUEPlugin/tree/main/LuauFlowCore)
- **按需选择宿主插件**：[`LuauFlowActor`](https://github.com/LuauFlow/LuauFlowUEPlugin/tree/main/LuauFlowActor)（Actor 项目）和/或 [`LuauFlowMass`](https://github.com/LuauFlow/LuauFlowUEPlugin/tree/main/LuauFlowMass)（Mass ECS 项目）
- **按需选择扩展插件**：[`LuauFlowActorGAS`](https://github.com/LuauFlow/LuauFlowUEPlugin/tree/main/LuauFlowActorGAS)、[`LuauFlowMassStandard`](https://github.com/LuauFlow/LuauFlowUEPlugin/tree/main/LuauFlowMassStandard)、[`LuauFlowMassActorBridge`](https://github.com/LuauFlow/LuauFlowUEPlugin/tree/main/LuauFlowMassActorBridge)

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
    "Core", "CoreUObject", "Engine", "AIModule",
    "LuauFlowRuntime", "LuauFlowActor"
});
```

### 步骤 3：配置项目设置

打开 **Project Settings → Plugins → LuauFlow**（或在 `Config/DefaultLuauFlow.ini` 中配置 `ULuauFlowSettings`）：
- **ExecutionPreset**：常规联机/单机项目选择 `UEDefaultReplication`（权威服务端驱动、自动绑定宿主生命周期）。
- **EntryModule**：填写项目入口脚本路径（如 `Scripts/Game/Main.luau`）。
- **启用协议**：按需勾选 `CoreRealtime`（提供 `MoveTo`/`StopMove`）和/或 `CorePresentation`（提供 `PlayAction`/`SetSyncedState`）。

---

## 4. 定义自定义 Buffer 协议与代码生成（核心基础）

> Unity 分发包使用内置协议。单独生成 C# 编解码文件不会向原生共享库注册自定义消息。[07 · Unity 接入](./07-Unity-Integration.md) 使用内置移动与信号协议。

在 LuauFlow 中，宿主与脚本之间的所有事件（`dir: in`）与意图命令（`dir: out`）都以 [`*.buffer.yaml`](../../Protocols) 为唯一事实来源，由 [`LuauFlowBufferGen.py`](../../Tools/LuauFlowBufferGen.py) 同步生成 C++20、Luau（以及可选 C# `.NET Standard 2.1`）编解码代码。自定义业务意图是接入项目的第一步。

### 4.1 协议 ID 分段约定

| ID 区间 | 用途 |
| --- | --- |
| `0x0000 .. 0x00FF` | 必选 [`Core`](../../Protocols/Core.buffer.yaml) 编排机制与调试段（`0x00F0..0x00FF` 不参与确定性帧 Hash） |
| `0x0100 .. 0x0FFF` | 内置可选协议：[`CorePresentation`](../../Protocols/CorePresentation.buffer.yaml)、[`CoreRealtime`](../../Protocols/CoreRealtime.buffer.yaml)、[`CoreDeterminism`](../../Protocols/CoreDeterminism.buffer.yaml) |
| `0x1000 .. 0x7FFF` | 官方扩展插件协议（如 [`ActorGAS`](https://github.com/LuauFlow/LuauFlowUEPlugin/blob/main/LuauFlowActorGAS/Protocols/ActorGAS.buffer.yaml)） |
| `0x8000 .. 0xFFFF` | **项目自定义协议保留段** |

### 4.2 编写项目协议 YAML

在项目目录新建 `Protocols/MyGame.buffer.yaml`：

```yaml
schema: 1
module: MyGame
id_range: [0x8000, 0x80FF]
deterministic: false
imports: [Core]
targets: [cpp, luau] # 需要 C# 跨端时添加 csharp

structs:
  TargetSnapshot:
    fields:
      - { name: Target, type: handle, required: true }
      - { name: ThreatScore, type: f32 }

messages:
  - name: AlertTriggered
    id: 0x8001
    dir: in
    fields:
      - { name: Snapshot, type: TargetSnapshot }
      - { name: Modifiers, type: "map<name, f32>", max_count: 16 }
  - name: CastSpell
    id: 0x8081
    dir: out
    async_token_field: Token
    fields:
      - { name: Token, type: u32 }
      - { name: SpellId, type: u32 }
      - name: CastTarget
        oneof:
          - { tag: 1, name: Entity, type: handle, required: true }
          - { tag: 2, name: GroundPos, type: vec3 }
      - { name: ExtraTags, type: "repeated<name>", max_count: 8 }
```

**统一 `schema: 1` 类型模型**（定长前缀 + 顺序定长尾段，拒绝 TLV / Varint）：
- **标量与内置类型**：`bool`、`u8`/`u16`/`u32`/`u64`、`i8`/`i16`/`i32`/`i64`、`f32`/`f64`、`vec3`、`fixed`（8 字节小端 `int64`，`SCALE = 10000`）、`name`（32 位驻留 `NameId`）、`handle`（64 位实体句柄；可选 `required: true` 声明非零有效目标）。
- **复合与有界容器类型**：可复用 `struct`、带 tag 的 `oneof`（短分支尾部强制零填充校验）、带 `max_count` 的有界 `repeated<T>`、以及带 `max_count` 且线上键严格升序唯一的 `map<K, V>`。
- **自动校验与句柄访问**：纯定长消息保留 `#pragma pack(1)` POD 快路径（`Msg.ReadPod(Payload)`）；含 `oneof` 或尾段容器的消息由生成器自动产出无异常 `ValidatePayload`、零堆分配 `View`/`Writer`（C# 为零 `unsafe` 的 `readonly ref struct`），以及自动 `VisitHandles`（仅访问活动 `oneof` 分支与容器内句柄，彻底免手工注册偏移）。

### 4.3 生成三端代码并校验

```powershell
# 生成产物（MyGame.buffer.gen.hpp / MyGame.buffer.gen.luau，如启用则含 .gen.cs）
python LuauFlow/Tools/LuauFlowBufferGen.py --scan LuauFlow/Protocols --scan <YourProject>/Protocols

# CI 一致性校验（严禁手改任何 *.buffer.gen.* 文件）
python LuauFlow/Tools/LuauFlowBufferGen.py --scan LuauFlow/Protocols --scan <YourProject>/Protocols --check
```

- **UE 编辑器快捷方式**：安装 `LuauFlowCore` 后也可直接点击编辑器菜单生成协议。
- **使用生成代码**：
  - **C++ 侧**：`#include "MyGame.buffer.gen.hpp"`，通过 `lf::gen::MyGame::MsgId::CastSpell` 匹配消息——定长 POD 用 `Msg.ReadPod(Payload)`，扩展消息用自动生成的零拷贝 `CastSpellView::TryRead(...)` 读取，并在 `ULuauFlowSubsystem` 启动前注册该协议的 `SchemaDesc`。
  - **Luau 侧**：`local MyGame = require("@luauflow-gen/MyGame.buffer.gen")`，通过 `MyGame.write_CastSpell(Wire.out, ctx.id, ...)` 写入 Outbound（写入前自动预检输入合法性与总长并单次原子预留容量）。
- **SchemaHash 自动护栏**：VM 启动时会逐一核对所有已启用模块的 64 位 FNV-1a `SchemaHash`，任一端未重新生成导致布局不一致会立即拒绝启动并转入 `Faulted`。

---

## 5. 第一个最小示例：守卫巡逻 AI

下面用不到 80 行代码完成一个完整的“巡逻 → 发现目标追击 → 丢失返回”守卫示例（无需依赖任何外部 Demo 资产）。

### 5.1 编写 Luau 守卫脚本（`Scripts/Game/AI/Guard.luau`）

```lua
--!strict
local LF = require("@luauflow/core")
local HFSM = require("@luauflow/hfsm")
local Actions = require("@luauflow/actions")
local Scheduler = require("@luauflow/scheduler")
local Core = require("@luauflow-gen/Core.buffer.gen")
local Realtime = require("@luauflow-gen/CoreRealtime.buffer.gen")

-- 在加载期驻留事件名与脚本名，热路径零字符串分配
local SCRIPT_GUARD = LF.name("AI.Guard")
local EVT_TARGET_SPOTTED = "TargetSpotted"
local EVT_TARGET_LOST = "TargetLost"

local PATROL_POINTS = {
    vector.create(0, 0, 0),
    vector.create(600, 0, 0),
    vector.create(600, 600, 0),
}

local GuardMachine = HFSM.define({
    name = "Guard",
    initial = "Patrol",
    blackboard = function()
        return {
            waypointIndex = 1,
            targetEntity = 0,
        }
    end,
    states = {
        Patrol = {
            on = {
                [EVT_TARGET_SPOTTED] = function(ctx, payload)
                    ctx.bb.targetEntity = payload.other or 0
                    return "Chase"
                end,
            },
            run = function(ctx)
                while true do
                    local idx = ctx.bb.waypointIndex :: number
                    local goal = PATROL_POINTS[idx]
                    local result = Actions.moveTo(ctx, goal, 60, Realtime.SpeedMode.Walk)
                    if result == Core.ActionResult.Succeeded then
                        Scheduler.wait(ctx, 1.5)
                        ctx.bb.waypointIndex = (idx % #PATROL_POINTS) + 1
                    else
                        Scheduler.wait(ctx, 0.5)
                    end
                end
            end,
        },
        Chase = {
            on = {
                [EVT_TARGET_LOST] = "Patrol",
            },
            run = function(ctx)
                local target = ctx.bb.targetEntity :: number
                if target == 0 then
                    return "Patrol"
                end
                Actions.moveToEntity(ctx, target, 120, Realtime.SpeedMode.Run)
                return "Patrol"
            end,
        },
    },
})

HFSM.register(SCRIPT_GUARD, GuardMachine)
return GuardMachine
```

在入口脚本 `Scripts/Game/Main.luau` 中加载该脚本即可完成注册：

```lua
--!strict
require("./AI/Guard")
```

### 5.2 实现最小 Actor 意图执行器（C++）

在项目模块中实现 `ILuauFlowActorIntentExecutor`，解释 `MoveTo` 与 `StopMove` 意图，并在移动完成时用保存的 `FLuauFlowActionTicket` 回传结果：

```cpp
#include "LuauFlowActorInterfaces.h"
#include "LuauFlowSubsystem.h"
#include "LuauFlowUEConvert.h"
#include "luauflow/generated/CoreRealtime.buffer.gen.hpp"
#include "AIController.h"

class FSimpleGuardExecutor final : public ILuauFlowActorIntentExecutor
{
public:
    virtual bool SupportsIntent(uint16 MessageId) const override
    {
        using namespace lf::gen::CoreRealtime;
        return MessageId == MsgId::MoveTo
            || MessageId == MsgId::MoveToEntity
            || MessageId == MsgId::StopMove;
    }

    virtual bool ExecuteIntent(FLuauFlowHandle LogicalHandle, ULuauFlowComponent* OptionalComponent,
        const lf::MessageView& Msg, const FLuauFlowActionTicket* OptionalTicket) override
    {
        using namespace lf::gen::CoreRealtime;
        AActor* Owner = OptionalComponent ? OptionalComponent->GetOwner() : nullptr;
        APawn* Pawn = Cast<APawn>(Owner);
        AAIController* AIC = Pawn ? Cast<AAIController>(Pawn->GetController()) : nullptr;
        if (!AIC) return false;

        if (Msg.MsgId == MsgId::MoveTo)
        {
            MoveTo Payload{};
            if (!Msg.ReadPod(Payload) || !OptionalTicket) return false;

            ActiveTicket = *OptionalTicket;
            const FVector Goal = LuauFlowUE::ToFVector(Payload.Goal);
            // 发起 UE 寻路，并在 OnMoveCompleted 回调中调用 SubmitActionDone(ActiveTicket, ...)
            AIC->MoveToLocation(Goal, Payload.AcceptRadius);
            return true;
        }
        if (Msg.MsgId == MsgId::StopMove)
        {
            AIC->StopMovement();
            if (ActiveTicket.IsSet())
            {
                if (ULuauFlowSubsystem* Sub = Owner->GetWorld()->GetSubsystem<ULuauFlowSubsystem>())
                {
                    Sub->SubmitActionDone(*ActiveTicket, static_cast<uint8>(lf::gen::Core::ActionResult::Cancelled));
                }
                ActiveTicket.Reset();
            }
            return true;
        }
        return false;
    }

    virtual void CancelAction(FLuauFlowHandle, ULuauFlowComponent* OptionalComponent, uint32 Token) override
    {
        if (ActiveTicket.IsSet() && ActiveTicket->GetToken() == Token)
        {
            if (AActor* Owner = OptionalComponent ? OptionalComponent->GetOwner() : nullptr)
            {
                if (APawn* Pawn = Cast<APawn>(Owner))
                {
                    if (AAIController* AIC = Cast<AAIController>(Pawn->GetController()))
                    {
                        AIC->StopMovement();
                    }
                }
            }
            ActiveTicket.Reset();
        }
    }

    virtual void OnEntityUnbinding(FLuauFlowHandle, ULuauFlowComponent*) override { ActiveTicket.Reset(); }
    virtual void HandleRequestDespawn(FLuauFlowHandle, ULuauFlowComponent* Comp, uint8) override
    {
        if (Comp && Comp->GetOwner()) Comp->GetOwner()->Destroy();
    }

private:
    TOptional<FLuauFlowActionTicket> ActiveTicket;
};
```

### 5.3 绑定到 Actor 并运行

1. 在 `GameMode` 或自定义 Subsystem 初始化时，向 `ULuauFlowActorSubsystem` 注册你的执行器工厂（`RegisterExecutorFactory`）。
2. 给守卫 Character 添加 `ULuauFlowComponent`，将 `ScriptName` 设为 `"AI.Guard"`。
3. 启动 PIE 即可看到守卫按巡逻点移动；调用 `ULuauFlowActorSubsystem::SendEvent` 发送 `"TargetSpotted"` 即可触发追击切换。

*(注：如需参考更复杂的攀爬/翻越或大规模交通实现，详见[第 05 章 · Unreal Engine 接入](./05-UE-Integration.md)与[第 06 章 · 高级主题](./06-Advanced-Topics.md)的接口与最佳实践说明。)*

---

上一章：[02 · 架构设计](./02-Architecture.md) | 下一章：[04 · Luau 脚本编写](./04-Luau-Scripting.md)

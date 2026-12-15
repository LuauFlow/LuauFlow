# 07 · Unity 接入

[English](../en/07-Unity-Integration.md) · **简体中文** · [目录](../README.md)

[Unity SDK v0.2.0](https://github.com/LuauFlow/LuauFlowUnity/tree/v0.2.0) 包含三个 UPM 包。想快速验证安装，可以先用 [Object 配置](#object)，完成[第 3 节的方块移动示例](#3-让一个方块移动两米)。项目只需提供一个 Luau 入口和一个执行器。

## 1. 环境与安装

| 用途 | 版本和范围 |
| --- | --- |
| 主验 | Unity 6000.3.18f1，Win64，Object 使用 Mono 和 IL2CPP High，混合宿主使用 IL2CPP High |
| 兼容 | 2022.3.14f1 验证 Core / Object 的 Mono 和 IL2CPP High |
| ECS | Unity Entities 1.3.14 要求至少 2022.3.20f1。下限来自依赖声明，实际 ECS 验证使用上述主验版本 |
| 运行库 | C# 9，.NET Standard 2.1，原生 ABI 1。Linux x64 验证共享库及托管加载。移动端、macOS、WebGL 暂无对应库 |

安装 Git，确认从 Unity 启动的进程能在 PATH 中找到它。打开项目 `Packages/manifest.json`，选下面一种组合，将条目合并进原有 `dependencies`。每种组合都要显式声明 Core。三个 Git URL 固定到同一标签。保留项目现有依赖和锁文件，等待 Package Manager 完成解析。

**验证版本。** [SDK README](https://github.com/LuauFlow/LuauFlowUnity/tree/v0.2.0) 与下方含 ECS 的配置都显式指定 `com.unity.entities` 1.3.14。项目已有兼容版本时可保留原版本。安装后在 Package Manager 中确认各 LuauFlow 包的版本为 `0.2.0`。检查 `Packages/packages-lock.json`，各包的 `source` 应为 `git`，`hash` 应为同一[发布提交 `d2d7259`](https://github.com/LuauFlow/LuauFlowUnity/commit/d2d725916be9924261b5ba818e329ca74a447420)。将项目清单和锁文件一起纳入版本管理。

### Core

```json
{
  "dependencies": {
    "com.luauflow.core": "https://github.com/LuauFlow/LuauFlowUnity.git?path=/Packages/com.luauflow.core#v0.2.0"
  }
}
```

### Object

```json
{
  "dependencies": {
    "com.luauflow.core": "https://github.com/LuauFlow/LuauFlowUnity.git?path=/Packages/com.luauflow.core#v0.2.0",
    "com.luauflow.object": "https://github.com/LuauFlow/LuauFlowUnity.git?path=/Packages/com.luauflow.object#v0.2.0"
  }
}
```

### Entities

```json
{
  "dependencies": {
    "com.unity.entities": "1.3.14",
    "com.luauflow.core": "https://github.com/LuauFlow/LuauFlowUnity.git?path=/Packages/com.luauflow.core#v0.2.0",
    "com.luauflow.entities": "https://github.com/LuauFlow/LuauFlowUnity.git?path=/Packages/com.luauflow.entities#v0.2.0"
  }
}
```

### 混合

```json
{
  "dependencies": {
    "com.unity.entities": "1.3.14",
    "com.luauflow.core": "https://github.com/LuauFlow/LuauFlowUnity.git?path=/Packages/com.luauflow.core#v0.2.0",
    "com.luauflow.object": "https://github.com/LuauFlow/LuauFlowUnity.git?path=/Packages/com.luauflow.object#v0.2.0",
    "com.luauflow.entities": "https://github.com/LuauFlow/LuauFlowUnity.git?path=/Packages/com.luauflow.entities#v0.2.0"
  }
}
```

## 2. 脚本根与时钟

| 模块 | Editor | 桌面 Player |
| --- | --- | --- |
| `@game/main` | 项目 `Assets/StreamingAssets/LuauFlow/Scripts/Game/main.luau` | `StreamingAssets/LuauFlow/Scripts/Game/main.luau` |
| `@luauflow` | Core 包 [`Scripts~/LuauFlow`](https://github.com/LuauFlow/LuauFlowUnity/tree/v0.2.0/Packages/com.luauflow.core/Scripts~/LuauFlow) | `StreamingAssets/LuauFlow/PackageScripts/LuauFlow` |
| `@luauflow-gen` | Core 包 [`Scripts~/Generated`](https://github.com/LuauFlow/LuauFlowUnity/tree/v0.2.0/Packages/com.luauflow.core/Scripts~/Generated) | `StreamingAssets/LuauFlow/PackageScripts/Generated` |

`LuauFlowWorld.CreateScriptSource()` 通过 Package Manager 定位已安装的包。Player 构建阶段自动加入内置脚本。业务模块以 UTF-8 保存，require 使用正斜杠、省略扩展名。`DirectoryScriptSource` 仍可读取旧工程中并列的 Game、LuauFlow 和 Generated 目录。自定义资源系统可以实现 `ILuauFlowScriptSource.TryRead`，按传入的虚拟路径返回 UTF-8 字节。

`LuauFlowWorld.Start` 创建会话，检查 ABI、冻结已启用的协议并核对组合 SchemaHash，再在 Boot 前执行配置回调。Core 协议始终启用。`LfSchemas.Realtime` 提供下例的移动消息，可用按位或加上 `Presentation`。首版托管宿主只识别内置协议集合。

`v0.2.0` 支持在同一 Unity 会话中运行多个独立 Runtime。原有 `LuauFlowWorld.Start` 和 `Current` 使用默认键 0。每个 Runtime 只能有一个驱动者，同一实例内的 Object 与 ECS 共用时钟。独立实例的创建、策略和释放见[第 08 章](08-Runtime-Isolation-and-Extensibility.md)。Object 默认使用 `EnginePlayerLoop`，混合和 ECS 使用 `EcsSystemGroup`，锁步使用 `ExternalLogicFrame`。后两者须在配置回调中认领驱动，避免重复 Step。所有 VM 操作都在创建 Runtime 的 Unity 主线程完成。

## 3. 让一个方块移动两米

在空场景的原点创建一个 Cube。使用项目默认程序集，或让项目 asmdef 引用 `LuauFlow.Unity.Core` 和 `LuauFlow.Unity.Object`，保留对预编译 DLL 的引用。先创建[第 2 节](#2-脚本根与时钟)的 `main.luau`。

```luau
local boot = require("@luauflow/boot")
local LF = require("@luauflow/core")
local HFSM = require("@luauflow/hfsm")
local Scheduler = require("@luauflow/scheduler")
local Wire = require("@luauflow/wire")
local Core = require("@luauflow-gen/Core.buffer.gen")
local RT = require("@luauflow-gen/CoreRealtime.buffer.gen")

local function move(ctx, token)
    return RT.write_MoveTo(Wire.out, ctx.id, token, vector.create(2, 0, 0), 0.05, 1)
end

local function run(ctx)
    local result = Scheduler.runAction(ctx, move, nil)
    assert(result == Core.ActionResult.Succeeded)
end

HFSM.register(LF.name("Agent"), HFSM.define({
    name = "Agent", initial = "Go", stateNames = { "Go" },
    states = { Go = { run = run } },
}))
return boot
```

保存为 `Assets/MoveAgent.cs`，挂在 Cube 上。`RequireComponent` 自动添加 `LuauFlowAgent`。保留默认的 `Script Name = Agent` 和自动注册。

```csharp
using System.Collections.Generic;
using LuauFlow.Object;
using LuauFlow.Protocol.Core;
using LuauFlow.Protocol.CoreRealtime;
using LuauFlow.Runtime;
using LuauFlow.Unity.Core;
using LuauFlow.Unity.Object;
using UnityEngine;

[RequireComponent(typeof(LuauFlowAgent))]
public sealed class MoveAgent : MonoBehaviour, ILuauFlowIntentExecutor
{
    private LuauFlowRuntime world;
    private LuauFlowActionTicket pending;
    private Vector3 goal;

    void Start()
    {
        var options = new LuauFlowOptions(LuauFlowWorld.CreateScriptSource(), "@game/main")
        {
            Schemas = LfSchemas.Realtime,
            Log = LuauFlowWorld.Log
        };
        world = LuauFlowWorld.Start(options, LuauFlowAgent.Configure);
    }

    public void GetSupportedIntents(List<ushort> ids) => ids.Add(MoveTo.MessageId);

    public bool Execute(ulong handle, ILuauFlowObjectBinding binding, in LfMessageView msg,
        in LuauFlowActionTicket ticket, bool hasTicket)
    {
        if (!hasTicket || pending.IsValid || ticket.Handle != handle ||
            msg.MessageId != MoveTo.MessageId || !MoveTo.TryRead(msg.Payload, out var move))
            return false;
        goal = new Vector3(move.Goal.X, move.Goal.Y, move.Goal.Z);
        pending = ticket;
        return true;
    }

    void FixedUpdate()
    {
        if (!pending.IsValid) return;
        transform.position = Vector3.MoveTowards(transform.position, goal, 2f * Time.fixedDeltaTime);
        if (transform.position != goal) return;
        var ticket = pending;
        pending = default;
        LuauFlowAgent.Complete(ticket, ActionResult.Succeeded);
        Debug.Log("LF_AGENT_DONE");
    }

    public void CancelAction(ulong h, ILuauFlowObjectBinding b, uint token)
    {
        if (pending.Handle == h && pending.Token == token) pending = default;
    }

    public void OnEntityUnbinding(ulong h, ILuauFlowObjectBinding b) => pending = default;

    public void HandleRequestDespawn(ulong h, ILuauFlowObjectBinding b, byte reason) =>
        gameObject.SetActive(false);

    void OnDestroy()
    {
        if (world != null && LuauFlowWorld.Current == world) LuauFlowWorld.Shutdown();
    }
}
```

进入 Play Mode。方块沿 X 轴从 0 移到 2，约一秒后 Console 输出一次 `LF_AGENT_DONE`。下一逻辑步 Luau 的断言验证结果。此示例把引导和执行器放在同一对象上，只挂一次。多个角色应共用场景级的启动与关闭逻辑，角色只保留执行器与 Agent。

## 4. 意图、取消和回执

- 绑定前先挂好所有执行器。同一对象的多个执行器不能声明相同消息 ID。运行期间按实体和消息 ID 分发。
- `LfMessageView` 及其 Payload 仅在回调中有效。复制目标值和不可变票据，票据包含 RuntimeId、完整 Handle、Token 和 StartEpoch。拒绝受理时返回 `false`，宿主处理失败回执。受理后只报告一次终态。
- 状态退出触发的 `CancelAction` 按 Token 路由到原执行器，旧动作丧失完成资格。清理旧工作时保留同帧新动作。若项目另行处理 `StopMove`，应为仍有效的移动投递一次 `Cancelled`。
- 控制消息、模拟接管的异步动作都可能没有宿主票据。结合 `msg.HasAsyncToken`、`hasTicket` 和完成权判断，禁止给模拟接管的动作补发回执。解绑前停止工作、取消委托。`RequestDespawn` 由项目决定回池或删除。

## 5. ECS 与混合运行

使用 Entities 配置和相同的 `main.luau`，在新场景中将 `StartAgents.cs` 挂到一个空物体。若有自定义 asmdef，引用 `LuauFlow.Unity.Entities`、Core、Unity.Entities 和使用的 Collections、Burst 程序集。也可将 `LuauFlowAuthoring` 放入 SubScene 进行烘焙，替代手动生成。使用烘焙时由 SubScene 管理实体的创建和销毁，省略示例中 agent 的创建和清理。

```csharp
using LuauFlow.Protocol.CoreRealtime;
using LuauFlow.Runtime;
using LuauFlow.Unity.Core;
using LuauFlow.Unity.Entities;
using Unity.Collections;
using Unity.Entities;
using UnityEngine;

public sealed class StartAgents : MonoBehaviour
{
    private LuauFlowRuntime runtime;
    private World world;
    private Entity agent;

    void Start()
    {
        world = World.DefaultGameObjectInjectionWorld;
        var manager = world.EntityManager;
        var options = new LuauFlowOptions(LuauFlowWorld.CreateScriptSource(), "@game/main")
        {
            Driver = LuauFlowStepDriverMode.EcsSystemGroup
        };
        runtime = LuauFlowWorld.Start(options, rt =>
        {
            new LuauFlowEcsWorld(rt, manager, new[] { MoveTo.MessageId });
        });
        agent = manager.CreateEntity();
        manager.AddComponentData(agent, new LuauFlowPendingSpawn
        {
            ScriptName = new FixedString128Bytes("Agent")
        });
    }

    void OnDestroy()
    {
        if (world != null && world.IsCreated && agent != Entity.Null)
        {
            var manager = world.EntityManager;
            var host = LuauFlowEcsWorld.Active;
            if (host != null && host.Manager.Equals(manager)) host.Complete();
            if (manager.Exists(agent)) manager.DestroyEntity(agent);
        }
        if (runtime != null && LuauFlowWorld.Current == runtime) LuauFlowWorld.Shutdown();
    }
}
```

再添加 `AckSystem.cs`。这个最小测试只验证批量命令和回执链路，以立即成功模拟完成。正式执行器需要根据项目运动结果决定何时提交。下一固定步应看到 `LuauFlowEcsWorld.Active.Accepted` 增至 1。

```csharp
using LuauFlow.ECS;
using LuauFlow.Protocol.Core;
using LuauFlow.Unity.Entities;
using Unity.Burst;
using Unity.Collections;
using Unity.Entities;
using Unity.Jobs;

[BurstCompile]
public struct AckJob : IJob
{
    [ReadOnly] public NativeArray<IntentCommand> Input;
    public NativeQueue<EcsReceiptCandidate>.ParallelWriter Output;

    public void Execute()
    {
        foreach (var cmd in Input)
            if (cmd.Ticket.Token != 0)
                Output.Enqueue(new EcsReceiptCandidate(cmd.Key, cmd.Ticket, ActionResult.Succeeded));
    }
}

[UpdateInGroup(typeof(FixedStepSimulationSystemGroup))]
[UpdateAfter(typeof(LuauFlowStepSystem))]
public partial class AckSystem : SystemBase
{
    protected override void OnUpdate()
    {
        var host = LuauFlowEcsWorld.Active;
        if (host == null || !host.Manager.Equals(EntityManager)) return;
        Dependency = new AckJob {
            Input = host.Commands.AsArray(),
            Output = host.Receipts.AsParallelWriter()
        }.Schedule(Dependency);
        host.Register(Dependency);
    }
}
```

每个固定步先等待已登记的 Job，清理失效实体，生成新增实体，排空回执，再执行唯一一次 Step。项目系统在其后消费 `Commands` 和 `Payloads`。维持同一实体内的 Sequence 顺序，跨步工作需复制所需数据。Worker 只能操作 POD 与 Native 容器，候选回执保留 Index、Version 和原票据。主线程校验后提交，旧版本候选会被丢弃。

混合场景保留这一处启动。在创建 ECS World 的同一回调中调用 `LuauFlow.Unity.Object.LuauFlowAgent.Configure(rt)`。Object 执行器删去自己的启动和关闭代码。两类实体共用时钟，首版没有跨宿主迁移。 共享时钟驱动 Luau。MonoBehaviour.FixedUpdate 与 Entities 固定步组的执行频率可能不同。若需每步同步移动，由该组的项目系统按 ECS 步长更新 Object 的位置。

## 6. 查询、热重载和统计

以下注册代码放在 Start 的配置回调中，`rt` 为回调参数。假定项目在步间更新 visible 可见性表，回调期间只读。有效实体缺少快照时返回 Nil。零值和失效 ID 在进入托管回调前就会被拒绝。

```csharp
var visible = new System.Collections.Generic.Dictionary<ulong, bool>();
rt.RegisterQuery("isVisible", new[] { LfQueryKind.EntityId }, LfQueryKind.Bool,
    args => visible.TryGetValue(args[0].EntityId, out var seen)
        ? new LfQueryValue { Kind = LfQueryKind.Bool, Boolean = (byte)(seen ? 1 : 0) }
        : default, nullable: true);
```

Luau 通过 `LF.query.isVisible(ctx.id)` 同步调用。回调内禁止 Step、重入修改或销毁 Runtime。非确定性 Editor 会监听已存在的 Game 目录。手动重载可在主线程步间调用 `runtime.HotReload("@game/AI/Guard")` 并检查 `Status` 与 `Diagnostic`。协议变更要同步重新生成并重启。

在 `AfterStep` 或帧间调用 `runtime.TryGetStats(out var stats)`。旧库缺少统计入口或读取时机不合法会返回 false。`NativeStepNanoseconds` 表示最近一个已结束逻辑步的原生耗时，排除托管分发窗口。对累计的 `GCNanoseconds` 和 `AllocatedBytes` 取相邻快照差值。`VMBytes` 和 `PeakVMBytes` 是当前值和峰值。`LastManagedStepTicks` 包含 `LastDispatchTicks`，换算毫秒使用 `1000.0 / System.Diagnostics.Stopwatch.Frequency`，不要重复累加。

## 7. 确定性模拟

在一个独立启动流程中，用 [lockstep.luau](../../tests/fixtures/host/lockstep.luau) 作为 `Game/lockstep.luau`。沿用[第 3 节](#3-让一个方块移动两米)的 using，在一个启动方法中执行下列代码。示例没有表现壳，完成权归原生模拟。

```csharp
var options = LuauFlowOptions.CoreDeterministic(
    LuauFlowWorld.CreateScriptSource(), "@game/lockstep", 777);
options.FixedDtMs = 20;
options.Actions.Add(("Wave", 7, 60));
System.Func<uint, double, LfStepStatus> step = null;
var runtime = LuauFlowWorld.Start(options, rt => {
    step = LuauFlowWorld.ClaimDriver(rt);
    LuauFlowAgent.Configure(rt);
});
var visual = new List<ILuauFlowIntentExecutor>();
var a = LuauFlowAgent.Host.SpawnLogical("Agent", 1, 123, visual);
var b = LuauFlowAgent.Host.SpawnLogical("Agent", 0, 456, visual);
if (!runtime.SetPositionFixed(a, -4000, 2000, 500) ||
    !runtime.SetPositionFixed(b, 100, 200, 300) ||
    step(1, 0.020) != LfStepStatus.Ok ||
    !runtime.GetFrameHash(1, out var hash) ||
    !runtime.GetPositionFixed(b, out var x, out var y, out var z))
    throw new System.InvalidOperationException("Lockstep failed", runtime.LastError);
```

后续由外部时钟逐帧递增帧号，以固定的 20 ms 推进。结束时调用 `LuauFlowWorld.Shutdown()`。同一场匹配固定协议集合、名称驻留顺序、MatchSeed、实体生成种子、动作名称、8 位 ID 和整数 DurationMs。核对 `runtime.ActionCatalogHash`。定点坐标是乘以 10000 的有符号整数原值。外部输入指定生产者及单调序号。用 [Lockstep.cs](../../csharp/LuauFlow.Validation/Lockstep.cs) 对照 10,000 帧 Outbound 字节、Hash、位置和动作终态。

## 8. 构建与排错

- **Player 缺模块**。确认使用包脚本源及正确的大小写。检查 `StreamingAssets/LuauFlow/PackageScripts` 和 Game 目录。Core 的 `BuildPlayerProcessor` 注入脚本，`IUnityLinkerProcessor` 提供 [`Linker~/link.xml`](https://github.com/LuauFlow/LuauFlowUnity/blob/v0.2.0/Packages/com.luauflow.core/Linker~/link.xml)。Mono 和 IL2CPP High 使用相同脚本目录。无需在 Assets 下复制 SDK 或维护其裁剪文件。
- **找不到原生库或 ABI 不匹配**。检查 x86_64 平台设置，保留 Win64 的 `luauflow.dll` 或 Linux 的 `libluauflow.so`。移除项目内冲突的旧副本之前先确认所有权和备份。关闭占用库的 Editor 再更新。
- **未执行动作**。检查 Agent 脚本名、执行器能力、Runtime.State 和 LastError。出现 `World already started` 时，检查是否有多个引导重复启动默认实例，或重复使用同一个 `RuntimeKey`。避免同时安装同名嵌入包和 Git 包。
- **从 0.1.x 升级。** 在项目的 `Packages/manifest.json` 中将所有已安装 LuauFlow 包的 Git URL 同步改为 `#v0.2.0`。保留项目的其他依赖，待 Unity 解析后按第 1 节核对版本和提交。使用默认实例的项目可以保留原启动代码。
- **卸载。** 使用 `LuauFlowWorld.ShutdownAll()` 关闭所有实例，移除项目脚本与 asmdef 对适配器的引用，再依次移除可选宿主和 Core。保留项目自己的 Game 脚本。

## 9. 从源码同步与验证

仅安装 UPM 时无需编译。在工作区并列准备 [`LuauFlow/`](https://github.com/LuauFlow/LuauFlow) 和 [`LuauFlowWorkspace/LuauFlowUnity/`](https://github.com/LuauFlow/LuauFlowUnity/tree/v0.2.0) 两个仓库。使用 CMake 3.28+、C++20、Python、.NET 10 SDK 与 .NET 8 运行时。Windows 使用支持 MSVC ABI 的 x64 VS 开发者终端。下面从工作区根目录执行。

```sh
git clone https://github.com/LuauFlow/LuauFlow.git LuauFlow
git clone --branch v0.2.0 https://github.com/LuauFlow/LuauFlowUnity.git LuauFlowWorkspace/LuauFlowUnity
python LuauFlow/Tools/RunHostTests.py
python LuauFlow/Tools/SyncToUnity.py --copy --clean --target MyUnityProject
```

在空白目标工程中使用 `--source` 可替换托管 DLL，`--without-entities` 仅同步 Core 和 Object。`--bundle` 需要两平台原生库，并附带协议生成器和 Core YAML。维护 Unity SDK 仓库时可用 `--refresh-sdk` 更新与 Git 基线字节一致的受管依赖。普通项目同步会保护未托管和本地改过的文件。

Win64 先运行上述 [Host 测试](../../Tools/RunHostTests.py)生成本地基准，再运行 `python LuauFlow/Tools/RunUnityValidation.py --editor "<Unity.exe>" --version 6000.3.18f1 --git-ref v0.2.0`。Object 默认构建两个后端。添加 `--mixed` 验证 IL2CPP 混合场景。工具按同一提交取得隔离的 [Object 测试输入](https://github.com/LuauFlow/LuauFlowUnity/tree/v0.2.0/Packages/com.luauflow.object/Tests~) 和 [ECS 测试输入](https://github.com/LuauFlow/LuauFlowUnity/tree/v0.2.0/Packages/com.luauflow.entities/Tests~)。日志和测试工程保留在本地 build 目录。

[上一章 · 高级主题](06-Advanced-Topics.md) · [目录](../README.md) · [下一章 · Runtime 隔离与扩展](08-Runtime-Isolation-and-Extensibility.md)

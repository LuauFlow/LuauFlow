# 06 · Unity 接入

[English](../en/06-Unity-Integration.md) · **简体中文** · [目录](../README.md)

用 [Unity SDK v0.2.0](https://github.com/LuauFlow/LuauFlowUnity/tree/v0.2.0) 启动第一个世界，最快的路径是[安装 Core 和 Object](#object-install)，再让[一个方块移动两米](#object)。使用 Entities 的项目可以直接复用方块示例的 Luau 脚本，换成 [ECS 启动和回执系统](#ecs)。

[1 版本](#versions) · [2 安装](#install) · [3 配置](#world) · [4 Object](#object)

[5 回执](#receipts) · [6 Entities](#ecs) · [7 混合](#mixed-hosts) · [8 多实例](#instances)

[9 模拟](#simulation) · [10 工具](#tools) · [11 构建](#player) · [12 验证](#validation)

[13 排错](#troubleshooting)

<a name="versions"></a>

## 6.1 环境要求与版本兼容矩阵

| 用途 | 版本和范围 |
| --- | --- |
| 主验 | Unity 6000.3.18f1，Win64，Object 使用 Mono 和 IL2CPP High，混合宿主使用 IL2CPP High |
| 兼容 | 2022.3.14f1 验证 Core / Object 的 Mono 和 IL2CPP High |
| ECS | Unity Entities 1.3.14 要求至少 2022.3.20f1。下限来自依赖声明，实际 ECS 验证使用上述主验版本 |
| 运行库 | C# 9，.NET Standard 2.1，原生 ABI 1。Linux x64 验证共享库及托管加载。 |

<a name="install"></a>

## 6.2 Git UPM 安装与四种包组合

安装 Git，确认从 Unity 启动的进程能在 PATH 中找到它。打开项目 `Packages/manifest.json`，选下面一种组合，将条目合并进原有 `dependencies`。每种组合都要显式声明 Core。三个 Git URL 固定到同一标签。保留项目现有依赖和锁文件，等待 Package Manager 完成解析。

**验证版本。** [SDK README](https://github.com/LuauFlow/LuauFlowUnity/tree/v0.2.0) 与下方含 ECS 的配置都显式指定 `com.unity.entities` 1.3.14。项目已有兼容版本时可保留原版本。安装后在 Package Manager 中确认各 LuauFlow 包的版本为 `0.2.0`。检查 `Packages/packages-lock.json`，各包的 `source` 应为 `git`，`hash` 应为同一[发布提交 `d2d7259`](https://github.com/LuauFlow/LuauFlowUnity/commit/d2d725916be9924261b5ba818e329ca74a447420)。将项目清单和锁文件一起纳入版本管理。

[仅 Core](#core) · [GameObject](#object-install) · [仅 ECS](#entities) · [混合宿主](#混合)

### Core

```json
{
  "dependencies": {
    "com.luauflow.core": "https://github.com/LuauFlow/LuauFlowUnity.git?path=/Packages/com.luauflow.core#v0.2.0"
  }
}
```

<a name="object-install"></a>

### Core + Object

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

<a name="world"></a>

## 6.3 World 配置、脚本根与帧驱动

| 模块 | Editor | 桌面 Player |
| --- | --- | --- |
| `@game/main` | 项目 `Assets/StreamingAssets/LuauFlow/Scripts/Game/main.luau` | `StreamingAssets/LuauFlow/Scripts/Game/main.luau` |
| `@luauflow` | Core 包 [`Scripts~/LuauFlow`](https://github.com/LuauFlow/LuauFlowUnity/tree/v0.2.0/Packages/com.luauflow.core/Scripts~/LuauFlow) | `StreamingAssets/LuauFlow/PackageScripts/LuauFlow` |
| `@luauflow-gen` | Core 包 [`Scripts~/Generated`](https://github.com/LuauFlow/LuauFlowUnity/tree/v0.2.0/Packages/com.luauflow.core/Scripts~/Generated) | `StreamingAssets/LuauFlow/PackageScripts/Generated` |

`LuauFlowWorld.CreateScriptSource()` 通过 Package Manager 定位已安装的包。Player 构建阶段自动加入内置脚本。业务模块以 UTF-8 保存，require 使用正斜杠、省略扩展名。`DirectoryScriptSource` 仍可读取旧工程中并列的 Game、LuauFlow 和 Generated 目录。自定义资源系统可以实现 `ILuauFlowScriptSource.TryRead`，按传入的虚拟路径返回 UTF-8 字节。

`LuauFlowWorld.Start` 创建会话，检查 ABI、冻结已启用的协议并核对组合 SchemaHash，再在 Boot 前执行配置回调。Core 协议始终启用。`LfSchemas.Realtime` 提供下例的移动消息，可用按位或加上 `Presentation`。首版托管宿主只识别内置协议集合。

`LuauFlowWorld.Start` 与 `Current` 使用默认键 0。每个实例只有一个帧驱动者。纯 Object 采用 `EnginePlayerLoop`。ECS 或混合项目由 `LuauFlowEcsWorld` 在配置回调中认领 `EcsSystemGroup` 驱动，外部时钟调用 `ClaimDriver` 认领 `ExternalLogicFrame`。所有 VM 调用都在创建实例的 Unity 主线程执行。需要独立步长或脚本根时[创建另一个实例](#instances)。

也可以在 Project 窗口选择 **Create → LuauFlow → World settings** 创建 [LuauFlowSettings](https://github.com/LuauFlow/LuauFlowUnity/blob/v0.2.0/Packages/com.luauflow.core/Runtime/LuauFlowSettings.cs) 资产。设置 Entry Module、Schemas 和 Driver，将它拖到引导组件的序列化字段 `settings`。使用 `var options = settings.Options();` 替换下例的选项构造，仍由项目在启动方法中调用 `Start` 一次。

<a name="object"></a>

## 6.4 Object 示例 · 让一个方块移动两米

在空场景的原点创建一个 Cube。使用项目默认程序集，或让项目 asmdef 引用 `LuauFlow.Unity.Core` 和 `LuauFlow.Unity.Object`，保留对预编译 DLL 的引用。先创建[脚本根表](#world)的 `main.luau`。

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

<a name="receipts"></a>

## 6.5 意图执行、取消与回执

- 绑定前先挂好所有执行器。同一对象的多个执行器不能声明相同消息 ID。运行期间按实体和消息 ID 分发。
- `LfMessageView` 及其 Payload 仅在回调中有效。复制目标值和不可变票据，票据包含 RuntimeId、完整 Handle、Token 和 StartEpoch。拒绝受理时返回 `false`，宿主处理失败回执。受理后只报告一次终态。
- 状态退出触发的 `CancelAction` 按 Token 路由到原执行器，旧动作丧失完成资格。清理旧工作时保留同帧新动作。若项目另行处理 `StopMove`，应为仍有效的移动投递一次 `Cancelled`。
- 控制消息、模拟接管的异步动作都可能没有宿主票据。结合 `msg.HasAsyncToken`、`hasTicket` 和完成权判断，禁止给模拟接管的动作补发回执。解绑前停止工作、取消委托。`RequestDespawn` 由项目决定回池或删除。

<a name="ecs"></a>

## 6.6 Entities、Authoring 与 Burst Job

采用 [Entities 组合](#entities)。只需复用[方块示例](#object)的 `main.luau`。创建空场景，将 `StartAgents.cs` 挂到一个空 GameObject。自定义 asmdef 引用 `LuauFlow.Unity.Entities`、`LuauFlow.Unity.Core`、`Unity.Entities`、`Unity.Collections` 和 `Unity.Burst`。也可以在 SubScene 中烘焙 `LuauFlowAuthoring`，填写 Script Name、Runtime Key 和 Spawn Flags。使用烘焙方式时，移除以下手动生成和销毁 `agent` 的代码，由 SubScene 管理实体生命周期。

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

<a name="mixed-hosts"></a>

## 6.7 Object 与 ECS 共用逻辑时钟

采用[混合组合](#混合)，让 `StartAgents` 成为唯一引导。保留 `MoveAgent` 的动作处理，移除它的 World 启动与关闭逻辑。在 `StartAgents.Start` 中将调用 `LuauFlowWorld.Start` 的部分替换为下列片段。

```csharp
runtime = LuauFlowWorld.Start(options, rt =>
{
    LuauFlow.Unity.Object.LuauFlowAgent.Configure(rt);
    new LuauFlowEcsWorld(rt, manager, new[] { MoveTo.MessageId });
});
```

两类实体共用一个 `EcsSystemGroup` 逻辑时钟。不要再单独推进 Object。`MonoBehaviour.FixedUpdate` 和 Entities 固定步组的执行频率可能不同。需要逐步对齐位置时，从该组的项目系统按其步长更新 Object。

<a name="instances"></a>

## 6.8 创建、绑定与释放多个 Runtime

先按[Object 示例](#object)启动默认世界。以下辅助类需要 Core 和 Object。调用 `var context = Simulations.StartSecond(LuauFlowWorld.ScriptRoot);` 启动第二个世界，或传入另一个包含 `Game/main.luau` 的根目录。两个实例可以使用同名模块，各自加载。

```csharp
using LuauFlow.Runtime;
using LuauFlow.Unity.Core;
using LuauFlow.Unity.Object;

public static class Simulations
{
    public static LuauFlowWorldContext StartSecond(string scriptsRoot)
    {
        var options = new LuauFlowOptions(
            LuauFlowWorld.CreateScriptSource(scriptsRoot), "@game/main")
        {
            Policy = new LfRuntimePolicy
            {
                Modules = new[] { "@game/", "@luauflow/", "@luauflow-gen/" },
                Load = LfScriptLoadPolicy.SourceOnly,
                Limits = new LfRuntimeLimits
                {
                    MaxEntities = 256,
                    MaxModuleBytes = 1024 * 1024,
                    MaxRequireDepth = 32
                }
            }
        };
        return LuauFlowWorld.Create(7, options, LuauFlowAgent.Configure);
    }
}
```

在 GameObject 激活前，把第二组 `LuauFlowAgent.RuntimeKey` 设为 7。`LuauFlowWorld.Current`、`LuauFlowAgent.Host` 和 `LuauFlowEcsWorld.Active` 始终指向键 0。用 `LuauFlowWorld.Get(7)`、`LuauFlowAgent.GetHost(7)` 和 `LuauFlowEcsWorld.Find(manager, 7)` 查找另一组。通过返回上下文的 `BeforeStep`、`AfterStep` 和 `Current.OnRuntimeUnavailable` 订阅本实例事件。自定义 VFS 可自行在 Owner 线程发起热重载。

纯 Object 使用 `EnginePlayerLoop`。混合实例设为 `EcsSystemGroup`，在同一个配置回调中同时调用 `LuauFlowAgent.Configure(runtime)` 并创建 `LuauFlowEcsWorld`。给 Authoring 也配置相同的键。每个实例有自己的 Commands、Payloads、Receipts 和 Job 依赖。先完成上一批 Job，再清理、生成、排空回执、推进和派发。Worker 只提交候选回执。外部时钟在配置期使用 `LuauFlowWorld.ClaimDriver(runtime)` 认领一次。

调用 `context.Reboot()` 后原托管驱动凭据继续有效，旧实体与票据全部失效。`LuauFlowWorld.Destroy(7)` 只结束该实例。`Shutdown()` 只处理键 0，退出播放时使用 `ShutdownAll()`。

设置实例键时应先停用 GameObject，解绑后再改键。静态 `LuauFlowWorld.AfterStep` 仅对应默认实例。多实例使用各自的 `context.AfterStep`。访问规则和资源预算见[高级主题](07-Advanced-Topics.md#modules)。

<a name="simulation"></a>

## 6.9 同步查询与确定性模拟

### 同步查询

以下注册代码放在 Start 的配置回调中，`rt` 为回调参数。假定项目在步间更新 visible 可见性表，回调期间只读。有效实体缺少快照时返回 Nil。零值和失效 ID 在进入托管回调前就会被拒绝。

```csharp
var visible = new System.Collections.Generic.Dictionary<ulong, bool>();
rt.RegisterQuery("isVisible", new[] { LfQueryKind.EntityId }, LfQueryKind.Bool,
    args => visible.TryGetValue(args[0].EntityId, out var seen)
        ? new LfQueryValue { Kind = LfQueryKind.Bool, Boolean = (byte)(seen ? 1 : 0) }
        : default, nullable: true);
```

在 Luau 中调用 `LF.query.isVisible(ctx.id)`。查询只读取上一次准备好的快照。回调期间禁止推进、修改和销毁 Runtime。

### 外部时钟与定点移动

在一个独立启动流程中，用 [lockstep.luau](../../tests/fixtures/host/lockstep.luau) 作为 `Game/lockstep.luau`。沿用[Object 示例](#object)的 using，在一个启动方法中执行下列代码。示例没有表现壳，完成权归原生模拟。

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

跨端对账还要匹配组合 SchemaHash 和 PolicyHash，详见[确定性与回放](07-Advanced-Topics.md#determinism)。

<a name="tools"></a>

## 6.10 Unity 开发工具链

### 在 Play Mode 更新脚本

1. 使用 [UnityScriptSource](https://github.com/LuauFlow/LuauFlowUnity/blob/v0.2.0/Packages/com.luauflow.core/Runtime/UnityScriptSource.cs) 时，启动前建好 `Scripts/Game`。Editor 通过 Package Manager 定位包内模块。非确定性实例递归监听各自的 Game 目录。使用 `DirectoryScriptSource` 时监听其根目录。
2. 修改一个已由入口加载的 `.luau` 模块并保存。创建、修改、重命名事件先入队，[World](https://github.com/LuauFlow/LuauFlowUnity/blob/v0.2.0/Packages/com.luauflow.core/Runtime/LuauFlowWorld.cs) 在下一次 Step 前处理当前世代的变更。重载失败时在 Console 检查诊断，修正后再保存。协议布局变化需重新生成并重启。
3. 自定义脚本源可在主线程步间手动重载。下列片段假设实例 7 已加载 `Game/AI/Guard.luau`，使用了方块示例的命名空间。

```csharp
var rt = LuauFlowWorld.Get(7)?.Current;
if (rt != null)
{
    var result = rt.HotReload("@game/AI/Guard");
    if (result.Status != 0) Debug.LogWarning(result.Diagnostic);
    else Debug.Log($"Reloaded {result.Count}, migrated {result.MigratedEntities}");
}
```

`result.Status` 为 `0` 表示成功，`1` 表示重载失败，`2` 表示当前状态不允许，`3` 表示确定性执行禁用重载，`4` 表示需要重启。非零时查看 `Diagnostic`，避免在派发中重复调用。

### 按实例读取统计与故障

在 `AfterStep` 或帧间调用 `runtime.TryGetStats(out var stats)`。旧库缺少统计入口或读取时机不合法会返回 false。`NativeStepNanoseconds` 表示最近一个已结束逻辑步的原生耗时，排除托管分发窗口。对累计的 `GCNanoseconds` 和 `AllocatedBytes` 取相邻快照差值。`VMBytes` 和 `PeakVMBytes` 是当前值和峰值。`LastManagedStepTicks` 包含 `LastDispatchTicks`，换算毫秒使用 `1000.0 / System.Diagnostics.Stopwatch.Frequency`，不要重复累加。

从 `LuauFlowWorld.Get(key)?.Current` 取得目标实例。下面是按需执行的诊断方法，可放在引导组件中。遇到逻辑故障时，先读取故障快照再决定是否重启。

```csharp
static void InspectWorld(uint key)
{
    var rt = LuauFlowWorld.Get(key)?.Current;
    if (rt == null) return;
    if (rt.TryGetStats(out var stats))
        Debug.Log($"World {key} VM {stats.VMBytes} B, native {stats.NativeStepNanoseconds} ns");
    if (rt.TryGetResourceStats(out var limits))
        Debug.Log($"Entities {limits.Entities.Current}, peak {limits.Entities.Peak}, denied intents {limits.IntentDenials}");
    if (rt.TryGetFaultInfo(out var fault) && fault.Kind != LfFaultKind.None)
        Debug.LogError($"World {key}/{fault.RuntimeId} frame {fault.FrameIndex} {fault.Phase} {fault.Text}");
}
```

诊断日志会分配字符串。做稳态测量时只记录数值，在采样结束后格式化。ECS 的 `LastDrainTicks` 表示回执排空，`LastWaitTicks` 表示主线程等待 Job。

<a name="player"></a>

## 6.11 Player 构建与 IL2CPP 裁剪

1. 先在 Editor 运行示例，确认 `@game/main` 和内置别名都能加载。在 Windows 选择 x86_64 Player，按项目选择 Mono 或 IL2CPP。要复现裁剪验证，选择 IL2CPP 和 Managed Stripping Level **High**。
2. [LuauFlowBuildProcessor](https://github.com/LuauFlow/LuauFlowUnity/blob/v0.2.0/Packages/com.luauflow.core/Editor/LuauFlowBuildProcessor.cs) 继承 `BuildPlayerProcessor`，用 `AddAdditionalPathToStreamingAssets` 将 `Scripts~/LuauFlow` 和 `Scripts~/Generated` 下的 `.luau` 文件加入 Player。业务脚本由项目的 StreamingAssets 提供。
3. 同一扩展通过 `IUnityLinkerProcessor` 提供 [Linker~/link.xml](https://github.com/LuauFlow/LuauFlowUnity/blob/v0.2.0/Packages/com.luauflow.core/Linker~/link.xml)。无需向项目 Assets 写入 SDK 文件。
4. 在构建目录按[脚本根表](#world)检查两套目录和 Win64 原生库。运行 Player，方块示例抵达目标后应记录 `LF_AGENT_DONE`。

<a name="validation"></a>

## 6.12 源码同步与自动化验证

仅安装 UPM 时无需编译。在工作区并列准备 [`LuauFlow/`](https://github.com/LuauFlow/LuauFlow) 和 [`LuauFlowWorkspace/LuauFlowUnity/`](https://github.com/LuauFlow/LuauFlowUnity/tree/v0.2.0) 两个仓库。使用 CMake 3.28+、C++20、Python、.NET 10 SDK 与 .NET 8 运行时。Windows 使用支持 MSVC ABI 的 x64 VS 开发者终端。下面从工作区根目录执行。

```sh
git clone https://github.com/LuauFlow/LuauFlow.git LuauFlow
git clone --branch v0.2.0 https://github.com/LuauFlow/LuauFlowUnity.git LuauFlowWorkspace/LuauFlowUnity
python LuauFlow/Tools/RunHostTests.py
python LuauFlow/Tools/SyncToUnity.py --copy --clean --target MyUnityProject
```

在空白目标工程中使用 `--source` 可替换托管 DLL，`--without-entities` 仅同步 Core 和 Object。`--bundle` 需要两平台原生库，并附带协议生成器和 Core YAML。维护 Unity SDK 仓库时可用 `--refresh-sdk` 更新与 Git 基线字节一致的受管依赖。普通项目同步会保护未托管和本地改过的文件。

开发时用 [SyncToUnity.py](../../Tools/SyncToUnity.py) 的 `--target` 指向独立工程，CI 用 `--copy --clean`。同一项目请选择 Git UPM 或嵌入包中的一种来源。

先在 Win64 执行上面的 [RunHostTests.py](../../Tools/RunHostTests.py) 生成本地基准。把下面的 Editor 路径改为本机实际位置。[RunUnityValidation.py](../../Tools/RunUnityValidation.py) 为每次运行创建独立工程，按标签取回 [Object 测试输入](https://github.com/LuauFlow/LuauFlowUnity/tree/v0.2.0/Packages/com.luauflow.object/Tests~) 和 [ECS 测试输入](https://github.com/LuauFlow/LuauFlowUnity/tree/v0.2.0/Packages/com.luauflow.entities/Tests~)。

```powershell
$editor = "C:/Program Files/Unity/Hub/Editor/6000.3.18f1/Editor/Unity.exe"
python LuauFlow/Tools/RunUnityValidation.py --editor "$editor" --version 6000.3.18f1 --git-ref v0.2.0
python LuauFlow/Tools/RunUnityValidation.py --editor "$editor" --version 6000.3.18f1 --git-ref v0.2.0 --mixed
```

第一条验证命令默认覆盖 Object 的 Mono 和 IL2CPP。第二条以 IL2CPP High 验证混合宿主。2022.3.14f1 只运行第一条，并同时替换路径和版本参数。源码模式 `--source` 与 `--git-ref` 互斥。核对 `LF_GIT`、`LF_BUILD Succeeded` 和 `LF_PLAYER_PASS`，按运行目录查看 `build/ValidationReports` 中的 Build.log 与 Player.log。

<a name="troubleshooting"></a>

## 6.13 常见问题、升级与卸载

- **Player 缺模块**。核对别名、大小写及[构建输出](#player)，确认项目维护的是 `Scripts/Game`。
- **找不到原生库或 ABI 不匹配**。检查 x86_64 平台设置，保留 Win64 的 `luauflow.dll` 或 Linux 的 `libluauflow.so`。移除项目内冲突的旧副本之前先确认所有权和备份。关闭占用库的 Editor 再更新。
- **未执行动作**。检查 Agent 脚本名、执行器能力、Runtime.State 和 LastError。出现 `World already started or transitioning` 时，检查是否有多个引导重复启动默认实例，或重复使用同一个 `RuntimeKey`。避免同时安装同名嵌入包和 Git 包。
- **从 0.1.x 升级。** 在项目的 `Packages/manifest.json` 中将所有已安装 LuauFlow 包的 Git URL 同步改为 `#v0.2.0`。保留项目的其他依赖，待 Unity 解析后按[安装步骤](#install)核对版本和提交。使用默认实例的项目可以保留原启动代码。
- **卸载。** 使用 `LuauFlowWorld.ShutdownAll()` 关闭所有实例，移除项目脚本与 asmdef 对适配器的引用，再依次移除可选宿主和 Core。保留项目自己的 Game 脚本。

---

[上一章 · Unreal Engine 接入](05-UE-Integration.md) · [目录](../README.md) · [下一章 · 高级主题](07-Advanced-Topics.md)

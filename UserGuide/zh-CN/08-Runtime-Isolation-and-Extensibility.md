# 08 · Runtime 隔离与扩展

[English](../en/08-Runtime-Isolation-and-Extensibility.md) · **简体中文** · [目录](../README.md)

## 选择边界

假设同一引擎世界需要同时模拟两间房间。两间房间可以共用同一份脚本文件，但各自有独立的模块缓存、VM、名称表、动作目录、查询、时钟、资源配额和故障状态。把需要共享黑板或同一套动作完成权的实体放在同一 Runtime。需要独立重启、不同访问规则或不同时间步时，创建第二个 Runtime。

按[第 07 章](07-Unity-Integration.md)安装 [Unity SDK `v0.2.0`](https://github.com/LuauFlow/LuauFlowUnity/tree/v0.2.0)，即可使用本章的多实例、访问策略和资源配额。下方示例需要 Core 和 Object。包内已配套提供原生库、托管程序集和引擎适配器。自行构建时保持三者版本一致。旧版原生库支持默认路径，显式请求缺失的能力会失败。

| 标识 | 使用场合 |
|---|---|
| `RuntimeKey` | 宿主使用的 uint32 逻辑键。0 为默认实例，查找不存在的显式键会失败。 |
| `RuntimeId` | 本机一次启动的世代。重启后改变，不能写入网络身份或持久化逻辑键。 |
| `RuntimeEntityRef` | RuntimeId 与完整 Handle 的组合。跨实例管理时用它校验归属。 |
| `ActionTicket` | 回执始终使用派发时收到的不可变凭据。不得根据当前绑定重建票据。 |

## 在 Unity 中启动第二个 Object 世界

先按[第 07 章](07-Unity-Integration.md)准备默认世界。将下面的方法放到引用 Core 和 Object 的项目程序集。传入含 `Game/main.luau` 的脚本目录，调用一次 `Simulations.StartSecond(scriptsRoot)`。两个世界可以用同名入口。包仍提供框架和生成协议。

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

## C++ 和 UE

在注册脚本根与协议后、Boot 前调用下面的辅助函数。检查返回值，失败时停止启动。白名单在配置时复制。原生回调的 `UserData` 及其指向的宿主对象须持续有效。

```cpp
#include "luauflow/runtime.hpp"

bool Configure(lf::Runtime& room)
{
    const char* roots[] = {"@game/", "@luauflow/", "@luauflow-gen/"};
    lf::RuntimePolicy policy;
    policy.Load = lf::ScriptLoadPolicy::SourceOnly;
    policy.RestrictModules = true;
    policy.Modules = roots;
    policy.Limits.MaxEntities = 256;
    policy.Limits.MaxQueriesPerStep = 128;
    return room.SetPolicy(policy);
}
```

UE 从 `World->GetSubsystem<ULuauFlowSubsystem>()` 取得注册表。`CreateRuntime(7)` 创建未启动的上下文。对返回值注册 `OnConfigureRuntimeDelegate`，在 `FLuauFlowRuntimeBootContext` 调用 `SetPolicy`，再用该上下文的 `BootWithConfig` 启动。原默认实例委托不会自动应用到其他键。通过 `FindRuntime(7)`、`RestartRuntime(7)`、`DestroyRuntime(7)` 管理它。

- 给组件、Virtual Binding、Mass Trait 配置相同的键。GAS 通过所属 Actor 查找实例。Mass 访问权限在处理图级别冻结，动态新增实例不能增加已冻结的 Fragment 权限。
- 在 GT 且 Mass 处理作用域外重置和销毁。生产者未完成时保留旧绑定，等到合法栅栏后重试。同一宿主换实例前先解绑再创建。Actor 与 Mass 的 `Rebind` 仅允许同实例交接。
- 在 PIE 控制台设置 `luauflow.PIEInstance 0` 和 `luauflow.RuntimeKey 7` 后再调试、导出或热重载。PIE 选择值 `-1` 允许所有符合条件的世界，DAP 只连接其中一个。多世界调试请显式指定 PIE 编号。

## 策略、预算及故障处理

| 接口 | 契约 |
|---|---|
| `Modules` 与 `CheckModule` | 规范化后、查询缓存前检查。路径精确匹配，目录以 `/` 结尾。入口和依赖都要授权。同一 VM 内脚本互信。 |
| `Queries` 与 `Intents` | C++ 显式设置对应 `Restrict*` 开关。C# 的 `null` 使用默认行为，空数组拒绝此类可选能力。查询使用注册名称，意图使用消息 ID。 |
| `AuthorizeIntent` | 宿主只能在回调中读取主体和已解析的借用 Payload。原生返回 1 允许、0 拒绝、负值表示错误。拒绝的有效异步动作结算一次 Failed。有效 CancelAction 仍会送达。 |
| `Load` 与 `ValidateScript` | Legacy 沿用宿主，SourceOnly 只读源码。VerifiedBytecodeOnly 和 PreferVerifiedBytecode 都要求可信校验。扩展读取器 `ILuauFlowScriptSourceEx.Read` 明确区分 Found、Missing、Error。仅优先模式下的 Missing 允许回退，校验失败禁止降级。 |
| `Limits` | 新增上限 0 表示不额外限制。执行安全点按启动、重载、逻辑步分别计量。模块字节数、模块总数、依赖深度、实体、查询、双向消息和名称驻留各自限额。VFS 须在分配前检查自身读取大小。 |

确定性实例只使用可复现规则。禁止动态授权。外部静态加载规则须提供一致的 `RulesHash`。每端比较 Schema、ActionCatalog 和 Policy 三个 Hash，并保持脚本、种子、输入顺序与步长一致。确定性暂存业务事件整批超过剩余额度时整批拒绝，避免 Worker 分片改变结果。终态和生命周期单独保障。旧回放仅用于兼容默认策略。

用 `TryGetResourceStats` 查看当前用量、峰值、拒绝次数及首次触发帧。启动失败或出站超限后读取 `TryGetFaultInfo`，保留首个故障的阶段、帧号、限制和诊断文本。停止新任务，结束借用窗口，完成本实例的线程工作并撤销委托。由项目决定何时重启。跨实例事件只复制必要值，在接收方下一合法帧边界投递。禁止在 Step 或反向回调内推进其他实例。

原生集成参见 [policy.hpp](../../include/luauflow/policy.hpp) 和 [C ABI](../../include/luauflow/c_api.h)。使用 `lf_get_runtime_features` 探测扩展，按头文件填写新增结构的 Size 和 Version。现有 ABI 1、WireVersion 1、Handle 及票据布局保持兼容。

[上一章 · Unity 接入](07-Unity-Integration.md) · [目录](../README.md)

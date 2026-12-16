# 07 · 高级主题

[English](../en/07-Advanced-Topics.md) · **简体中文** · [目录](../README.md)

在[协议与代码生成](03-Getting-Started.md#protocols)的基础上，本章说明宿主怎样驱动 Runtime、设置访问边界并验证回放。引擎的实例创建和组件绑定分别见 [Unreal Engine](05-UE-Integration.md#instances) 和 [Unity](06-Unity-Integration.md#instances)。

[1 嵌入](#embedding) · [2 公式](#numeric) · [3 Watchdog](#watchdog) · [4 隔离](#isolation)

[5 身份](#identity) · [6 模块](#modules) · [7 意图](#intents) · [8 脚本](#scripts)

[9 配额](#limits) · [10 恢复](#recovery) · [11 完成权](#authority) · [12 回放](#determinism)

<a name="embedding"></a>

## 7.1 自定义 C++ 引擎嵌入与 C ABI

`LuauFlow/` 不依赖 Unreal Engine，可通过 [CMake](../../CMakeLists.txt) 直接嵌入任意 C++20 引擎，或通过 [`include/luauflow/c_api.h`](../../include/luauflow/c_api.h) 暴露给 C / Rust / C#（P/Invoke）。

### C ABI 最小步进循环

共享库目标 `LuauFlowCShared` 生成 `luauflow.dll` 或 `libluauflow.so`。以下函数片段在 Owner 线程执行，调用方提供脚本读取和日志回调。读取器处理 `@game`、`@luauflow` 和 `@luauflow-gen`。Boot 前应与自身生成的组合 Hash 核对。完整 VFS 与回放见 [test_c_shared.cpp](../../tests/test_c_shared.cpp)。

```c
#include "luauflow/c_api.h"

void run_frame(LfVfsReadFn read_script, LfLogFn log, uint64_t expectedSchemaHash)
{
    if (lf_get_abi_version() != 1) return;
    LfRuntimeConfigC cfg;
    lf_runtime_config_init(&cfg);
    cfg.ReadScript = read_script;
    cfg.Log = log;
    cfg.EntryModule = "@game/main";
    LfRuntime* rt = lf_runtime_create(&cfg);
    if (!rt) return;
    uint64_t hash = 0;
    if (lf_runtime_register_script_root(rt, "game", "Scripts/Game") == 0 &&
        lf_runtime_register_core_schemas(rt, LF_CORE_SCHEMA_REALTIME) == 0 &&
        lf_runtime_finalize_schemas(rt, &hash) == 0 &&
        hash == expectedSchemaHash && lf_runtime_boot(rt) == 0) {
        LfNameId script = lf_intern_name(rt, "Agent");
        LfHandle h = lf_entity_create(rt, 1, script, 0, 0);
        if (h && lf_runtime_begin_step(rt, 1.0 / 60.0, 1) == 0) {
            LfBufferSlice out;
            if (lf_outbound_view(rt, &out) == 0) {
                /* Dispatch out.Data[0..out.Size) and acquire tickets here. */
            }
            lf_runtime_end_step(rt);
        }
        if (h) lf_entity_try_destroy(rt, h, 0);
    }
    lf_runtime_destroy(rt);
}
```

每次 BeginStep 成功后，即使派发失败也要调用 EndStep。在释放视图前按消息索引获取票据。`lf_runtime_get_stats` 仅在 Owner 线程步间读取。查询、VFS、释放、校验和日志回调均不得重入 Runtime。

原生集成参见 [policy.hpp](../../include/luauflow/policy.hpp) 和 [C ABI](../../include/luauflow/c_api.h)。使用 `lf_get_runtime_features` 探测扩展，按头文件填写新增结构的 Size 和 Version。现有 ABI 1、WireVersion 1、Handle 及票据布局保持兼容。

<a name="numeric"></a>

## 7.2 同步数值公式求值

非确定性权威宿主可以在 `Idle` 或 `lf_runtime_step_with_callback` 的 `Dispatching` 窗口计算纯数值公式。下例从已注册脚本根和协议、尚未 Boot 的 `rt` 开始，替换上节的启动步骤。公式的输入顺序和个数必须与注册时一致。

```c
LfNumericFormulaHandle damageFormula;
if (lf_runtime_configure_numeric_eval(rt, 1, 10000, 65536) == LF_NUMERIC_OK &&
    lf_runtime_register_numeric_formula(rt, "@game/Formulas/Damage.luau",
        3, 0, &damageFormula) == LF_NUMERIC_OK &&
    lf_runtime_boot(rt) == 0) {
    const double inputs[3] = { 50.0, 20.0, 30.0 };
    double result = 0.0;
    if (lf_runtime_evaluate_numeric(rt, damageFormula, inputs, 3, &result) == LF_NUMERIC_OK) {
        // 使用校验通过的有限数值结果
    }
}
```

公式线程只能访问受限的只读环境，有独立的安全点预算。求值失败时由宿主采用兜底结果。参见[脚本编写](04-Luau-Scripting.md)和 [UE GAS 接入](05-UE-Integration.md#gas)。

<a name="watchdog"></a>

## 7.3 Watchdog、执行预算与加载耗时

脚本冷启动和首批实体激活各有独立预算。可以通过 `lf::RuntimeConfig` 单独调整耗时较长的阶段。

| 阶段 | 字段 | 默认值 | 计时范围 |
| --- | --- | --- | --- |
| Boot | `BootWatchdogMs` | 2000 ms | 从加载入口模块及其依赖到创建 Step 协程 |
| HotReload | `HotReloadWatchdogMs` | 1000 ms | 从开始候选事务到 `prepareReload` 完成 |
| FirstStep | `FirstStepWatchdogMs` | 继承 `WatchdogMs` | Boot 或 Reboot 后实际执行的首个逻辑帧 |
| Step | `WatchdogMs` | 50 ms | 后续每个逻辑帧 |

`WatchdogMs = 0` 会关闭所有阶段的墙钟超时保护。主开关为正值时，其他字段设为零只关闭对应阶段。`FirstStepWatchdogMs` 留空时继承常规帧预算。确定性执行使用指令预算，同步数值求值使用独立的安全点预算。

整条递归 `require` 链共享一个截止时间。Luau 在 VM 安全点检查超时，加载器还会在原生操作之间和接受加载结果前检查。阻塞中的原生调用必须先返回，加载器才能处理超时。Boot 超时后 Runtime 进入 `Faulted`。热重载超时会在提交前中止候选事务，保留原模块、黑板和在途动作。提交与回滚都在准备阶段的计时范围之外执行。

首帧资格与宿主传入的帧号无关。被拒绝的调用不消耗首帧资格，热重载不重置资格，调试器暂停期间保留剩余时间。子协程超时后，调度器有一次受限的恢复窗口用于隔离出错实体。主 Step 协程超时会使 Runtime 进入 `Faulted`。

**C 接入。** `LfRuntimeConfigC` 保持原有布局和 `WatchdogMs` 字段。若需给首帧 1000 ms，可在所有者线程创建 `rt` 后、调用 `lf_runtime_boot` 前执行以下配置。

```c
int32_t status = lf_runtime_configure_watchdogs(rt, 2000, 1000, 1000);
```

后三个参数依次设置 Boot、HotReload 和 FirstStep 的毫秒预算。成功返回 `0`，拒绝返回 `-1`。处于 `Faulted` 时也可重新配置，运行中或重入时会拒绝。省略调用即可沿用三个阶段的默认值。

**C++ 诊断。** `Runtime::GetBootTimings()` 和 `Runtime::GetHotReloadTimings()` 返回最近一次加载的 `ModuleLoadTimings` 快照，失败时也可读取。`BudgetMs` 和 `ElapsedMs` 对应整个阶段。`ReadMs`、`CompileMs`、`LoadMs`、`CodegenMs`、`ExecuteMs` 依次记录文件读取、源码编译、字节码加载与线程准备、原生代码生成、模块顶层执行的独占耗时。父模块会扣除嵌套依赖的耗时。阶段总耗时还包含其他开销，可能大于各项之和。命中缓存的导入不重复计入 `ModuleCount`。

`TimedOut` 为真时，`TimeoutModule` 记录检测到超时时正在处理的模块，当前没有活动模块时留空。定位耗时最高的模块请看 `SlowestModule` 和 `SlowestModuleMs`。重载失败详情见 `HotReloadResult::Diagnostics`。`Runtime::GetStats()` 中的 `FirstStepWatchdogMs` 和 `LastStepWatchdogMs` 分别记录首帧和最近一帧实际使用的预算。

若要按 VM 安全点计量执行量，见[资源配额](#limits)。引擎内的排查步骤见 [UE 编辑器工具链](05-UE-Integration.md#tools)与 [Unity 开发工具链](06-Unity-Integration.md#tools)。

<a name="isolation"></a>

## 7.4 多 Runtime 架构与信任边界

假设同一引擎世界需要同时模拟两间房间。两间房间可以共用同一份脚本文件，但各自有独立的模块缓存、VM、名称表、动作目录、查询、时钟、资源配额和故障状态。把需要共享黑板或同一套动作完成权的实体放在同一 Runtime。需要独立重启、不同访问规则或不同时间步时，创建第二个 Runtime。

每个 Runtime 使用独立的 Luau VM。同一 VM 内的脚本互信，模块限制控制依赖的可见性。把需要隔离的逻辑放入不同的 Runtime，跨实例事件只复制必要的值，在接收方下一个合法帧边界投递。

每个实例只发放一份驱动凭据。Owner 线程串行推进实例，同一阶段按 RuntimeKey 升序执行。禁止在 Step 或反向回调中递归推进其他实例。某个实例暂停或故障时，其他实例可继续使用各自的帧号和步长。

<a name="identity"></a>

## 7.5 RuntimeKey、RuntimeId、Handle 与票据世代

| 标识 | 使用场合 |
|---|---|
| `RuntimeKey` | 宿主使用的 uint32 逻辑键。0 为默认实例，查找不存在的显式键会失败。 |
| `RuntimeId` | 本机一次启动的世代。重启后改变，不能写入网络身份或持久化逻辑键。 |
| `Handle` | 低 48 位 EntityId 仅在所属实例内有意义。完整句柄及 Token 的数值也可以与其他实例相同。 |
| `RuntimeEntityRef` | RuntimeId 与完整 Handle 的组合。跨实例管理时用它校验归属。 |
| `ActionTicket` | 回执始终使用派发时收到的不可变凭据。不得根据当前绑定重建票据。 |

具体宿主对象或 ECS 实体同一时刻只能绑定一个实例。变更实例前先解绑，再在目标实例创建实体。`Rebind` 仅在同一实例内交接，递增 `HostEpoch`。若采用 `ContinueExisting`，接手方使用新签发的票据，旧 `RuntimeId` 或旧 Epoch 的回执均被拒绝。

<a name="modules"></a>

## 7.6 模块访问控制与能力暴露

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

| 接口 | 契约 |
|---|---|
| `Modules` 与 `CheckModule` | 规范化后、查询缓存前检查。路径精确匹配，目录以 `/` 结尾。入口和依赖都要授权。同一 VM 内脚本互信。 |
| `Queries` 与 `Intents` | C++ 显式设置对应 `Restrict*` 开关。C# 的 `null` 使用默认行为，空数组拒绝此类可选能力。查询使用注册名称，意图使用消息 ID。 |

以入口 `@game/main` 为例，加载器先规范化请求，再检查 `Modules` 和 `CheckModule`，随后才查询缓存并读取文件。回调可区分导入方、目标、入口和热重载。缓存命中也要经过检查。启用查询限制后，只向脚本开放已注册且符合白名单的名称。确定性实例还要满足确定性约束。

C 宿主在 Boot 前调用 `lf_runtime_set_module_policy` 与 `lf_runtime_set_query_allowlist`。协议集合、调试、同步公式和原生代码生成也分别在启动时配置。

<a name="intents"></a>

## 7.7 静态意图白名单与动态授权

启用 `RestrictIntents` 后，`Intents` 中的消息 ID 决定允许派发的业务意图。C 宿主使用 `lf_runtime_set_intent_allowlist`。对需要按实体或目标判断的非锁步实例，可再注册 `AuthorizeIntent`（`lf_runtime_set_intent_authorizer`）。

1. Core 校验出站消息，解析主体和 Payload 中的 Handle。主体失效时丢弃，主体有效但必需目标失效时按动作契约返回失败。
2. 先检查静态规则，再执行可选回调。仅在回调期间读取借用的数据。原生回调返回 `1` 放行、`0` 拒绝，负值表示错误。
3. 被拒绝的有效异步动作只收到一次 `Failed`。普通无票据意图直接跳过。被拒绝的消息不签票、不进入模拟，也不会交给宿主。有效的 `CancelAction` 仍送达原执行者，避免旧任务残留。

<a name="scripts"></a>

## 7.8 源码、可信字节码与内容校验

| `ScriptLoadPolicy` | 加载规则 |
|---|---|
| `Legacy` | 沿用宿主原有的加载行为。 |
| `SourceOnly` | 只接受 Luau 源码。 |
| `VerifiedBytecodeOnly` | 只接受经可信宿主校验的字节码，禁用源码热重载。 |
| `PreferVerifiedBytecode` | 优先读取可信字节码，仅当文件缺失且允许源码时回退。 |

在 Boot 前设置 `Load` 和 `ValidateScript`。两种可信字节码模式都需要可信校验器。C 宿主使用 `lf_runtime_set_script_load_policy`、`lf_runtime_set_script_reader` 和 `lf_runtime_set_script_validator`。C# 的 `ILuauFlowScriptSourceEx.Read` 区分 `Found`、`Missing` 和 `Error`，同时标明内容类型。读取错误或校验拒绝都终止加载。

校验器在编译或加载前检查规范化路径、内容类型、字节及加载阶段。项目负责判定来源是否可信。确定性 AST、Manifest 和数值公式的专项校验仍然生效。可热重载的实例以源码准备候选模块，失败时保留原模块。

### 入口重载与实体错误

项目入口可以直接返回 `require("@luauflow/boot")`。通过 `boot.modules` 读取当前已启用协议的只读视图，协议重载后重新读取该属性，不使用 `rawget`。入口返回的哈希必须和冷启动时一样匹配全部启用模块。改变 `stepLoop` 函数需要重启，校验失败保留原世界。对非标量异常，框架只记录类型，不调用用户的 `__tostring`。

### 注册协议并读取消息中的句柄

用 BufferGen 重新生成协议后，在加载 `@luauflow/boot` 前调用 `Schema.register(protocol)`。生成的 `protocol.MessageNames` 是按消息 ID 升序排列的只读数组。确定性 VM 可直接使用它。使用旧生成文件的项目仍可传入第二个参数指定完整的有序名称表。

C# 按 `LfMessageMeta.HasAsyncToken` 和 `TokenOffset` 读取动作令牌。对含句柄的消息，调用 `meta.VisitHandles(payload, visitor, ref state)`。访问器先验证整条载荷，随后按线顺序访问定长字段、活动 oneof 分支及容器内元素。回调接收偏移、原始句柄、是否必填和调用方提供的 64 位状态。可选空句柄也会触发回调。返回 false 可以中止遍历。复用静态委托，避免在热路径中捕获局部变量。遍历期间保持底层字节不变。

内置消息的 `LfMessageView.PayloadTarget` 仍提供当前实例解析后的单目标句柄。原生侧继续检查过期世代。请同时更新 Protocol、Runtime 和生成文件。本版本的托管宿主使用内置协议集合。

<a name="limits"></a>

## 7.9 资源配额与运行统计

用 `RuntimePolicy::Limits` 或 `lf_runtime_set_limits` 设置每个实例的配额。下列新增限制的 `0` 表示不额外限制，`MaxVMMemoryMB` 与 `MaxBufferBytes` 继续使用各自的配置。

| 限制 | 范围与超限行为 |
|---|---|
| `MaxExecutionSafepoints` | Boot、热重载和每个逻辑步分别计量 Luau VM 安全点。启用后关闭原生代码生成。安全点计数不能换算成 CPU 指令数。 |
| `MaxModuleBytes`、`MaxLoadedModules`、`MaxRequireDepth` | 限制单个模块字节数、模块数量及依赖深度。超限时拒绝加载。VFS 也要在分配读取缓冲区前检查大小。 |
| `MaxEntities`、`MaxInternedNames` | 拒绝额外实体或新名称，已有名称仍可用。 |
| `MaxQueriesPerStep` | 超额调用返回受保护的脚本错误。 |
| `MaxInboundMessagesPerStep` | 拒绝超额业务事件，保留生命周期和可靠终态通道。 |
| `MaxOutboundMessagesPerStep` | 出站消息数超限时丢弃该帧并使当前 Runtime 进入 `Faulted`。 |

在步间读取 `Runtime::GetResourceStats()`、`lf_runtime_get_resource_stats` 或 `TryGetResourceStats`。按资源查看当前用量、峰值、拒绝次数和首次超限帧，并对照模块、脚本和意图拒绝计数。VM 内存及 GC 时间由普通运行统计提供。

### 队列容量和原生内存

默认保留 65,536 条控制消息和 32 个 Worker 分片，每片有效容量为 2,048 条，另有一个环形队列哨兵槽。启动前按生命周期突发量选择控制队列容量。业务消息配额独立计算，可靠控制容量耗尽会触发 Runtime 故障。纯对象世界可以关闭 Worker 存储。以下示例还将控制容量缩小到 1,024。

```cpp
lf::RuntimeConfig config;
config.QueueConfig = lf::RuntimeQueueConfig::ObjectOnly(1024);
```

```csharp
var options = new LuauFlowOptions(source, "@game/agent");
options.QueueConfig = LfRuntimeQueueConfig.ObjectOnly(1024);
```

自定义配置可调整 `ControlCapacity`、`EnableWorkerStaging`、`StagingShardCount`、`StagingRecordsPerShard`。启用项必须为正数，初始队列总字节数需在有符号 32 位整数范围内。禁用的 Staging 拒绝写入，Drain 成功且不处理数据。非默认有效配置会改变检查点和回放使用的策略指纹。

UE 通过 `FLuauFlowWorldConfig::QueueConfig` 配置，可选 `FLuauFlowQueueConfig::ObjectOnly()`。MassStandard 要求分片 16 至 31 均可用。Unity 沿用上述托管选项，Godot 在节点进入场景树之前设置 `QueueConfig`。搭配旧版 ABI 1 库时保留托管选项为 null，显式请求不支持的配置会在 Boot 前抛错。C 调用方分别检查 `LF_FEATURE_QUEUE_CONFIG`、`LF_FEATURE_NATIVE_MEMORY_STATS`，填写 Size 和 Version（1），调用 `lf_runtime_set_queue_config` 或 `lf_runtime_get_native_memory_stats`。

在 Owner 线程的逻辑帧间调用 `GetNativeMemoryStats()`（C++、UE）或 `TryGetNativeMemoryStats`（C#）。帧缓冲容量绑定后已计入 VMBytes。WorkerRecordBytes 含哨兵槽，WorkerPayloadBytes 是保留的载荷容量。ReservedBytes 包含实例、队列对象、票据、事件、排序、迁移、分发和查询预留。进程内存另含 CodeGen、分配器开销和缓存。

<a name="recovery"></a>

## 7.10 故障隔离、Reset、Reboot 与恢复

单个行为的错误可以由脚本调度器隔离。若整个实例进入 `Faulted`，在销毁前用 `Runtime::GetFaultInfo()`、`lf_runtime_get_fault_info` 或 `TryGetFaultInfo` 保存首个故障的 RuntimeId、类别、阶段、帧号、资源用量及诊断。实体与模块信息在可用时提供。

1. 停止接收该实例的新任务，关闭已打开的 Buffer 借用窗口。按世代处理一次失效通知。
2. 等待相关 Worker 或 Job 完成，取消执行器任务和委托，再清理绑定、队列及旧票据。
3. 由项目选择在宿主安全边界 Reset、重启或释放。C++ 可以调用 `Runtime::Reboot()`。纯 C 宿主可销毁并按原配置重新创建。托管 `Reboot()` 保留驱动凭据，成功启动后必须使用新的 RuntimeId 重新绑定实体。

<a name="authority"></a>

## 7.11 联机执行模型与动作完成权

分别决定哪些节点运行 VM、谁创建逻辑实体、谁推进帧、是否启用确定性执行，以及谁拥有动作完成权。每个动作只能有一个完成权所有者。传输和同步业务输入由项目负责。

| 完成权 | 终态来源 |
|---|---|
| `HostExecutor` | 宿主执行器按票据提交结果。确定性执行禁用此选项。 |
| `ProjectSimulation` | 项目模拟决定动作结果，表现层只消费命令。 |
| `CoreDeterministicSim` | Core 用定点移动和动作目录推进模拟并产生结果。 |

检查消息是否携带异步 Token，再看当前宿主是否持票。无票据既可能是控制消息，也可能是由模拟负责的动作。本地表现失败不能代替模拟回执。参见 [UE 执行预设](05-UE-Integration.md#network)与 [Unity 票据和回执](06-Unity-Integration.md#receipts)。

<a name="determinism"></a>

## 7.12 确定性模拟、PolicyHash 与跨平台回放

锁步时须在创建 Runtime 前设置 `cfg.DeterministicExecution = 1`，关闭原生代码生成并指定确定性脚本入口。将 Realtime 改为 `LF_CORE_SCHEMA_DETERMINISM | LF_CORE_SCHEMA_PRESENTATION`，改用相应的组合 Hash。Boot 前经 `lf_runtime_configure_determinism` 设置种子和指令预算，启用 `lf_runtime_configure_deterministic_sim`，逐项调用 `lf_runtime_register_action` 注册目录。核对 `lf_runtime_get_action_catalog_hash`，用 `lf_entity_create_seeded` 与 `lf_runtime_set_position_fixed` 设置实体种子和初始位置，再逐帧比较 Hash 与定点位置。C# 示例见[06 · Unity 接入](06-Unity-Integration.md#simulation)。

确定性执行关闭 Native CodeGen，加载时检查 AST，拒绝广义遍历、`^`、非整数与科学计数法字面量、`loadstring` 和函数级 `@native`。运行时限制全局库和 `string.format`，禁止弱表并冻结元表。各端冻结 `NameTable` 与 `ActionCatalog` 前要统一名称驻留顺序与动作目录，使用 [`@luauflow/det/fx`](../../Scripts/LuauFlow/det/fx.luau) 做定点计算，线上原始值缩放为 10000。Map 键严格递增。全局及各实体使用 SplitMix64 初始化独立的 `Xoshiro256**` 随机流，支持快照和恢复。

确定性执行与 `ExternalLockstep` 均禁止动态意图授权。配置外部 `CheckModule` 或 `ValidateScript` 时须提供稳定且非零的 `RulesHash`，C 宿主使用 `lf_runtime_set_policy_options`。保证脚本、规则、种子、输入顺序和时间步相同。若确定性暂存批次超过剩余入站配额，整批业务事件都被拒绝，结果不受 Worker 分片影响。

1. 对比组合 SchemaHash、ActionCatalogHash，以及通过 `Runtime::GetPolicyHash()`、`lf_runtime_get_policy_hash` 或托管 `PolicyHash` 读取的策略指纹。回放格式 v2 保存 PolicyHash。v1 只与指纹为零的兼容默认策略匹配。
2. 用 [`ReplayRecording`](../../include/luauflow/replay.hpp) 保存输入和参照帧。`EncodeReplay` / `DecodeReplay` 处理录像，`ValidateReplayHeader` 拦截配置差异。对照每帧 Outbound 字节、定点位置与动作终态。Core 保留最近 1,024 帧的 FNV-1a 64 位 Hash，排除调试段 `0x00F0..0x00FF`。
3. 从检查点重现分叉，用 `DumpDesync` 对比首个差异。

**跨平台回放示例**。从同一份源码和[第 03 章的 Release 构建](03-Getting-Started.md#build)开始。在 Windows 核心仓库根目录运行 [LuauFlowReplay](../../tools_native/replay_main.cpp) 生成 10,000 帧的基准，以下路径适用于 Visual Studio 多配置构建。

```powershell
./build/Release/LuauFlowReplay.exe --generate-fixture build/reference.lfr --frames 10000 --hashes build/win64.txt --checkpoint-interval 500
```

在 WSL Linux 的同一仓库根目录使用 [BuildReplayLinux.py](../../Tools/BuildReplayLinux.py) 构建 Linux 版本。再读取 Windows 生成的同一份录像，检查校验命令退出码和逐帧 Hash 列表。

```sh
python3 Tools/BuildReplayLinux.py
./build-linux/LuauFlowReplay --verify build/reference.lfr --hashes build/linux.txt
cmp build/win64.txt build/linux.txt
```

两条校验命令均应返回 0。若发现分叉，给 `--verify` 增加 `--from-checkpoint 5000 --through-frame 5500 --desync-dump build/desync.txt`，按实际检查点和分叉区间调整帧号。

<a id="performance"></a>

## 消息吞吐与帧预算

### 使用 HFSM.map 迁移逐条回显

如果每条输入只向当前实体写回一条输出，并且所有结果都能从当前行和常量算出，可以把函数替换为映射。原来在 `on.Signal` 中调用 `LF.emitSignal(ctx, p.Name, p.Param, p.Other)` 的处理器可以写成下面这样。

```luau
local HFSM = require("@luauflow/hfsm")
local LF = require("@luauflow/core")
local Core = require("@luauflow-gen/Core.buffer.gen")

local echo = HFSM.map(Core.Id.Signal, Core.Id.EmitSignal, {
    Name = "Name",
    Param = "Param",
    Other = "Other",
})
HFSM.register(LF.name("Echo"), HFSM.define({
    name = "Echo", initial = "Active", stateNames = { "Active" },
    states = { Active = { on = { Signal = echo }, eventNames = { "Signal" } } },
}))
```

左侧写出站字段，右侧的字符串引用入站字段。改成 `Param = HFSM.addI32("Param", 1)` 即可逐条加一，也可使用 `HFSM.subI32("Param", 1)`。常量直接写数值或布尔值。字段允许改名和重排，输入输出长度可以不同。名字需传 NameId，Handle 只写实体低 48 位。必填 Handle 需要必填来源或非零常量，派发时还会重新解析有效性。类型必须匹配，不隐式窄化。仅支持生成器标明可映射的标量消息。

连续区间逐行提交，每次最多处理 256 行，单行也能执行。单行溢出或写入失败会保留之前的成功行，隔离当前实体。整帧协议损坏和运行时资源故障仍会中止帧。等待、调试、确定性、非标准读写器和内部 post 使用同一声明的参考实现。跨实体轮换或周期性混入其他消息会缩短连续区间，吞吐量需按真实输入顺序测量。

需要查黑板、调用查询、转换状态、发起动作、处理变长容器或产生其他副作用时保留普通 `on`。需要按批处理或整批提交时使用下面的 `onBatch`。同一状态的同一事件不能同时声明映射与批处理。升级时将原生库、框架和 BufferGen 产物一起同步，旧原生库缺少驱动时只能走脚本回退。新原生库拒绝私有分派约定版本错误的 Inbound 模块。

升级时请用同一版头文件重新编译 C++ 调用方。`MessageMeta`、`RuntimeStats` 和帧诊断结构增加了字段。原有 C ABI 1 结构体布局保持不变。

### 显式批处理

普通事件仍按顺序进入活动状态的 `on`。逐条副作用、事件等待和状态转换敏感的逻辑适合该路径。仅对可按连续区间处理的工作同时提供 `onBatch` 和 `on`。孤立消息、等待事件、终态、迁移、生命周期、异步动作、确定性 VM 或旧原生库均可能只调用逐条函数。

```luau
local Core = require("@luauflow-gen/Core.buffer.gen")
local LF = require("@luauflow/core")

local function row(ctx, p)
    assert(LF.emitSignal(ctx, p.Name, p.Param, p.Other))
end

local function group(ctx, batch)
    if not batch:forward(Core.Id.EmitSignal) then
        -- 整批没有提交。项目可记录背压或选择稍后重试。
        ctx.bb.overflow = true
    end
end

local active = {
    eventNames = { "Signal" },
    on = { Signal = row },
    onBatch = { Signal = group },
}
```

如需计算，可在回调内按 1 至 `batch.count` 循环，用 `batch:read(i, ctx.bb.signalScratch)` 填充预先分配的可写普通表。复用前先消费需要的字段。每批至多 256 条，按原有顺序覆盖同一实体的同一种消息。只允许当前回调访问视图，不保存、不让出执行权。状态转换在批末执行。回调失败会使当前实体故障，已写入的命令不会自动撤销或再次执行。转发检查定长布局、字段类型与句柄约束，不自动执行逐条业务。容量或消息配额不足时返回 false，出站仍经授权和句柄校验。

```cpp
lf::RuntimeConfig config;
config.PerformanceConfig.GarbageCollection = lf::GCMode::Fixed;
config.PerformanceConfig.WatchdogClockInterval = 16;
```

```csharp
options.PerformanceConfig = new LfRuntimePerformanceConfig
{
    GarbageCollection = LfGCMode.Adaptive,
    WatchdogClockInterval = 16
};
```

默认非确定性 VM 使用 Adaptive，64 KiB 是显式 GC 的默认上限。堆稳定且 GC 暂停时可跳过显式工作，压力上升时追赶。Fixed 用于复现旧策略。零预算仍有 VM 自动回收。默认每个安全点检查墙钟。仅非确定性普通 Step 可选择 8、16、32 或 64，成功结束前补查一次。间隔无法限制阻塞原生调用的时长。首帧、启动、热重载和超时恢复仍严格检查，资源、确定性和公式预算逐点计费。

UE 在 `BootWithConfig` 前设置 `FLuauFlowWorldConfig.PerformanceConfig`。C# 在 `LuauFlowRuntime.Create` 时复制选项，Unity 在 `LuauFlowWorld.Start` 前设置。Godot 在 `_EnterTree` 中启动运行时，请在节点加入场景树前设置 `PerformanceConfig`。旧 ABI 1 上将可选对象留空，显式请求缺失的功能会在启动前报错。C 调用方先检查 `LF_FEATURE_PERFORMANCE_CONFIG`，再用 Size、Version 1 调用 `lf_runtime_set_performance_config`。确定性 VM 始终固定 GC，忽略墙钟采样。性能策略不进入策略指纹。

### 选择 GC 策略与复测方式

Adaptive 对照上一帧回收后的堆、分配量和跨周期存活堆。空闲暂停时跳过显式回收，每 120 帧至多发起一次 1 KiB 维护。已开始的周期在无新增压力时仍向前推进。新增量在 8 KiB 以内时请求 8 KiB，超过后按需求分配并使用 24 KiB 起始预算。分配器开销计入新增量。周期落后或多轮存活堆增长会逐档追赶，达到 VM 上限的 80% 时使用完整预算。所有工作量都受配置上限约束。默认上限为 64 KiB。保持一次显式调用可以避免频繁修改 Luau 回收阈值。工作量不能保证墙钟上限。

普通分配阶段的请求达到 32 KiB 且未观察到跨周期存活增长时，Adaptive 在一个周期的前四次显式回收中临时使用 140 的工作倍率。调用结束后恢复原值。该倍率影响 Luau 内部工作量和阈值换算，允许回收分散到更多帧，因此要同时检查峰值占用。追赶、紧急回收、Fixed、手动完整回收和确定性执行均保留原倍率。

低频 Object 世界可以关闭 Worker Staging，保留足够的生命周期控制消息容量。高频混合世界优先保留 64 KiB GC 上限，再按峰值和自动 Assist 选择容量。若项目需要每帧固定工作量，可在 Boot 前选择 Fixed。零预算只关闭显式回收。确定性世界使用固定策略和脚本参考实现。

用 Release 构建运行 `python Tools/RunPerformance.py Perf.MapExecution --out build/map-trial`。给目标目录取新名字，避免覆盖历史数据。使用 `--mode map --watchdog 50` 单独验证生产配置。运行 `python Tools/RunGCMatrix.py --out build/gc-trial` 做完整单平台墙钟复测，其中包含两个真实的十分钟节拍组。另用 `Perf.GCAttribution` 和 `Perf.GCPressure --detail` 记录阶段与 Assist，诊断结果单独分析。对照高水位时注意 `peakVM` 包含启动与预热，`vm` 只在帧尾采样。

---

[上一章 · Unity 接入](06-Unity-Integration.md) · [目录](../README.md)

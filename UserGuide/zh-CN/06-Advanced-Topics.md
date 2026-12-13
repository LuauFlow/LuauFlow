# 06 · 高级主题

[English](../en/06-Advanced-Topics.md) | **简体中文** | [返回目录](../README.md)

---

> 自定义 Buffer 协议（`*.buffer.yaml`）与三端代码生成作为使用基础已放在 [03 · 快速开始 §4](./03-Getting-Started.md#4-定义自定义-buffer-协议与代码生成核心基础)。本章聚焦跨引擎嵌入、联机与确定性锁步，以及 UE 编辑器工具链与打包。

## 1. 将通用核心嵌入自定义 C++ / C 引擎

`LuauFlow/` 不依赖 Unreal Engine，可通过 [CMake](../../CMakeLists.txt) 直接嵌入任意 C++20 引擎，或通过 [`include/luauflow/c_api.h`](../../include/luauflow/c_api.h) 暴露给 C / Rust / C#（P/Invoke）。

### 1.1 C ABI 最小步进循环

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

锁步时须在创建 Runtime 前设置 `cfg.DeterministicExecution = 1`，关闭原生代码生成并指定确定性脚本入口。将 Realtime 改为 `LF_CORE_SCHEMA_DETERMINISM | LF_CORE_SCHEMA_PRESENTATION`，改用相应的组合 Hash。Boot 前经 `lf_runtime_configure_determinism` 设置种子和指令预算，启用 `lf_runtime_configure_deterministic_sim`，逐项调用 `lf_runtime_register_action` 注册目录。核对 `lf_runtime_get_action_catalog_hash`，用 `lf_entity_create_seeded` 与 `lf_runtime_set_position_fixed` 设置实体种子和初始位置，再逐帧比较 Hash 与定点位置。C# 示例见[07 · Unity 接入](./07-Unity-Integration.md)。

### 1.2 通过 C ABI 执行受限同步数值公式求值

面向需要在 `Idle` 或 `lf_runtime_step_with_callback` 的 `Dispatching` 窗口同步执行纯数值公式（如伤害结算）的非确定性权威宿主：

```c
// 在 lf_runtime_boot(rt) 之前启用配置并注册公式
lf_runtime_configure_numeric_eval(rt, /*enabled=*/1, /*defaultSafepointBudget=*/10000, /*maxSourceBytes=*/65536);

LfNumericFormulaHandle damageFormula;
lf_runtime_register_numeric_formula(rt, "@game/Formulas/Damage.luau",
    /*arity=*/3, /*safepointBudget=*/0, &damageFormula);

if (lf_runtime_boot(rt) == 0) {
    const double inputs[3] = { 50.0, 20.0, 30.0 };
    double result = 0.0;
    if (lf_runtime_evaluate_numeric(rt, damageFormula, inputs, 3, &result) == LF_NUMERIC_OK) {
        // 使用校验通过的有限数值结果
    }
}
```

### 1.3 分阶段 Watchdog 与加载耗时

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

---

## 2. 联机模式与跨平台确定性锁步

### 2.1 三大正交配置维度与场景预设

`FLuauFlowWorldConfig` 将联机行为拆为独立正交维度，并提供 3 套开箱预设（`ELuauFlowExecutionPreset`）：

| 预设 | VM 节点策略 | 实体生成策略 | 逻辑帧驱动 | 完成权归属 | 典型场景 |
| --- | --- | --- | --- | --- | --- |
| `UEDefaultReplication` | `AuthorityOnly` | `HostLifecycleAuto` | `DefaultWorldTick` / `MassPhase` | `HostExecutor` | 常规 Dedicated Server / Listen Server 游戏 |
| `ExternalSimulation` | `AllSimulationNodes` / `AuthorityOnly` | `ExternalCommandOnly` | `ExternalLogicFrame` | `ProjectSimulation` | 外部锁步引擎或项目自管仿真推进 |
| `CoreDeterministic` | `AllSimulationNodes` | `ExternalCommandOnly` | `ExternalLogicFrame` | `CoreDeterministicSim` | RTS / 帧同步 / 离线逐比特确定性回放 |

### 2.2 确定性沙盒与跨平台回放验证

开启 `DeterministicExecution = true` 后，通用核心自动启用全套确定性护栏：
1. **AST 静态护栏**：编译前拒绝广义 `for..in`、`^` 幂运算、非整数/科学计数法浮点字面量、`loadstring` 及函数级 `@native`；禁用 Native CodeGen。
2. **运行期沙盒裁剪**：移除非确定全局库，替换为确定性白名单 `string.format`、禁弱表与冻结元表的 `setmetatable`，加载期冻结 `NameTable` 与 `ActionCatalog`。
3. **53 位定点数学、有序 Map 与 PRNG**：提供 [`@luauflow/det/fx`](../../Scripts/LuauFlow/det/fx.luau)（128 位中间整数防溢出、纯整数 CORDIC `sin`/`cos`/`atan2`/`sqrt`）、配合冻结 `NameTable` 的严格键升序 `map<K, V>` 校验，以及全局/每实体独立 SplitMix64 + Xoshiro256\*\* PRNG（支持快照/恢复）。
4. **逐帧 Hash 环与录像回放**：保留最近 1,024 帧的 FNV-1a 64 位 Outbound Hash（剔除调试段 `0x00F0..0x00FF`）；通过 [`lf::det::ReplayRecorder`](../../include/luauflow/replay.hpp) / `LuauFlowReplay` 录制二进制录像、按检查点回放并执行 `DumpDesync` 二分定位分叉帧。
   - 使用 [`python LuauFlow/Tools/BuildReplayLinux.py`](../../Tools/BuildReplayLinux.py) 可一键在 Win64 MSVC 与 WSL Linux GCC 之间运行跨平台 10,000 帧逐比特对账。
5. **GAS 技能任务与同步公式的准入约束**：`UAbilityTask_RunLuauScript` 与同步数值公式求值（`EnableNumericEval`）均面向**非确定性权威 World**（单 World 内与 `DeterministicExecution` 严格互斥；预测客户端入口自动跳过 GAS `ExecutionCalculation` 求值）。

---

## 3. UE 编辑器工具链与纯字节码打包

`LuauFlowEditor` 模块严格限定为 `Editor` Target，**绝不进入 Game / Client / Server 构建产物**。

### 3.1 依赖图原子热重载

- 编辑并保存任意 `.luau` 脚本（默认 150 ms 防抖），或点击编辑器工具栏 / 执行控制台命令 `luauflow.reload`，即可触发反向依赖闭包计算与候选环境隔离加载。
- **保留黑板**：热更成功后，所有活跃 HFSM 实体保留 `ctx.bb` 原地迁移至新状态机；
- **原子回滚与公式保护**：若新脚本存在语法错、初始化异常或 `*.buffer.gen.luau` 的 `SchemaHash` 不匹配，自动弹 Toast 报错并无损保留原世界继续运行；若热重载命中已注册的同步数值公式模块，显式返回 `HotReloadStatus::RestartRequired` 而非原地替换。

### 3.2 Unreal Visual Logger（VisLog）

- 打开 **Tools → Visual Logger** 开始录制 PIE，在 `LogLuauFlowVis` 分类下可查看每个实体的状态流转时间线、3D 意图标记以及 4 种 `ActionResult` 终态。
- 在大规模 Mass 场景中，可通过控制台命令 `luauflow.vislog.FilterEntity <EntityId>` 聚焦单个实体（确定性模式下 `LF.DEBUG` 自动锁定为 `false`）。

### 3.3 `luau-lsp` 静态类型导出

- 点击菜单 **Tools → LuauFlow → Export Luau Type Definitions**，原子生成/更新 `.luaurc`、`Saved/LuauFlow/luauflow.d.luau` 与 `.vscode/settings.json`，使 VSCode 获得 `require("@luauflow/*")` 与自定义 `LF.query.*` 的完整类型检查与补全。

### 3.4 VSCode TCP DAP 断点调试

1. 在 UE 编辑器点击 **Tools → LuauFlow → Enable DAP Debugger**（或控制台执行 `luauflow.dap.Enable 1`，默认关闭 `0`，仅监听 `127.0.0.1:4711`）。
2. 在 VSCode 中配置 Attach 到 `127.0.0.1:4711`，即可在 `.luau` 文件设置断点、单步调试（支持跨帧尾 `coroutine.yield` 保持单步）并检查调用栈、`ctx.bb` 与上值。

### 3.5 预编译 `.luauc` 纯字节码独立打包

正式发布/打包 Dedicated Server 时，建议仅打包预编译 `.luauc` 字节码而不分发 `.luau` 源码：

```powershell
# 编译全部项目脚本与内置脚本为 .luauc
python LuauFlow/Tools/CompileScripts.py --project <YourUEProject>

# 混合打包（例如同一项目同时包含确定性 World 与非确定性 GAS 权威 World）：
# 单次 staging 同时产出 deterministic_verified.manifest（兼容 det_verified.manifest）与 numeric_verified.manifest
python LuauFlow/Tools/CompileScripts.py --project <YourUEProject> `
    --deterministic `
    --numeric-formula @game/Formulas/Damage
```

在 `Config/DefaultGame.ini` 中将字节码输出目录加入 `DirectoriesToAlwaysStageAsUFS`，打包后 `LuauFlowVfs` 会自动以 1:1 映射加载 `.luauc`：确定性 World 强制校验 `deterministic_verified.manifest` / `det_verified.manifest`，同步数值公式校验 `numeric_verified.manifest`（同时每个 World 的 Boot 仍严格执行 `DeterministicExecution` 与 `EnableNumericEval` 互斥检查）。

---

上一章：[05 · Unreal Engine 接入](./05-UE-Integration.md) | [返回目录](../README.md) | [07 · Unity 接入](./07-Unity-Integration.md)

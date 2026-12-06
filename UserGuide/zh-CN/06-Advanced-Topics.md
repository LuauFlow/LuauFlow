# 06 · 高级主题

[English](../en/06-Advanced-Topics.md) | **简体中文** | [返回目录](../README.md)

---

> 自定义 Buffer 协议（`*.buffer.yaml`）与三端代码生成作为使用基础已放在 [03 · 快速开始 §4](./03-Getting-Started.md#4-定义自定义-buffer-协议与代码生成核心基础)。本章聚焦跨引擎嵌入、联机与确定性锁步，以及 UE 编辑器工具链与打包。

## 1. 将通用核心嵌入自定义 C++ / C 引擎

`LuauFlow/` 不依赖 Unreal Engine，可通过 CMake 直接嵌入任意 C++20 引擎，或通过 `include/luauflow/c_api.h` 暴露给 C / Rust / C#（P/Invoke）。

### 1.1 C ABI 最小步进循环

```c
#include "luauflow/c_api.h"

LfRuntimeConfigC cfg;
lf_runtime_config_init(&cfg);
cfg.ReadScript = my_vfs_read;
cfg.Log = my_log;
cfg.EntryModule = "Scripts/Main.luau";

LfRuntime* rt = lf_runtime_create(&cfg);
lf_runtime_register_script_root(rt, "@luauflow", "LuauFlow/Scripts/LuauFlow");
lf_runtime_register_core_schemas(rt, LF_CORE_SCHEMA_REALTIME);

if (lf_runtime_boot(rt) == 0) {
    LfNameId scriptId = lf_intern_name(rt, "AI.Guard");
    LfHandle h = lf_entity_create(rt, /*hostType=*/1, scriptId, 0, 0);

    // 显式只读借用窗口：BeginStep -> 读取 Outbound 与签发 Ticket -> EndStep
    if (lf_runtime_begin_step(rt, 1.0 / 60.0, /*frameIndex=*/1) == 0) {
        LfBufferSlice out;
        if (lf_outbound_view(rt, &out) == 0) {
            // 解析 out.Data[0..out.Size]，对异步命令调用 lf_acquire_action_ticket
        }
        lf_runtime_end_step(rt);
    }
    lf_entity_destroy(rt, h, 0);
}
lf_runtime_destroy(rt);
```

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
3. **53 位定点数学、有序 Map 与 PRNG**：提供 `@luauflow/det/fx`（128 位中间整数防溢出、纯整数 CORDIC `sin`/`cos`/`atan2`/`sqrt`）、配合冻结 `NameTable` 的严格键升序 `map<K, V>` 校验，以及全局/每实体独立 SplitMix64 + Xoshiro256\*\* PRNG（支持快照/恢复）。
4. **逐帧 Hash 环与录像回放**：保留最近 1,024 帧的 FNV-1a 64 位 Outbound Hash（剔除调试段 `0x00F0..0x00FF`）；通过 `lf::det::ReplayRecorder` / `LuauFlowReplay` 录制二进制录像、按检查点回放并执行 `DumpDesync` 二分定位分叉帧。
   - 使用 `python LuauFlow/Tools/BuildReplayLinux.py` 可一键在 Win64 MSVC 与 WSL Linux GCC 之间运行跨平台 10,000 帧逐比特对账。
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

上一章：[05 · Unreal Engine 接入](./05-UE-Integration.md) | [返回目录](../README.md)

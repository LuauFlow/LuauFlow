# 04 · Luau 脚本编写

[English](../en/04-Luau-Scripting.md) · **简体中文** · [目录](../README.md)

[别名](#aliases) · [HFSM](#hfsm) · [调度器](#scheduler) · [动作与表现](#actions) · [数值公式](#formulas) · [零 GC](#practices)

<a name="aliases"></a>

## 4.1 模块别名与 `--!strict`

`@game` 指向项目的脚本根。UE 默认将它映射到项目的 `Scripts`，Unity 默认映射到 `Assets/StreamingAssets/LuauFlow/Scripts/Game`。同一个 `@game/AI/Guard` 分别读取 `Scripts/AI/Guard.luau` 和 `Assets/StreamingAssets/LuauFlow/Scripts/Game/AI/Guard.luau`。编辑器中的 `.luaurc` 帮助静态分析，运行时由宿主脚本源解析。参见 [UE 工具](05-UE-Integration.md#tools)和 [Unity 脚本根](06-Unity-Integration.md#world)。

| 别名 | 用途 |
| --- | --- |
| [`@luauflow/core`](../../Scripts/LuauFlow/core.luau) | 核心工具：`LF.name()`、`LF.entity()`、`LF.now()`、`LF.frame()`、`LF.dt()`、`LF.emitSignal()`、`LF.requestDespawn()`、`LF.query.*`、`LF.log()` |
| [`@luauflow/hfsm`](../../Scripts/LuauFlow/hfsm.luau) | 声明式层级状态机（`HFSM.define`、`HFSM.register`、`HFSM.transition`、`HFSM.post`） |
| [`@luauflow/scheduler`](../../Scripts/LuauFlow/scheduler.luau) | 协程调度与异步动作等待（`Scheduler.runAction`、`Scheduler.startAction`、`Scheduler.wait`、`Scheduler.waitFrames`、`Scheduler.waitEvent`） |
| [`@luauflow/actions`](../../Scripts/LuauFlow/actions.luau) | 通用移动封装（`Actions.moveTo`、`Actions.moveToFixed`、`Actions.moveToEntity`、`Actions.startMove`、`Actions.stopMove`） |
| [`@luauflow/presentation`](../../Scripts/LuauFlow/presentation.luau) | 可选 16 字节表现状态镜像（`Mirror.setFlag`、`Mirror.setStance`、`Mirror.setLookAt`、`Mirror.playAction`） |
| [`@luauflow/det/fx`](../../Scripts/LuauFlow/det/fx.luau) | 确定性 53 位定点数学（`SCALE = 10000`） |
| [`@luauflow/det/ordered`](../../Scripts/LuauFlow/det/ordered.luau) | 确定性有序表迭代工具 |
| [`@luauflow-gen/*`](../../Scripts/Generated) | 由 [`LuauFlowBufferGen.py`](../../Tools/LuauFlowBufferGen.py) 生成的协议编解码模块（如 `Core.buffer.gen`、`CoreRealtime.buffer.gen`、`CorePresentation.buffer.gen`） |
| `@game/*` | 项目行为模块，由宿主配置脚本根 |

---

<a name="hfsm"></a>

## 4.2 HFSM（层级状态机）

### 状态机定义与层级继承

使用 `HFSM.define` 定义状态机，再用 `HFSM.register(LF.name("..."), machine)` 注册：

- **层级状态（`children` + `initial`）**：子状态未处理的事件会沿父链向上冒泡；父状态的 `enter` / `exit` 只在跨子树切换时执行。
- **状态回调**：
  - `enter(ctx, fromPath?)`：进入状态时同步调用。
  - `run(ctx) -> string?`：在池化协程中异步执行；若返回目标状态路径字符串（如 `"Combat.Idle"`），自动触发状态切换。
  - `exit(ctx)`：离开状态时同步调用；调度器会在此时自动取消该状态的在途异步动作并发送 `CancelAction`。
  - `on = { [eventName] = "TargetPath" | function(ctx, payload) -> string? }`：声明事件转移或处理函数。
- **黑板工厂（`blackboard`）**：**推荐使用函数工厂** `blackboard = function(ctx) return { ... } end`，避免多个实体共享同一张可变嵌套表。

```lua
--!strict
local HFSM = require("@luauflow/hfsm")
local LF = require("@luauflow/core")

local Machine = HFSM.define({
    name = "AlertUnit",
    initial = "Alive",
    blackboard = function()
        return { hp = 100, alertLevel = 0 }
    end,
    states = {
        Alive = {
            initial = "Idle",
            on = {
                Killed = "Dead", -- 所有子状态共享此事件转移
            },
            children = {
                Idle = {
                    on = { NoiseHeard = "Alive.Investigate" },
                },
                Investigate = {
                    enter = function(ctx) ctx.bb.alertLevel = 1 end,
                    exit = function(ctx) ctx.bb.alertLevel = 0 end,
                    on = { AllClear = "Alive.Idle" },
                },
            },
        },
        Dead = {
            enter = function(ctx)
                LF.requestDespawn(ctx, 1)
            end,
        },
    },
})

HFSM.register(LF.name("AI.AlertUnit"), Machine)
```

### 内部事件投递

在状态机回调内部如需异步触发当前实体的事件，使用 `HFSM.post(ctx, "EventName", payload)`，它会在当前帧安全排入处理队列，避免重入破坏状态不变量。每次 post 按值复制数据。处理器只在回调期间使用该快照，waitEvent 收到独立副本，下一次等待前请保存仍需使用的值。确定性脚本需为每层字典给出有序字段。用 children 描述字段，用 element 描述稠密数组的元素。普通模式也接受省略描述的字典。循环引用、buffer 和函数会被拒绝。可在模块加载期创建并复用描述。

```luau
local fields = {"item", "list"}
local item = {fields = {"value"}}
local shape = {children = {item = item, list = {element = item}}}
local function send(ctx, payload)
    HFSM.post(ctx, "Changed", payload, fields, shape)
end
```


---

<a name="scheduler"></a>

## 4.3 协程调度器与异步动作

`@luauflow/scheduler` 与任何表现层完全解耦，只提供通用的“**发意图 → 等回执 → 退出自动取消**”能力：

- `Scheduler.wait(ctx, seconds)`：挂起指定秒数（逻辑时钟）。
- `Scheduler.waitFrames(ctx, frames)`：挂起指定逻辑帧数（推荐用于确定性模式）。
- `Scheduler.waitEvent(ctx, eventName, timeout?)`: 等待指定事件到达或超时；返回事件载荷表的独立私有快照（安全隔离同帧多等待协程的 `repeated`/`map`/`oneof` 载荷），超时返回 `nil`。
- `Scheduler.runAction(ctx, emitFn, reemitFn?, a1, a2, a3, a4)`：在协程中发起异步意图并挂起等待 `ActionDone`，返回 `(result, token)`。
  - 若写入 `Outbound` Buffer 失败（超过 `MaxBufferBytes`），**立即返回 `Core.ActionResult.Failed`**，不会永久挂起。
  - 若在等待期间状态退出或被中断，调度器自动发 `CancelAction` 并丢弃后续迟到的旧 `ActionToken` 回执。
  - `a1..a4` 通过参数槽透传给模块级静态 `emitFn`，避免每次调用创建临时闭包！
- **实体预留终态可靠交付**：需要回报脚本终态的宿主（如 `UAbilityTask_RunLuauScript` 的 `AbilityScriptFinished`）使用按需懒分配的每实体终态槽——当单帧 Outbound 已满时自动在后续帧重试发送，若实体协程报错则触发兜底失败回报，避免宿主永久等待。

### 自定义异步动作封装（零 GC 写法）

以下片段使用 [CoreRealtime](../../Protocols/CoreRealtime.buffer.yaml) 的定长消息，`1` 是项目约定的速度档位。将发射函数放在模块顶层，状态协程只传入本次动作的参数。

```luau
local Scheduler = require("@luauflow/scheduler")
local Wire = require("@luauflow/wire")
local RT = require("@luauflow-gen/CoreRealtime.buffer.gen")

local function emitMove(ctx, token, goal, radius)
    return RT.write_MoveTo(Wire.out, ctx.id, token, goal, radius, 1)
end

local function move(ctx, goal, radius)
    local result = Scheduler.runAction(ctx, emitMove, emitMove, goal, radius)
    return result
end
```

---

<a name="actions"></a>

## 4.4 通用移动与可选表现镜像

### `@luauflow/actions`（依赖 `CoreRealtime` 或 `CoreDeterminism`）

- `Actions.moveTo(ctx, goalVec3, acceptanceRadius, speedMode?)`：实时浮点向量寻路。
- `Actions.moveToFixed(ctx, fx, fy, fz, radiusFx, speedMode?)`：确定性定点坐标寻路。
- `Actions.moveToEntity(ctx, targetEntityId, acceptanceRadius, speedMode?)`：追踪目标实体。
- `Actions.stopMove(ctx)`：立即中止当前移动（完成权所有者将回传一次 `Cancelled`）。

### `@luauflow/presentation`（可选，依赖 `CorePresentation`）

如果你的项目采用默认表现同步协议（如动画状态机或 ECS VAT 渲染，UE 中对应 AnimBP / Mass VAT），可使用 `Mirror` API：

在模块加载时驻留 `local ATTACK = LF.name("Attack_Light")`，并为该名称配置动作目录。LookAt 目标销毁后，表现镜像清空引用并重新标脏。必需的动作目标仍按协议检查有效性。

- `Mirror.setFlag(ctx, Mirror.Flags.Moving, true)`：设置状态标志位。
- `Mirror.setStance(ctx, stanceEnum)`：设置姿态枚举。
- `Mirror.setLookAt(ctx, targetEntityId)`：设置注视目标实体。
- `Mirror.playAction(ctx, ATTACK, 1000)`：发起动作意图并同步更新 `SyncedState.ActionId` 与递增 `ActionCounter`（支持 1000 = 1.0x 播放速率）。

所有变更仅标记当前实体为 Dirty，并在帧尾批量刷新为单条 16 字节 POD `SetSyncedState` 消息；当实体发生 Object ↔ ECS 重绑（如 UE Actor ↔ Mass）时，镜像基线按 `(EntityId, HostEpoch)` 自动重置，保证新宿主必收首包。

---

<a name="formulas"></a>

## 4.5 纯数值公式模块编写规范（可选同步求值）

当非确定性权威 World 开启同步数值公式求值（例如用于 GAS `ULuauFlowGameplayEffectExecutionCalculation`）时，公式模块必须返回单个纯 Luau 函数，接收数值参数并返回恰好 1 个有限 `number`：

```lua
--!strict
return function(baseDamage: number, attackPower: number, targetArmor: number): number
    local raw = baseDamage + attackPower * 1.25
    local mitigation = math.clamp(targetArmor / (targetArmor + 100), 0, 0.75)
    return math.max(0, raw * (1 - mitigation))
end
```

- **严格沙盒隔离**：公式运行在独立的只读 Luau 线程中（解释执行、无主 `_G` 回退），仅暴露只读 `math` 子集（`abs`、`min`、`max`、`clamp`、`floor`、`ceil`、`sqrt`）；编译期 AST 白名单严格禁止 `require`、`LF`、`coroutine`、`buffer`、`debug`、`os`、`math.random`、可变外部捕获与 `yield`。
- **热重载策略**：修改已注册数值公式模块时热重载返回 `HotReloadStatus::RestartRequired`，保持当前运行态安全不就地替换。

---

<a name="practices"></a>

## 4.6 热路径零 GC 与编写规范

为了将稳态 Luau 内存分配控制在 **< 1 KB/帧**，编写业务脚本请遵循以下守则：

1. **名称在加载期驻留**：在文件顶层用 `local NAME_X = LF.name("X")` 缓存 `NameId`，严禁在 `run` 循环或事件回调内反复拼接字符串。
2. **避免热路径创建临时表 `{}` 与闭包**：优先复用实体 `ctx.bb` 字段，异步动作使用 `Scheduler.runAction(ctx, staticEmit, nil, arg1, arg2)` 传参。
3. **禁止跨实体共享可变默认表**：`HFSM.define` 的 `blackboard` 若含嵌套表，必须使用函数工厂。
4. **不在确定性脚本中使用非确定操作**：开启 `DeterministicExecution` 时，禁止使用 `for..in` 广义表遍历（请改用 `ipairs` 或 `@luauflow/det/ordered`）、`^` 幂运算、非整数浮点字面量与 `os.*` / `math.random`（请改用 `LF.det.rand*` 与 `@luauflow/det/fx`）。

示例见 [UE 守卫](05-UE-Integration.md#actor)、[Unity 方块](06-Unity-Integration.md#object)和[同步公式宿主](07-Advanced-Topics.md#numeric)。

---

[上一章 · 快速开始](03-Getting-Started.md) · [目录](../README.md) · [下一章 · Unreal Engine 接入](05-UE-Integration.md)

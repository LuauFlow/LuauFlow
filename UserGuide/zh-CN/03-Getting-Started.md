# 03 · 快速开始

[English](../en/03-Getting-Started.md) · **简体中文** · [目录](../README.md)

按接入方式选择起点。使用 Git UPM 可直接[安装 Unity 包](06-Unity-Integration.md#install)。UE 开发者先准备构建工具，再按[UE 安装流程](05-UE-Integration.md#install)同步插件。需要独立验证 Core 或扩展协议时，按本章继续。

[1 准备](#requirements) · [2 构建](#build) · [3 协议](#protocols) · [4 校验](#validation)

[5 接入](#integration)

<a name="requirements"></a>

## 3.1 环境与依赖准备

| 组件 | 版本要求 | 用途 |
| --- | --- | --- |
| **C++20 编译器** | Windows 使用 MSVC ABI，Linux 使用 GCC 或 Clang | 编译 `LuauFlow/` 通用核心与 UE 插件 |
| **CMake** | 3.28+ | 独立构建与测试 `LuauFlow/` 核心 |
| **Python** | 3.10+（推荐 3.12+） | 运行 Buffer 代码生成器、编译 Luau 静态库、打包脚本 |
| **Unreal Engine** | 5.8.3 | UE 插件的验证环境，需要 C++ 项目工具链 |
| **.NET** | SDK 10 与运行时 8 | Protocol 测试使用 net10.0，其他宿主测试使用 net8.0，分发程序集使用 netstandard2.1 |
| **Unity** | 6000.3.18f1，Core / Object 另支持 2022.3.14f1 | Git UPM 用户可直接阅读[06 · Unity 接入](./06-Unity-Integration.md)。Unity Entities 1.3.14 最低要求 2022.3.20f1 |
| **luau-lsp** | 1.70.1（可选） | VSCode 静态类型检查与补全 |

<a name="build"></a>

## 3.2 获取源码并独立构建 Core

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
dotnet test csharp/LuauFlow.Protocol.Tests -c Release
```

<a name="protocols"></a>

## 3.3 Buffer 协议定义与代码生成

先用[内置协议](../../Protocols)完成接入。确实需要项目消息时，在项目的 `Protocols` 目录中定义 `*.buffer.yaml`。`dir: in` 表示宿主发给 Luau 的事件，`dir: out` 表示 Luau 发给宿主的意图。`targets` 指定由[生成器](../../Tools/LuauFlowBufferGen.py)输出的 C++、Luau 和可选 C# 编解码文件。

Unity 的 Git UPM 包加载内置协议。单独生成 C# 编解码文件不会向原生库注册消息。

### 协议 ID 分段约定

| ID 区间 | 用途 |
| --- | --- |
| `0x0001 .. 0x00FF` | 必选 [`Core`](../../Protocols/Core.buffer.yaml) 编排机制与调试段（`0x00F0..0x00FF` 不参与确定性帧 Hash） |
| `0x0100 .. 0x0FFF` | 内置可选协议：[`CorePresentation`](../../Protocols/CorePresentation.buffer.yaml)、[`CoreRealtime`](../../Protocols/CoreRealtime.buffer.yaml)、[`CoreDeterminism`](../../Protocols/CoreDeterminism.buffer.yaml) |
| `0x1000 .. 0x3FFF` | 官方扩展插件协议（如 [`ActorGAS`](https://github.com/LuauFlow/LuauFlowUEPlugin/blob/main/LuauFlowActorGAS/Protocols/ActorGAS.buffer.yaml)） |
| `0x8000 .. 0xFFFF` | **项目自定义协议保留段** |

### 编写项目协议 YAML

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
      - { name: TargetEntity, type: handle, required: true }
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
        type: oneof
        branches:
          - { tag: 1, name: Entity, type: handle, required: true }
          - { tag: 2, name: GroundPos, type: vec3 }
      - { name: ExtraTags, type: "repeated name", max_count: 8 }
```

**统一 `schema: 1` 类型模型**（定长前缀 + 顺序定长尾段，拒绝 TLV / Varint）：
- **标量与内置类型**：`bool`、`u8`/`u16`/`u32`/`u64`、`i8`/`i16`/`i32`/`i64`、`f32`/`f64`、`vec3`、`fixed`（8 字节小端 `int64`，`SCALE = 10000`）、`name`（32 位驻留 `NameId`）、`handle`（64 位实体句柄；可选 `required: true` 声明非零有效目标）。
- **复合与有界容器类型**：可复用 `struct`、带 tag 的 `oneof`（短分支尾部强制零填充校验）、带 `max_count` 的有界 `repeated T`、以及带 `max_count` 且线上键严格升序唯一的 `map<K, V>`。

从上一步的 `LuauFlow` 仓库根目录运行。这里假设 `MyGame` 与核心仓库并列。

```powershell
python Tools/LuauFlowBufferGen.py --scan Protocols --scan ../MyGame/Protocols
```

本例导入 `Core`。生成器从两个扫描目录收集模块，在各自根目录输出 `include/luauflow/generated`、`Scripts/Generated`，启用 `csharp` 时还会输出 `csharp/LuauFlow.Protocol/Generated`。UE 编辑器也提供[生成与校验菜单](05-UE-Integration.md#tools)。

<a name="validation"></a>

## 3.4 协议校验与 SchemaHash

在 CI 中使用同一组扫描目录检查已入库的产物。只修改 YAML，再重新生成对应文件。

```powershell
python Tools/LuauFlowBufferGen.py --scan Protocols --scan ../MyGame/Protocols --check
```

1. **接入编解码器**。C++ 包含 `MyGame.buffer.gen.hpp`，用 `lf::gen::MyGame::Id::CastSpell` 匹配消息。定长消息调用 `Msg.ReadAs<T>()`，嵌套字段先用 `ReadField` 复制到对齐的局部变量。扩展消息使用生成的 `ValidatePayload` 和 View/Writer，C# 视图是 `readonly ref struct`。`VisitHandles` 访问活动分支和容器内的句柄。
2. **注册同一组模块**。宿主在 Boot 前注册项目协议，脚本源将生成目录映射到模块别名。Luau 加载 `require("@luauflow-gen/MyGame.buffer.gen")`，用 `Schema.register` 注册后再加载 `@luauflow/boot`。按生成签名调用 `write_CastSpell`，包括联合分支与尾段。写入失败时不能登记动作等待。
3. **核对指纹**。启动时逐模块核对 64 位 FNV-1a `SchemaHash`。如果不一致，先检查启用的模块、导入和生成文件版本，再重新生成、构建并重启。自定义宿主还应在 Boot 前核对[组合哈希](07-Advanced-Topics.md#embedding)。

<a name="integration"></a>

## 3.5 选择引擎接入方式

- [通用脚本](04-Luau-Scripting.md)介绍状态机、动作等待与表现镜像。
- [UE 安装](05-UE-Integration.md#install)后，按[守卫示例](05-UE-Integration.md#actor)连接脚本与 Actor。
- [Unity 安装](06-Unity-Integration.md#install)后，选择[方块移动](06-Unity-Integration.md#object)或 [Entities 批处理](06-Unity-Integration.md#ecs)。
- 自定义引擎可从 [C ABI 步进示例](07-Advanced-Topics.md#embedding)开始。

---

[上一章 · 架构设计](02-Architecture.md) · [目录](../README.md) · [下一章 · Luau 脚本编写](04-Luau-Scripting.md)

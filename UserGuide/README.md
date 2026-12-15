# LuauFlow User Guide / 用户指南

Choose your language / 选择语言：

- **[English](./en/01-Overview.md)**
- **[简体中文](./zh-CN/01-Overview.md)**

---

## Table of Contents / 章节目录

| # | English | 简体中文 | Summary / 内容概要 |
| --- | --- | --- | --- |
| 01 | [Overview](./en/01-Overview.md) | [概览](./zh-CN/01-Overview.md) | Positioning, key features, use cases, and core glossary / 定位、核心能力、适用场景与核心术语 |
| 02 | [Architecture](./en/02-Architecture.md) | [架构设计](./zh-CN/02-Architecture.md) | Three-layer boundary, plugin modules, single-frame flow, threading / 三层职责边界、插件模块依赖、单帧步进与线程模型 |
| 03 | [Getting Started](./en/03-Getting-Started.md) | [快速开始](./zh-CN/03-Getting-Started.md) | Core build, UE plugin setup, `schema: 1` Buffer protocols (`struct`/`oneof`/`repeated`/`map`), minimal Guard example / 独立 Core 构建、UE 接入、`schema: 1` Buffer 协议与代码生成、最小守卫示例 |
| 04 | [Luau Scripting](./en/04-Luau-Scripting.md) | [Luau 脚本编写](./zh-CN/04-Luau-Scripting.md) | HFSM, Coroutine Scheduler, reliable terminal delivery, numeric formula rules, zero-GC practices / HFSM、协程调度器、终态可靠交付、数值公式编写与零 GC 规范 |
| 05 | [Unreal Engine Integration](./en/05-UE-Integration.md) | [Unreal Engine 接入](./zh-CN/05-UE-Integration.md) | `LuauFlowCore`, Virtual `ScriptBinding`, `LuauFlowActor`, GAS (`AbilityTask`/`ApplyEffectToTarget`/`ExecutionCalculation`), `LuauFlowMass`, Rebind / UE 插件套件、共享 Virtual 绑定、GAS 全套接入、Mass 与重绑交接 |
| 06 | [Advanced Topics](./en/06-Advanced-Topics.md) | [高级主题](./zh-CN/06-Advanced-Topics.md) | C/C++ embedding, numeric evaluation, watchdog budgets and load timings, networking & determinism, Editor tooling & mixed `.luauc` packaging / C/C++ 嵌入、同步数值求值、分阶段 Watchdog 与加载耗时、联机与确定性回放、编辑器工具链与混合打包 |
| 07 | [Unity Integration](./en/07-Unity-Integration.md) | [Unity 接入](./zh-CN/07-Unity-Integration.md) | Git UPM v0.2.0, Object, Entities, IL2CPP, lockstep / 安装、动作回执、混合驱动、裁剪与确定性回放 |
| 08 | [Runtime isolation and extensibility](./en/08-Runtime-Isolation-and-Extensibility.md) | [Runtime 隔离与扩展](./zh-CN/08-Runtime-Isolation-and-Extensibility.md) | Phase 7 · Multiple instances, policy, limits and recovery / 多实例、策略、资源和恢复 |

---

Back to project root: [README (English)](../README.md) | [README (简体中文)](../README.zh-CN.md)

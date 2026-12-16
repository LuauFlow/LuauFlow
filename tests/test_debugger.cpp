// Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
#include "core_acceptance.hpp"

#include <algorithm>

#if !defined(LUAUFLOW_SHARED)
#include "lua.h"
#endif

namespace acceptance
{
namespace
{
struct FrameSnapshot
{
    int Id = 0;
    std::string Source;
    int Line = 0;
    int Count = 0;
};

FrameSnapshot ReadDebugFrames(Runtime& vm)
{
    FrameSnapshot frames;
    vm.GetDebugStack([](void* context, const DebugStackFrameView& frame) {
        auto& out = *static_cast<FrameSnapshot*>(context);
        if (out.Count++ == 0)
        {
            out.Id = frame.Id;
            out.Source = frame.Source;
            out.Line = frame.Line;
        }
    }, &frames);
    return frames;
}

int LineWith(std::string_view source, std::string_view marker)
{
    const auto position = source.find(marker);
    REQUIRE(position != source.npos);
    return 1 + static_cast<int>(std::ranges::count(source.substr(0, position), '\n'));
}

void CheckStepAcrossFrame(DebugResumeMode mode)
{
    World world;
    world.Config.EnableDebugger = true;
    world.SetEntry("");
    world.Boot();
    REQUIRE(world.Vm.SetDebuggerAttached(true));
    const auto& step = world.Vfs.Scripts.at("@luauflow/step.luau");
    const int first = LineWith(step, "while true do");
    DebugBreakpoint tail{LineWith(step, "coroutine.yield(bytes, count)"), {}};
    REQUIRE(world.Vm.SetDebugBreakpoints("@luauflow/step", {&tail, 1}));
    REQUIRE(tail.ResolvedLine == tail.Line);
    REQUIRE(world.Vm.BeginStep(world.LogicDt, ++world.Frame).Status == StepStatus::DebugPaused);
    REQUIRE(ReadDebugFrames(world.Vm).Line == tail.Line);
    REQUIRE(world.Vm.ResumeDebugStep(mode).Status == StepStatus::Ok);
    REQUIRE(ReadUnaligned<FrameHeader>(world.Vm.GetOutboundView().Data).FrameIndex == world.Frame);
    world.Vm.EndStep();

    REQUIRE(world.Vm.BeginStep(world.LogicDt, ++world.Frame).Status == StepStatus::DebugPaused);
    REQUIRE(world.Vm.GetDebugStopReason() == DebugStopReason::Step);
    const auto next = ReadDebugFrames(world.Vm);
    if (next.Source != "@luauflow/step" || next.Line != first)
        std::fprintf(stderr, "Cross-frame stop at %s:%d, expected @luauflow/step:%d\n", next.Source.c_str(), next.Line, first);
    REQUIRE(next.Source == "@luauflow/step" && next.Line == first);
    REQUIRE(world.Vm.SetDebugBreakpoints("@luauflow/step", {}));
    REQUIRE(world.Vm.ResumeDebugStep().Status == StepStatus::Ok);
    REQUIRE(ReadUnaligned<FrameHeader>(world.Vm.GetOutboundView().Data).FrameIndex == world.Frame);
    world.Vm.EndStep();
}

void CheckNestedPause(bool overflow)
{
    World world;
    world.Config.EnableDebugger = true;
    world.Config.WatchdogMs = 1000;
    world.Config.PerformanceConfig.WatchdogClockInterval = 16;
    world.SetEntry("require('@luauflow/step').onPostStep(require('./nested'))");
    constexpr std::string_view source = R"lua(
local function descend(depth, info)
    if depth == 0 then
        return info.answer + 1 -- pause here
    end
    local ok, result = coroutine.resume(coroutine.create(descend), depth - 1, info)
    assert(ok, result)
    return result
end
return function()
    assert(descend(DEPTH, { answer = 41 }) == 42)
end
)lua";
    std::string nested(source);
    nested.replace(nested.find("DEPTH"), 5, overflow ? "70" : "3");
    world.Vfs.Scripts["@acceptance/nested.luau"] = nested;
    world.Boot();
    REQUIRE(world.Vm.SetDebuggerAttached(true));
    DebugBreakpoint breakpoint{LineWith(source, "-- pause here"), {}};
    REQUIRE(world.Vm.SetDebugBreakpoints("@acceptance/nested", {&breakpoint, 1}));
    REQUIRE(breakpoint.ResolvedLine == breakpoint.Line);
    const auto result = world.Vm.BeginStep(world.LogicDt, ++world.Frame);
    if (overflow)
    {
        REQUIRE(result.Status == StepStatus::Faulted);
        REQUIRE(world.Vfs.Log.find("exceeded the debugger nesting limit") != std::string::npos);
    }
    else
    {
        REQUIRE(result.Status == StepStatus::DebugPaused);
        const auto frame = ReadDebugFrames(world.Vm);
        REQUIRE(frame.Line == breakpoint.Line);
        REQUIRE(world.Vm.GetDebugVariables(frame.Id, DebugScope::Locals, [](void*, const DebugVariableView&) {}, nullptr));
        REQUIRE(!RuntimeTestAccess::DebugValueRefs(world.Vm).empty());
        const auto threads = RuntimeTestAccess::PausedThreads(world.Vm);
        REQUIRE(threads.size() == 4);
#if !defined(LUAUFLOW_SHARED)
        lua_State* state = RuntimeTestAccess::VmState(world.Vm);
        std::vector<int> refs;
        for (const auto& thread : threads)
        {
            REQUIRE(thread.Reference > LUA_REFNIL);
            lua_getref(state, thread.Reference);
            REQUIRE(lua_tothread(state, -1) == thread.State);
            lua_pop(state, 1);
            refs.push_back(thread.Reference);
        }
        for (const int ref : RuntimeTestAccess::DebugValueRefs(world.Vm))
            refs.push_back(ref);
#endif
        world.Vm.FaultExternal("Host fault during debugger pause");
#if !defined(LUAUFLOW_SHARED)
        for (const int ref : refs)
        {
            lua_getref(state, ref);
            REQUIRE(!lua_isthread(state, -1) && !lua_istable(state, -1));
            lua_pop(state, 1);
        }
#endif
    }
    REQUIRE(world.Vm.GetState() == RuntimeState::Faulted);
    REQUIRE(world.Vm.GetOutboundView().Data == nullptr);
    REQUIRE(RuntimeTestAccess::PausedThreads(world.Vm).empty());
    REQUIRE(RuntimeTestAccess::DebugValueRefs(world.Vm).empty());
    REQUIRE(world.Vm.ResumeDebugStep().Status == StepStatus::Faulted);
    world.Vm.Shutdown();
    REQUIRE(world.Vfs.Bytes == 0);
}
}

void DebuggerPausedThreadStack()
{
    World world;
    world.Config.EnableDebugger = true;
    world.Config.WatchdogMs = 1000;
    world.Config.PerformanceConfig.WatchdogClockInterval = 16;
    world.Config.FirstStepWatchdogMs = 150;
    world.SetEntry(R"lua(
local LF = require('@luauflow/core')
local HFSM = require('@luauflow/hfsm')
HFSM.register(LF.name('Agent'), require('./agent'))
)lua");
    constexpr std::string_view source = R"lua(--!native
--!optimize 1
local LF = require('@luauflow/core')
local HFSM = require('@luauflow/hfsm')
local ping = LF.name('Ping')
local function helper(ctx)
    ctx.bb.counter += 1 -- helper
    return ctx.bb.counter
end
local function run(ctx)
    assert(LF.emitSignal(ctx, ping, 1))
    ctx.bb.counter += 1 -- filtered
    local count = helper(ctx) -- breakpoint
    assert(LF.emitSignal(ctx, ping, count)) -- return
    local ok, result = coroutine.resume(coroutine.create(function()
        return ctx.bb.counter + 10 -- nested coroutine
    end))
    assert(ok and LF.emitSignal(ctx, ping, result))
    ctx.bb.counter += 100 -- next
end
return HFSM.define({ name = 'Agent', initial = 'Active', blackboard = { counter = 40 },
    states = { Active = { run = run } },
})
)lua";
    const auto line = [](std::string_view marker) {
        return LineWith(source, marker);
    };
    world.Vfs.Scripts["@acceptance/agent.luau"] = source;
    world.Boot();
    REQUIRE(world.Vm.SetDebuggerAttached(true));
    DebugBreakpoint breakpoints[] = {
        {line("-- filtered"), "ctx.bb.counter == 100"},
        {line("-- breakpoint"), "ctx.bb.counter == 41"},
        {line("-- nested coroutine"), "ctx.bb.counter >= 42"},
        {line("-- next"), "os.execute('bad')"},
    };
    REQUIRE(world.Vm.SetDebugBreakpoints("@acceptance\\./agent.luau", breakpoints));
    for (const auto& breakpoint : std::span(breakpoints).first<3>())
    {
        if (breakpoint.ResolvedLine != breakpoint.Line)
            std::fprintf(stderr, "Breakpoint at %d resolved to %d (accepted=%d)\n",
                breakpoint.Line, breakpoint.ResolvedLine, breakpoint.Accepted);
        REQUIRE(breakpoint.ResolvedLine == breakpoint.Line);
    }
    REQUIRE(!breakpoints[3].Accepted);
    world.Spawn("Agent");
    const auto paused = [&](int expected) {
        REQUIRE(world.Vm.GetState() == RuntimeState::DebugPaused);
        const auto frames = ReadDebugFrames(world.Vm);
        REQUIRE(frames.Count >= 2);
        REQUIRE(frames.Source == "@acceptance/agent" && frames.Line == expected);
        REQUIRE(world.Vm.GetOutboundView().Data == nullptr);
        return frames.Id;
    };
    REQUIRE(world.Vm.BeginStep(world.LogicDt, ++world.Frame).Status == StepStatus::DebugPaused);
    REQUIRE(world.Vm.GetDebugStopReason() == DebugStopReason::Breakpoint);
    const int frame = paused(line("-- breakpoint"));
    struct Variable { std::string Name, Value, Type; int TableId; };
    std::vector<Variable> variables;
    const auto collect = [](void* context, const DebugVariableView& variable) {
        static_cast<std::vector<Variable>*>(context)->push_back(
            {std::string(variable.Name), std::string(variable.Value), std::string(variable.Type), variable.TableId});
    };
    const auto find = [&](std::string_view name) {
        const auto value = std::ranges::find(variables, name, &Variable::Name);
        REQUIRE(value != variables.end());
        return *value;
    };
    REQUIRE(world.Vm.GetDebugVariables(frame, DebugScope::Locals, collect, &variables));
    for (const char* field : {"ctx", "bb"})
    {
        const int table = find(field).TableId;
        variables.clear();
        REQUIRE(world.Vm.GetDebugTable(table, collect, &variables));
    }
    REQUIRE(find("counter").Value == "41");
    variables.clear();
    REQUIRE(world.Vm.GetDebugVariables(frame, DebugScope::Upvalues, collect, &variables));
    REQUIRE(find("helper").Type == "function");
    REQUIRE(world.Vm.BeginStep(world.LogicDt, world.Frame + 1).Status == StepStatus::DebugPaused);

    REQUIRE(RuntimeTestAccess::PausedBudget(world.Vm) == 150);
    const auto remaining = RuntimeTestAccess::RemainingAtPause(world.Vm);
    std::this_thread::sleep_for(std::chrono::milliseconds(175));
    REQUIRE(world.Vm.ResumeDebugStep(DebugResumeMode::StepInto).Status == StepStatus::DebugPaused);
    REQUIRE(RuntimeTestAccess::PausedBudget(world.Vm) == 150);
    REQUIRE(RuntimeTestAccess::RemainingAtPause(world.Vm) <= remaining);
    paused(line("-- helper"));
    REQUIRE(world.Vm.ResumeDebugStep(DebugResumeMode::StepOut).Status == StepStatus::DebugPaused);
    paused(line("-- return"));
    REQUIRE(world.Vm.ResumeDebugStep(DebugResumeMode::StepOver).Status == StepStatus::DebugPaused);
    REQUIRE(world.Vm.GetDebugStopReason() == DebugStopReason::Step);
    REQUIRE(world.Vm.ResumeDebugStep().Status == StepStatus::DebugPaused);
    paused(line("-- nested coroutine"));
    REQUIRE(world.Vm.GetDebugStopReason() == DebugStopReason::Breakpoint);

    const auto result = world.Vm.ResumeDebugStep();
    REQUIRE(result.Status == StepStatus::Ok && result.MessageCount == 3);
    const auto outbound = world.Vm.GetOutboundView();
    REQUIRE(ReadUnaligned<FrameHeader>(outbound.Data).FrameIndex == world.Frame);
    FrameReader reader(outbound);
    for (const int expected : {1, 42, 52})
        REQUIRE(Payload<Core::EmitSignal>(reader.Next()).Param == expected);
    reader.ExpectEnd();
    world.Vm.EndStep();
    REQUIRE(world.Vm.RequestDebugPause());
    REQUIRE(world.Vm.BeginStep(world.LogicDt, ++world.Frame).Status == StepStatus::DebugPaused);
    REQUIRE(world.Vm.GetDebugStopReason() == DebugStopReason::Pause);
    REQUIRE(world.Vm.SetDebuggerAttached(false));
    REQUIRE(world.Vm.ResumeDebugStep().Status == StepStatus::Ok);
    world.Vm.EndStep();
    world.Step();
    CheckNestedPause(false);
    CheckNestedPause(true);
    CheckStepAcrossFrame(DebugResumeMode::StepOver);
    CheckStepAcrossFrame(DebugResumeMode::StepInto);
}
}

// Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
#include "core_acceptance.hpp"
#include <algorithm>
#include <chrono>
#include <thread>
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__linux__)
#include <sched.h>
#include <time.h>
#endif

namespace
{
using namespace acceptance;
using Clock = std::chrono::steady_clock;
using U64 = std::uint64_t;
U64 Ns(Clock::time_point a, Clock::time_point b)
{
    return static_cast<U64>(std::chrono::duration_cast<std::chrono::nanoseconds>(b - a).count());
}
U64 Cpu()
{
#if defined(_WIN32)
    ULONG64 cycles = 0;
    REQUIRE(QueryThreadCycleTime(GetCurrentThread(), &cycles));
    return cycles;
#elif defined(__linux__)
    timespec t{};
    REQUIRE(clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t) == 0);
    return static_cast<U64>(t.tv_sec)*1000000000 + static_cast<U64>(t.tv_nsec);
#else
    return 0;
#endif
}
int Processor()
{
#if defined(_WIN32)
    return static_cast<int>(GetCurrentProcessorNumber());
#elif defined(__linux__)
    return sched_getcpu();
#else
    return -1;
#endif
}

struct Sample
{
    U64 Stamp, Wall, CpuDelta, Submit, Begin, VerifyEnd, GC, VM, Alloc;
    int StartCore, EndCore;
};

void Mark(std::string& source, const std::string& line, int slot)
{
    const auto offset = source.find(line);
    REQUIRE(offset != std::string::npos);
    const auto prefix = "_G.LF.native.traceMarker(" + std::to_string(slot);
    source.replace(offset, line.size(), prefix + ", true)\n" + line + "\n" + prefix + ", false)");
}

void Instrument(World& w)
{
    auto& step = w.Vfs.Scripts.at("@luauflow/step.luau");
    Mark(step, "local count, stop = Schema.assertFrame(inbound, frame)", 0);
    Mark(step, "Inbound.dispatchAll(inbound, count, stop)", 1);
    Mark(step, "Timer.fire(Clock.now, Clock.stepCount)", 2);
    Mark(step, "Scheduler.flushResumes()", 3);
    Mark(step, "HFSM.flushPendingTransitions()", 4);
    Mark(step, "    Step.flushPostHooks()", 5);
    auto& entry = w.Vfs.Scripts.at(std::string(Entry));
    if (entry.find("assert(LF.emitSignal(") != std::string::npos)
        Mark(entry, "assert(LF.emitSignal(ctx, payload.Name, payload.Param, payload.Other))", 7);
    Mark(w.Vfs.Scripts.at("@luauflow/inbound.luau"),
        "assert(reader.read(inbound, offset, size, payload, true), \"Invalid inbound payload\")", 6);
}

std::string Fixture(std::string_view mode, unsigned chunk, unsigned frames, unsigned count, unsigned entities)
{
    std::string code = R"lua(
local HFSM = require("@luauflow/hfsm")
local LF = require("@luauflow/core")
local Scheduler = require("@luauflow/scheduler")
local Step = require("@luauflow/step")
local ticks = 0
local function echo(ctx,payload)
)lua";
    if (mode != "noop" && mode != "unbound")
        code += "    assert(LF.emitSignal(ctx, payload.Name, payload.Param, payload.Other))\n";
    else if (mode == "noop") code += "    ticks += 1\n";
    code += R"lua(end
local function sleeper(ctx)
    Scheduler.waitFrames(ctx, ctx.spawnFlags + 1)
    while true do ticks += 1 Scheduler.waitFrames(ctx, 120) end
end
local function active(ctx)
    while true do Scheduler.waitFrames(ctx, 1) ticks += 1 end
end
HFSM.register(LF.name("Echo"), HFSM.define({
    name = "Echo", initial = "Active", stateNames = { "Active" },
    states = { Active = {
)lua";
    if (mode == "view" || mode == "forward")
    {
        const auto off = code.find("HFSM.register(");
        std::string batch = R"lua(
local Core = require("@luauflow-gen/Core.buffer.gen")
local scratch = {}
local function consume(ctx, batch)
    ticks += batch.count
)lua";
        if (mode == "view")
            batch += R"lua(
    local sum = 0
    for i = 1, batch.count do
        assert(batch:read(i, scratch))
        sum += scratch.Param
        echo(ctx, scratch)
    end
    assert(sum == batch.count * (scratch.Param + (batch.count-1) / 2))
)lua";
        else
            batch += "    assert(batch:forward(Core.Id.EmitSignal))\n";
        batch += "end\nStep.onPostStep(function() if LF.frame() > 1 then assert(ticks == 10000) end ticks = 0 end)\n";
        code.insert(off, batch);
        code += "on = { Signal = echo }, eventNames = { \"Signal\" }, onBatch = { Signal = consume },";
    }
    else if (mode == "sleep" || mode == "pace") code += "run = sleeper,";
    else if (mode == "active") code += "run = active,";
    else if (mode != "unbound") code += "on = { Signal = echo }, eventNames = { \"Signal\" },";
    code += " } },\n}))\nLF.name(\"EchoSignal\")\n";
    if (mode == "sleep" || mode == "pace" || mode == "active" || mode == "noop")
    {
        U64 expected = 0;
        if (mode == "noop") expected = U64{count} * frames;
        else if (mode == "active") expected = U64{entities} * frames;
        else for (unsigned i = 0; i < entities; ++i)
            if (frames > i%100) expected += 1 + (frames - i%100 - 1)/120;
        code += "Step.onPostStep(function() if LF.frame() == " + std::to_string(frames+1) +
            " then assert(ticks == " + std::to_string(expected) + ", 'incomplete fixture') end end)\n";
    }
    if (chunk)
    {
        code += "local ring = table.create(8)\nStep.onPostStep(function()\nlocal n = LF.frame()\n";
        if (mode == "burst") code += "if n%600 >= 60 then return end\n";
        code += "ring[n%8+1] = buffer.create(" + std::to_string(chunk) + ")\nend)\n";
    }
    return code;
}

void Print(const std::vector<Sample>& rows, const RuntimeTraceRing& trace, unsigned warm)
{
    std::puts("frame,stamp,wall,cpu,submit,begin,verifyEnd,gc,vm,allocated,core0,core1,staging,seal,resume,validate,tickets,"
        "preflight,dispatch,timer,scheduler,hfsm,post,decode,write,interrupts,safepoints,clocks,steps,assists,cycles,heap,freed,"
        "pause,mark,remark,atomic,sweep,assistPause,assistMark,assistRemark,assistAtomic,assistSweep,gcBudgetKB");
    for (std::size_t i = 0; i < rows.size(); ++i)
    {
        const auto& s = rows[i];
        std::printf("%zu", i + warm + 2);
        auto emit = [](U64 value) { std::printf(",%llu", static_cast<unsigned long long>(value)); };
        for (auto v : {s.Stamp, s.Wall, s.CpuDelta, s.Submit, s.Begin, s.VerifyEnd, s.GC, s.VM, s.Alloc}) emit(v);
        std::printf(",%d,%d", s.StartCore, s.EndCore);
        RuntimeFrameTrace none{};
        const auto& t = trace.Capacity ? trace.Frames[(trace.Written - rows.size() + i) % trace.Capacity] : none;
        if (trace.Capacity)
        {
            REQUIRE(t.Frame == i + warm + 2 && t.RuntimeId != 0 && t.ExplicitGC == s.GC);
            REQUIRE(t.Safepoints && (t.ScriptMask & 63u) == 63u && t.HeapBytes);
        }
        for (auto v : {t.Staging,t.Seal,t.Resume,t.Validate,t.Tickets}) emit(v);
        for (auto v : t.Script) emit(v);
        for (auto v : {t.Interrupts,t.Safepoints,t.ClockReads,t.GCSteps,t.Assists,t.Cycles,t.HeapBytes,t.FreedBytes}) emit(v);
        for (auto v : t.GCPhase) emit(v);
        for (auto v : t.AssistPhase) emit(v);
        emit(t.GCBudgetKB);
        std::puts("");
    }
}
}

int main(int argc, char** argv)
{
    using namespace acceptance;
    REQUIRE(argc == 12 || argc == 13);
    const std::string_view mode(argv[1]);
    auto arg = [argv](int index) { return static_cast<unsigned>(std::strtoul(argv[index], nullptr, 10)); };
    const auto count = arg(2), entities = arg(3), warm = arg(4), n = arg(5);
    const bool detail = arg(9) != 0;
    REQUIRE(n && n <= 1000000 && warm <= 1000000 && count <= 10000 && entities <= 10000 && (entities || !count));
    std::vector<Sample> rows(n);
    std::vector<RuntimeFrameTrace> buffer(detail ? n : 0);
    RuntimeTraceRing trace{buffer.data(), buffer.size()};
    World w;
    if (argc == 13)
    {
        REQUIRE(std::filesystem::is_directory(argv[12]));
        // A saved executable must use the matching framework revision.
        const std::filesystem::path path(argv[12]);
        w.Vfs.Scripts.clear();
        for (const auto& file : std::filesystem::directory_iterator(path / "LuauFlow"))
            if (file.path().extension() == ".luau")
                w.Vfs.Scripts.emplace("@luauflow/" + file.path().filename().string(), ReadTextFile(file.path()));
        w.Vfs.Scripts["@luauflow-gen/Core.buffer.gen.luau"] = ReadTextFile(path / "Generated/Core.buffer.gen.luau");
    }
    w.SetEntry(entities || arg(8) ? Fixture(mode,arg(8),warm+n,count,entities) : "");
    if (detail)
    {
        w.Config.Trace = &trace;
        Instrument(w);
    }
    if (count)
        w.Config.MaxBufferBytes = w.Config.InitialInboundBytes = w.Config.InitialOutboundBytes =
            32u + (std::max)(count, 10000u) * 28u;
    w.Config.EnableNativeCodegen = arg(6) != 0;
    w.Config.WatchdogMs = arg(7);
    if (mode == "callback") w.Config.EnableNumericEval = true;
    if (mode == "budget")
    {
        RuntimePolicy policy;
        policy.Limits.MaxExecutionSafepoints = 1000000000;
        REQUIRE(w.Vm.SetPolicy(policy));
    }
    if (arg(10)) w.Config.PerformanceConfig.WatchdogClockInterval = arg(10);
    REQUIRE(arg(11) <= 1);
    if (arg(11)) w.Config.PerformanceConfig.GarbageCollection = GCMode::Fixed;
    w.Boot();
    if (w.Config.EnableNativeCodegen)
    {
        // Generated Wire modules opt into CodeGen. Reject silent interpreter fallback
        // before warmup so an unsupported host cannot publish a native measurement.
        REQUIRE(w.Vm.GetBootTimings().CodegenMs > 0);
        REQUIRE(w.Vfs.Log.find("Luau CodeGen compilation failed") == std::string::npos);
    }
    std::vector<Handle> ids;
    for (unsigned i = 0; i < entities; ++i) ids.push_back(w.Spawn("Echo",i%100));
    const Handle other = count ? w.Spawn("Echo") : Handle{};
    w.Step();
    const auto name = w.Vm.GetNameTable().Find("EchoSignal");
    const bool reply = mode != "noop" && mode != "unbound";
    U64 lastAlloc = 0, lastGC = 0;
    auto epoch = Clock::now();
    for (unsigned frame = 0; frame < n + warm; ++frame)
    {
        if (frame == warm)
        {
            if (mode == "sleep" || mode == "pace") REQUIRE(w.Vm.CollectGarbage());
            lastAlloc = w.Vm.GetStats().AllocatedBytes;
            lastGC = w.Vm.GetStats().GCNanoseconds;
            epoch = Clock::now();
        }
        const int core = Processor();
        const auto cpu = Cpu();
        const auto start = Clock::now();
        for (unsigned j = 0; j < count; ++j)
            w.Send(entities == 1 ? ids[0] : ids[j%entities],Core::Signal{name,-static_cast<std::int32_t>(j),other});
        const auto sent = count ? Clock::now() : start;
        auto begun = sent;
        if (!count)
            REQUIRE(w.Vm.Step(w.LogicDt,++w.Frame).Status == StepStatus::Ok);
        else
        {
            w.Begin(reply ? count : 0);
            begun = Clock::now();
            FrameReader in(RuntimeTestAccess::Inbound(w.Vm)), out(w.Vm.GetOutboundView());
            for (unsigned j = 0; j < count; ++j)
            {
                const auto subject = entities == 1 ? ids[0] : ids[j%entities];
                const auto a = in.Next();
                const auto p = Payload<Core::Signal>(a);
                REQUIRE(a.Target == subject && p.Name == name && p.Param == -static_cast<std::int32_t>(j));
                REQUIRE(ReadUnaligned<Handle>(a.Payload + offsetof(Core::Signal,Other)) == other);
                if (!reply) continue;
                const auto b = out.Next();
                const auto r = Payload<Core::EmitSignal>(b);
                REQUIRE(b.Target.Raw == subject.GetEntityId() && r.Name == name && r.Param == p.Param);
                REQUIRE(ReadUnaligned<Handle>(b.Payload + offsetof(Core::EmitSignal,Other)).Raw == other.GetEntityId());
            }
            in.ExpectEnd();
            out.ExpectEnd();
            w.Vm.EndStep();
        }
        const auto finish = Clock::now();
        const auto spent = Cpu() - cpu;
        const int to = Processor();
        REQUIRE(w.Vm.GetState() == RuntimeState::Running);
        if (frame >= warm)
        {
            const auto& stats = w.Vm.GetStats();
            rows[frame-warm] = {Ns({}, start),Ns(start,finish),spent,Ns(start,sent),Ns(sent,begun),Ns(begun,finish),
                stats.GCNanoseconds-lastGC,stats.VMBytes,stats.AllocatedBytes-lastAlloc,core,to};
            lastGC = stats.GCNanoseconds;
            lastAlloc = stats.AllocatedBytes;
            if (mode == "pace")
                std::this_thread::sleep_until(epoch + std::chrono::nanoseconds(1000000000ULL*(frame-warm+1)/60));
        }
    }
    std::vector<U64> targets;
    for (auto id : ids) targets.push_back(id.GetEntityId());
    std::vector<EntityDebugSnapshot> snapshots;
    REQUIRE(w.Vm.GetEntityDebugSnapshots(targets, snapshots) && snapshots.size() == targets.size());
    for (const auto& s : snapshots) REQUIRE(s.ActivePath && !s.Faulted);
    Print(rows, trace, warm);
    if (mode == "trace")
    {
        const auto before = trace.Written;
        REQUIRE(w.Vm.Reboot());
        w.Frame = 0;
        w.Step();
        REQUIRE(trace.Written == before + 1);
        w.Vm.Shutdown();
        w.Vfs.Scripts.clear();
        LoadFrameworkScripts(w.Vfs, false);
        w.SetEntry("");
        REQUIRE(w.Vm.Reboot());
        w.Frame = 0;
        w.Step();
        REQUIRE(trace.Written == before + 1);
    }
}

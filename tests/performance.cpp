// Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
#include "core_acceptance.hpp"
#include <algorithm>
#include <chrono>
#include <thread>
#include <memory>
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__linux__)
#include <sched.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <time.h>
#endif

#include "performance_probe.hpp"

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

void StampGC(lf::GCTraceStamp& out) noexcept
{
    probe::SampleGC();
    out.Stamp = Ns({}, Clock::now());
    out.Cpu = Cpu();
    out.Processor = Processor();
#if defined(_WIN32)
    out.ThreadId = GetCurrentThreadId();
#elif defined(__linux__)
    out.ThreadId = static_cast<U64>(syscall(SYS_gettid));
#endif
}

struct Sample
{
    U64 Stamp, Wall, CpuDelta, Submit, Begin, VerifyEnd, GC, VM, Alloc;
    int StartCore, EndCore;
    U64 PeakVM; // runtime high-water mark including Boot and warmup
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

// Each fixture runs its own 10K loop. The timings overlap by design.
std::string RowCost(std::string_view mode)
{
    std::string code = R"lua(
local Step = require("@luauflow/step")
local Wire = require("@luauflow/wire")
local Schema = require("@luauflow/schema")
local Entity = require("@luauflow/entity")
local HFSM = require("@luauflow/hfsm")
local Debug = require("@luauflow/debug")
local Core = require("@luauflow-gen/Core.buffer.gen")
local reads = Core.read_Signal
local writes=Core.write_EmitSignal
local x=buffer.create(280032)
local y=buffer.create(280032)
local w=Wire.newWriter(nil)
local p={Name=75, Param=1, Other=16777218}
local function f(c, v) c.bb.sum += v.Param end
local m=HFSM.define({name='Test',initial='A',stateNames={'A'},states={A={eventNames={'Signal'},on={Signal=f}}}})
local ctx=Entity.create(16777217,nil,1,1,m,0,1)
HFSM.spawn(ctx)
local meta=Core.Meta[Core.Id.Signal]
for i=1,10000 do
 local o=32+(i-1)*28
 buffer.writeu16(x,o,Core.Id.Signal)
 buffer.writeu16(x,o+2,16)
 buffer.writeu32(x,o+4,ctx.id)
 buffer.writeu32(x,o+12,75)
 buffer.writei32(x,o+16,i)
 buffer.writeu32(x,o+20,16777218)
end
Step.onPostStep(function()
 Wire.bind(w,y,1,1,1,1)
 ctx.bb.sum=0
 local sum=0
 for i=1,10000 do
  local o=32+(i-1)*28
)lua";
    std::string_view work, expected;
    if (mode == "row-header")
    {
        work = R"lua(sum += buffer.readu16(x,o)+buffer.readu16(x,o+2)+buffer.readu32(x,o+4)+buffer.readu16(x,o+8)*4294967296)lua";
        expected = "assert(sum==10000*(Core.Id.Signal+16+16777217))";
    }
    if (mode == "row-read")
    {
        work = R"lua(assert(reads(x,o+12,16,p,true)) sum+=p.Param)lua";
        expected = "assert(sum==50005000)";
    }
    if (mode == "row-guardclearread")
    {
        work = R"lua(assert(not table.isfrozen(p) and getmetatable(p)==nil) table.clear(p) assert(reads(x,o+12,16,p,true)) sum+=p.Param)lua";
        expected = "assert(sum==50005000)";
    }
    if (mode == "row-lookup")
    {
        work = R"lua(local c=Entity.find(ctx.id) if c and not rawget(c,"_faulted") then sum+=i end)lua";
        expected = "assert(sum==50005000)";
    }
    if (mode == "row-call")
    {
        work = R"lua(f(ctx,p))lua";
        expected = "assert(ctx.bb.sum==10000)";
    }
    if (mode == "row-pcall")
    {
        work = R"lua(assert(pcall(f,ctx,p)))lua";
        expected = "assert(ctx.bb.sum==10000)";
    }
    if (mode == "row-protected")
    {
        work = R"lua(assert(Debug.protect(HFSM.dispatch,ctx,"Signal",p,75,nil,meta,nil,nil)))lua";
        expected = "assert(ctx.bb.sum==10000)";
    }
    if (mode == "row-routewrite")
    {
        work = R"lua(assert(Schema.core().write_EmitSignal(w,ctx.id,75,-i,p.Other)))lua";
        expected = "assert(w.count==10000 and buffer.readi32(y,280020)==-10000)";
    }
    REQUIRE(!work.empty());
    code += work;
    code += "\n end\n ";
    code += expected;
    return code + "\nend)\n";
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
    if (mode == "capacity")
        code += "    if ticks == 0 then for i=1," + std::to_string(chunk) +
            " do payload[i]=i end ticks=1 end\n";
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
    if (mode == "map" || mode == "transform" || mode == "reference" || mode == "mixed")
    {
        code.insert(code.find("HFSM.register("), "local Core = require('@luauflow-gen/Core.buffer.gen')\n");
        code += "on = {Signal=HFSM.map(Core.Id.Signal,Core.Id.EmitSignal,{Name='Name',Other='Other',Param=";
        code += mode == "transform" ? "HFSM.addI32('Param',1)" : "'Param'";
        code += "})";
        if (mode == "mixed")
            code += ", Perceived=HFSM.map(Core.Id.Perceived,Core.Id.EmitSignal,{Name=LF.name('EchoSignal'),Other='Other',Param=17})";
        code += "}, eventNames = { 'Signal'";
        if (mode == "mixed") code += ", 'Perceived'";
        code += " },";
    }
    else if (mode == "view" || mode == "forward")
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
    else if (mode == "wait") code += R"lua(run = function(ctx)
        while true do
            local p = Scheduler.waitEvent(ctx, "Signal")
            assert(p and p.Param == 0)
            ticks += 1
        end
    end,)lua";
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
    if (mode == "wait") code += "Step.onPostStep(function() if LF.frame()>1 then assert(ticks==LF.frame()-1) end end)\n";
    if (chunk && mode != "capacity")
    {
        code += "local ring = table.create(8)\nStep.onPostStep(function()\nlocal n = LF.frame()\n";
        if (mode == "burst") code += "if n%600 >= 60 then return end\n";
        code += "ring[n%8+1] = buffer.create(" + std::to_string(chunk) + ")\nend)\n";
    }
    return code;
}

void Print(const std::vector<Sample>& rows, const RuntimeTraceRing& trace, unsigned warm,
           const std::vector<probe::Frame>& probes, unsigned world, bool detail)
{
    std::printf("frame,stamp,wall,cpu,submit,begin,verifyEnd,gc,vm,allocated,core0,core1,staging,seal,resume,validate,tickets,"
        "preflight,dispatch,timer,scheduler,hfsm,post,decode,write,interrupts,safepoints,clocks,steps,assists,cycles,heap,freed,"
        "pause,mark,remark,atomic,sweep,assistPause,assistMark,assistRemark,assistAtomic,assistSweep,gcBudgetKB,"
        "gcStart,gcEnd,gcCpu,gcTid,gcCore0,gcCore1,heapBeforeGC,gcWorkKB,gcSegments,gcReason,"
        "gcNewBytes,gcLiveHeap,gcDebtBytes,gcCycleFrames,gcGrowingCycles,peakVM");
    if (!probes.empty())
        std::printf(",runtimeId,world,voluntary,involuntary,minor,major,threadNs,rawDelta,"
                    "gcVoluntary,gcInvoluntary,gcMinor,gcMajor,gcThreadNs,gcRawDelta");
    std::puts("");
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
            REQUIRE(t.Safepoints && t.HeapBytes);
            REQUIRE(detail ? (t.ScriptMask & 63u) == 63u : !t.ScriptMask);
        }
        for (auto v : {t.Staging,t.Seal,t.Resume,t.Validate,t.Tickets}) emit(v);
        for (auto v : t.Script) emit(v);
        for (auto v : {t.Interrupts,t.Safepoints,t.ClockReads,t.GCSteps,t.Assists,t.Cycles,t.HeapBytes,t.FreedBytes}) emit(v);
        for (auto v : t.GCPhase) emit(v);
        for (auto v : t.AssistPhase) emit(v);
        emit(t.GCBudgetKB);
        emit(t.GCStart.Stamp);
        emit(t.GCEnd.Stamp);
        emit(t.GCEnd.Cpu - t.GCStart.Cpu);
        emit(t.GCStart.ThreadId);
        std::printf(",%d,%d", t.GCStart.Processor, t.GCEnd.Processor);
        emit(t.HeapBeforeGC);
        emit(t.GCWorkKB);
        emit(t.GCSegments);
        emit(static_cast<unsigned>(t.GCSchedule));
        emit(t.GCNewBytes);
        emit(t.GCLiveHeap);
        emit(t.GCDebtBytes);
        emit(t.GCCycleFrames);
        emit(t.GCGrowingCycles);
        emit(s.PeakVM);
        if (!probes.empty())
        {
            emit(t.RuntimeId);
            emit(world);
            REQUIRE((probes[i].Samples == 2) == (t.GCSegments != 0));
            probe::EmitFrame(probes[i]);
        }
        std::puts("");
    }
}

// Four live worlds with interleaved Steps, separate frame samples and per-world gates.
void MultiPressure(World& source, unsigned warm, unsigned n, bool traceGC, bool detail)
{
    struct Instance
    {
        std::vector<RuntimeFrameTrace> Frames;
        std::vector<Sample> Samples;
        std::vector<probe::Frame> Probes;
        RuntimeTraceRing Trace{};
        World W{false, false}; // Copy the selected scripts from the parent, never open the source tree.
    };
    auto instances = std::make_unique<Instance[]>(4);
    const unsigned chunks[] = {0,1024,8192,65536};
    for (unsigned i = 0; i < 4; ++i)
    {
        auto& instance = instances[i];
        auto& w = instance.W;
        w.Vfs.Scripts = source.Vfs.Scripts;
        w.SetEntry(i ? Fixture("pressure",chunks[i],n+warm,0,0) : "");
        w.Config.PerformanceConfig = source.Config.PerformanceConfig;
        w.Config.EnableNativeCodegen = source.Config.EnableNativeCodegen;
        w.Config.WatchdogMs = source.Config.WatchdogMs;
        instance.Samples.resize(n);
        if (traceGC)
        {
            instance.Probes.resize(n);
            instance.Frames.resize(n);
            instance.Trace = {instance.Frames.data(), n, 0, StampGC};
            w.Config.Trace = &instance.Trace;
            if (detail) Instrument(w);
        }
        w.Boot();
        std::fprintf(stderr, "LF_WORLD %u %u\n", i, chunks[i]);
        w.Step();
    }
    for (unsigned frame=0; frame<n+warm; ++frame)
    {
        for (unsigned i=0; i<4; ++i)
        {
            auto& w = instances[i].W;
            const auto& stats = w.Vm.GetStats();
            const auto lastAlloc = stats.AllocatedBytes, lastGC = stats.GCNanoseconds;
            if (traceGC && frame >= warm) probe::Begin(instances[i].Probes[frame-warm]);
            const int core = Processor();
            const auto cpu = Cpu();
            const auto start = Clock::now();
            REQUIRE(w.Vm.Step(w.LogicDt,++w.Frame).Status == StepStatus::Ok);
            const auto finish = Clock::now();
            const auto spent = Cpu() - cpu;
            const int to = Processor();
            if (traceGC && frame >= warm) probe::End();
            REQUIRE(w.Vm.GetState() == RuntimeState::Running && !stats.AllocationFailures);
            if (frame >= warm)
                instances[i].Samples[frame-warm] = {Ns({},start),Ns(start,finish),spent,0,0,Ns(start,finish),
                    stats.GCNanoseconds-lastGC,stats.VMBytes,stats.AllocatedBytes-lastAlloc,core,to,stats.PeakVMBytes};
        }
    }
    for (unsigned i=0; i<4; ++i)
        Print(instances[i].Samples, instances[i].Trace, warm, instances[i].Probes, i, detail);
}
}

int main(int argc, char** argv)
{
    using namespace acceptance;
    REQUIRE(argc == 12 || argc == 13 || argc == 14);
    const std::string_view mode(argv[1]);
    auto arg = [argv](int index) { return static_cast<unsigned>(std::strtoul(argv[index], nullptr, 10)); };
    const auto count = arg(2), entities = arg(3), warm = arg(4), n = arg(5);
    if (mode == "control" || mode == "calibrate" || mode == "selftest")
    {
        probe::Control(n, mode == "calibrate", mode == "selftest");
        return 0;
    }
    REQUIRE(arg(9) <= 2);
    const bool traceGC = arg(9) != 0, detail = arg(9) == 1;
    if (traceGC) probe::Identity();
    REQUIRE(n && n <= 1000000 && warm <= 1000000 && count <= 10000 && entities <= 10000 && (entities || !count));
    std::vector<Sample> rows(n);
    std::vector<probe::Frame> probes(traceGC && mode != "multi" ? n : 0);
    std::vector<RuntimeFrameTrace> buffer(probes.size());
    RuntimeTraceRing trace{buffer.data(), buffer.size()};
    World w(false, argc < 13);
    if (argc >= 13)
    {
        REQUIRE(std::filesystem::is_directory(argv[12]));
        // A saved executable must use the matching framework revision.
        const std::filesystem::path path(argv[12]);
        for (const auto& file : std::filesystem::directory_iterator(path / "LuauFlow"))
            if (file.path().extension() == ".luau")
                w.Vfs.Scripts.emplace("@luauflow/" + file.path().filename().string(), ReadTextFile(file.path()));
        w.Vfs.Scripts["@luauflow-gen/Core.buffer.gen.luau"] = ReadTextFile(path / "Generated/Core.buffer.gen.luau");
    }
    w.SetEntry(mode.starts_with("row-") ? RowCost(mode) : entities || arg(8) ? Fixture(mode,arg(8),warm+n,count,entities) : "");
    if (mode == "reference")
    {
        // A custom writer forces the ordinary protected reference path for this same declaration.
        auto& script = w.Vfs.Scripts.at("@luauflow-gen/Core.buffer.gen.luau");
        script.insert(script.find("return table.freeze(M)"),
            "local original = M.write_EmitSignal\nM.write_EmitSignal = function(...) return original(...) end\n");
    }
    if (traceGC && mode != "multi")
    {
        trace.SampleGC = StampGC;
        w.Config.Trace = &trace;
        if (detail) Instrument(w);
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
    if (argc == 14)
    {
        REQUIRE(mode == "pressure" || mode == "burst");
        w.Config.GCStepBudgetKB = arg(13);
    }
    if (mode.starts_with("row-")) w.Config.GCStepBudgetKB = 0;
    const bool multi = mode == "multi";
    if (!multi) w.Boot();
    std::fprintf(stderr, "LF_PERF %s %u %u %u %u %u %u\n", argv[1], unsigned(w.Config.EnableNativeCodegen),
        w.Config.WatchdogMs, w.Config.PerformanceConfig.WatchdogClockInterval,
        unsigned(w.Config.PerformanceConfig.GarbageCollection == GCMode::Fixed), w.Config.GCStepBudgetKB, arg(9));
    std::fprintf(stderr, "LF_CASE %u %u %u %u %u\n", count, entities, warm, n, arg(8));
    if (multi)
    {
        REQUIRE(!count && !entities && !w.Config.EnableNativeCodegen);
        MultiPressure(w, warm, n, traceGC, detail);
        return 0;
    }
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
    const bool mapped = mode == "map" || mode == "mixed" || mode == "transform";
    const bool mixed = mode == "mixed";
    const int increment = mode == "transform" ? 1 : 0;
    const bool reply = mode != "noop" && mode != "unbound" && mode != "wait";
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
        if (traceGC && frame >= warm) probe::Begin(probes[frame-warm]);
        const int core = Processor();
        const auto cpu = Cpu();
        const auto start = Clock::now();
        for (unsigned j = 0; j < count; ++j)
        {
            const auto subject = entities == 1 ? ids[0] : ids[j%entities];
            if (mixed && j % 7 == 0) w.Send(subject, Core::Perceived{other, 1, true});
            else w.Send(subject, Core::Signal{name,-static_cast<std::int32_t>(j),other});
        }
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
                REQUIRE(a.Target == subject);
                const bool perceived = mixed && j % 7 == 0;
                if (perceived)
                {
                    const auto p = Payload<Core::Perceived>(a);
                    REQUIRE(p.Sense == 1 && p.Gained && ReadUnaligned<Handle>(a.Payload) == other);
                }
                else
                {
                    const auto p = Payload<Core::Signal>(a);
                    REQUIRE(p.Name == name && p.Param == -static_cast<std::int32_t>(j));
                    REQUIRE(ReadUnaligned<Handle>(a.Payload + offsetof(Core::Signal,Other)) == other);
                }
                if (!reply) continue;
                const auto b = out.Next();
                const auto r = Payload<Core::EmitSignal>(b);
                REQUIRE(b.Target.Raw == subject.GetEntityId() && r.Name == name && r.Param == (perceived ? 17 : increment - static_cast<std::int32_t>(j)));
                REQUIRE(ReadUnaligned<Handle>(b.Payload + offsetof(Core::EmitSignal,Other)).Raw == other.GetEntityId());
            }
            in.ExpectEnd();
            out.ExpectEnd();
            REQUIRE(w.Vm.GetStats().NativeMappedRows == (mapped ? U64{count} * (frame + 1) : 0));
            REQUIRE(!w.Vm.GetStats().OverflowCount && !w.Vm.GetStats().GhostDrops);
            w.Vm.EndStep();
        }
        const auto finish = Clock::now();
        const auto spent = Cpu() - cpu;
        const int to = Processor();
        if (traceGC && frame >= warm) probe::End();
        REQUIRE(w.Vm.GetState() == RuntimeState::Running && !w.Vm.GetStats().AllocationFailures);
        if (frame >= warm)
        {
            const auto& stats = w.Vm.GetStats();
            rows[frame-warm] = {Ns({}, start),Ns(start,finish),spent,Ns(start,sent),Ns(sent,begun),Ns(begun,finish),
                stats.GCNanoseconds-lastGC,stats.VMBytes,stats.AllocatedBytes-lastAlloc,core,to,stats.PeakVMBytes};
            lastGC = stats.GCNanoseconds;
            lastAlloc = stats.AllocatedBytes;
            if (mode == "pace" || mode == "pacealloc")
                std::this_thread::sleep_until(epoch + std::chrono::nanoseconds(1000000000ULL*(frame-warm+1)/60));
        }
    }
    if (mode == "pace" || mode == "pacealloc")
        std::fprintf(stderr, "LF_PACED_NS %llu\n", static_cast<unsigned long long>(Ns(epoch, Clock::now())));
    std::vector<U64> targets;
    for (auto id : ids) targets.push_back(id.GetEntityId());
    std::vector<EntityDebugSnapshot> snapshots;
    REQUIRE(w.Vm.GetEntityDebugSnapshots(targets, snapshots) && snapshots.size() == targets.size());
    for (const auto& s : snapshots) REQUIRE(s.ActivePath && !s.Faulted);
    Print(rows, trace, warm, probes, 0, detail);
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

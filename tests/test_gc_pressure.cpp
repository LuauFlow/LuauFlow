// Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
#include "core_acceptance.hpp"
#include <algorithm>
#include <chrono>
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__linux__)
#include <time.h>
#endif

namespace acceptance
{
namespace
{
using Number = std::uint64_t;
using Clock = std::chrono::steady_clock;

void CpuStamp(GCTraceStamp& stamp) noexcept
{
#if defined(_WIN32)
    ULONG64 cycles = 0;
    REQUIRE(QueryThreadCycleTime(GetCurrentThread(), &cycles));
    stamp.Cpu = cycles;
#elif defined(__linux__)
    timespec t{};
    REQUIRE(clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t) == 0);
    stamp.Cpu = Number(t.tv_sec) * 1000000000ULL + Number(t.tv_nsec);
#else
    (void)stamp;
#endif
}

constexpr auto Framework = R"lua(
local LF = require("@luauflow/core")
local Step = require("@luauflow/step")
local HFSM = require("@luauflow/hfsm")
local Scheduler = require("@luauflow/scheduler")
)lua";

struct Pressure
{
    RuntimeFrameTrace Row{};
    RuntimeTraceRing Ring{&Row, 1, 0, CpuStamp};
    World W;
    std::array<Number, 5> Phases{}, AtPeak{};
    Number Peak = 0, CpuAtPeak = 0, PeakCpu = 0, Assist = 0, Assists = 0;
    Number Cycles = 0, Bytes = 0, Baseline = 0, MaxVM = 0, PeakFrame = 0;
    std::vector<Number> VmSamples;
    std::vector<Number> Latency;

    void Begin(const std::string& fixture, unsigned budget = 64)
    {
        W.Config.Trace = &Ring;
        W.Config.GCStepBudgetKB = budget;
        W.SetEntry(Framework + fixture);
        W.Boot();
        REQUIRE(W.Vm.CollectGarbage());
        Baseline = W.Vm.GetStats().VMBytes;
        Latency.reserve(4096);
        VmSamples.reserve(4096);
    }

    void Tick()
    {
        const auto start = Clock::now();
        W.Step();
        Latency.push_back(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count());
        REQUIRE(Row.RuntimeId == W.Vm.GetRuntimeId() && Row.Frame == W.Frame);
        REQUIRE(Row.GCWorkKB <= Row.GCBudgetKB && Row.GCBudgetKB <= W.Config.GCStepBudgetKB);
        REQUIRE(!W.Vm.GetStats().AllocationFailures && Row.GCEnd.Cpu >= Row.GCStart.Cpu);
        const auto cpu = Row.GCEnd.Cpu - Row.GCStart.Cpu;
        if (Row.ExplicitGC > Peak)
        {
            Peak = Row.ExplicitGC;
            PeakFrame = Row.Frame;
            AtPeak = Row.GCPhase;
            CpuAtPeak = cpu;
        }
        PeakCpu = std::max(PeakCpu, cpu);
        MaxVM = std::max(MaxVM, Row.VMBytes);
        VmSamples.push_back(Row.VMBytes);
        for (unsigned j = 0; j < Phases.size(); ++j)
        {
            Phases[j] += Row.GCPhase[j];
            Assist += Row.AssistPhase[j];
        }
        Cycles += Row.Cycles;
        Bytes += Row.AllocatedBytes;
        Assists += Row.Assists;
    }

    void Drive(unsigned count)
    {
        for (unsigned i = 0; i < count; ++i)
            Tick();
    }

    void Finish(const char* name)
    {
        REQUIRE(!Latency.empty() && W.Vm.CollectGarbage());
        std::sort(Latency.begin(), Latency.end());
        auto out = [](Number v) { std::printf(" %llu", static_cast<unsigned long long>(v)); };
        // CPU columns are thread cycles on Windows, thread ns on Linux. Phase times are inclusive wall ns.
        std::printf("LF_PRESSURE %s", name);
        for (Number n : {Number(Latency.size()), PeakFrame, Peak, CpuAtPeak, PeakCpu, MaxVM,
                         Baseline, VmSamples[VmSamples.size() / 2], Number(W.Vm.GetStats().VMBytes), Bytes, Cycles, Assists, Assist,
                         Latency[(Latency.size() * 99 + 99) / 100 - 1]}) out(n);
        for (Number n : Phases) out(n);
        for (Number n : AtPeak) out(n);
        std::puts("");
        REQUIRE(Cycles > 0 && !W.Vm.GetStats().AllocationFailures);
    }
};

void CheckActive(Pressure& p, std::span<const Handle> handles)
{
    std::vector<Number> ids;
    for (auto h : handles) ids.push_back(h.GetEntityId());
    std::vector<EntityDebugSnapshot> states;
    REQUIRE(p.W.Vm.GetEntityDebugSnapshots(ids, states) && states.size() == handles.size());
    for (const auto& s : states) REQUIRE(!s.Faulted && s.ActivePath);
}

constexpr const char* churn = R"lua(
local ring = table.create(8)
Step.onPostStep(function()
    local f = LF.frame()
    ring[1+f%8] = buffer.create(65536)
end)
)lua";
}

void GCLargeLiveHeap()
{
    Pressure p;
    p.Begin(R"lua(
local live, scratch = table.create(12000), table.create(8)
for i=1,12000 do live[i] = { i, buffer.create(128), i+1 } end
Step.onPostStep(function()
    local f = LF.frame()
    local item = live[1+f%12000]
    assert(item[1] == 1+f%12000)
    scratch[1+f%8] = buffer.create(16384)
end)
)lua");
    p.Drive(1200);
    p.Finish("live");
    REQUIRE(p.Baseline > 2500000 && p.Phases[1] && p.W.Vm.GetStats().VMBytes <= p.Baseline + 524288);
}

void GCLargeTableTraversal()
{
    Pressure p;
    p.Begin(R"lua(
local a, hash = table.create(32768, 1), {}
for i=1,8192 do hash[-i] = i end
Step.onPostStep(function()
    local f = LF.frame()
    a[1 + f%32768] = hash[-1 - f%8192]
    hash[0] = buffer.create(8192)
end)
)lua");
    p.Drive(1000);
    p.Finish("table");
    REQUIRE(p.Phases[1] && p.Bytes > 8000000 && p.W.Vm.GetStats().VMBytes <= p.Baseline + 262144);
}

void GCCoroutineStackPressure()
{
    Pressure p;
    p.Begin(R"lua(
local function descend(ctx, n)
    local saved = ctx.spawnFlags + n
    if n == 0 then
        while true do Scheduler.waitFrames(ctx, 31) end
    else
        descend(ctx, n-1)
    end
    return saved
end
local function run(ctx) descend(ctx, 12) end
HFSM.register(LF.name("Deep"), HFSM.define({name="Deep",initial="A",stateNames={"A"},states={A={run=run}}}))
local ring = table.create(4)
Step.onPostStep(function() local i = LF.frame()%4+1 ring[i] = buffer.create(32768) end)
)lua");
    std::vector<Handle> handles;
    for (unsigned i = 0; i < 512; ++i)
        handles.push_back(p.W.Spawn("Deep", i));
    p.Drive(900);
    CheckActive(p, handles);
    for (auto h : handles) REQUIRE(p.W.Vm.DestroyEntity(h, 0));
    p.Drive(240);
    p.Finish("stacks");
    REQUIRE(p.Phases[2] + p.Phases[3] > 0 && p.MaxVM > p.Baseline);
}

void GCAtomicPressure()
{
    Pressure p;
    p.Begin(R"lua(
local weak = setmetatable(table.create(4096), {__mode="v"})
local live, counter = {}, 0
Step.onPostStep(function()
    for i=1,64 do
        counter += 1
        local index = counter % 4096 + 1
        weak[index] = { counter }
        live[counter % 256 + 1] = weak[index]
    end
    if LF.frame() == 800 then assert(weak[1] == nil) end
end)
)lua");
    p.Drive(800);
    p.Finish("atomic");
    REQUIRE(p.Phases[3] > 0 && p.Cycles > 5);
}

void GCSweepPressure()
{
    Pressure p;
    p.Begin(R"lua(
local slots = table.create(1024)
Step.onPostStep(function()
    local n = LF.frame()%48
    if n == 1 then
        for i=1,1024 do slots[i] = { buffer.create(128), i } end
    elseif n == 3 then
        table.clear(slots)
    end
end)
)lua");
    p.Drive(1200);
    p.Finish("sweep");
    REQUIRE(p.Phases[4] && p.Bytes > 3000000 && p.W.Vm.GetStats().VMBytes <= p.Baseline + 262144);
}

void GCBurstLifecycle()
{
    Pressure p;
    const std::string entry = R"lua(
local function wait(ctx)
    while true do Scheduler.waitFrames(ctx, 4) end
end
HFSM.register(LF.name("Short"), HFSM.define({name="Short",initial="A",stateNames={"A"},states={A={run=wait}}}))
)lua";
    p.Begin(entry);
    Number settled = 0;
    for (int i = 0; i < 12; ++i)
    {
        std::array<Handle, 128> handles;
        for (auto& h : handles) h = p.W.Spawn("Short");
        p.Drive(6);
        if (i == 5)
        {
            p.W.SetEntry(Framework + entry + "\nlocal reloaded = true");
            const std::string_view changed[] = {Entry};
            HotReloadResult reload;
            REQUIRE(p.W.Vm.HotReload(changed, reload) == HotReloadStatus::Ok);
            p.Tick();
        }
        CheckActive(p, handles);
        for (auto h : handles) REQUIRE(p.W.Vm.DestroyEntity(h, 0));
        p.Drive(36);
        if (i == 7)
        {
            REQUIRE(p.W.Vm.CollectGarbage());
            settled = p.W.Vm.GetStats().VMBytes;
        }
    }
    p.Finish("lifecycle");
    REQUIRE(settled && p.W.Vm.GetStats().VMBytes <= settled + 524288);
}

void GCAssistTransfer()
{
    Pressure normal, control;
    normal.Begin(churn);
    control.Begin(churn, 0);
    normal.Drive(1800);
    control.Drive(1800);
    normal.Finish("allocation");
    control.Finish("automatic");
    REQUIRE(normal.Assists == 0 && normal.Peak && normal.Bytes >= 1800ULL * 65536);
    REQUIRE(control.Bytes >= 1800ULL * 65536 && control.Peak == 0 && control.Assists && control.Assist);
    REQUIRE(normal.W.Vm.GetStats().VMBytes <= normal.Baseline + 1048576);
}

void GCMultiRuntimeIsolation()
{
    Pressure worlds[4];
    worlds[0].Begin(churn);
    worlds[1].Begin(churn, 0);
    worlds[2].Begin("");
    worlds[3].Begin(R"lua(
local live = table.create(8)
Step.onPostStep(function() live[1+LF.frame()%8] = buffer.create(1024) end)
)lua");
    for (auto& a : worlds)
        for (auto& b : worlds)
            if (&a != &b) REQUIRE(a.W.Vm.GetRuntimeId() != b.W.Vm.GetRuntimeId());
    unsigned distinct = 0;
    for (int i = 0; i < 1200; ++i)
    {
        for (auto& w : worlds) w.Tick();
        distinct += worlds[0].Row.GCBudgetKB == 64 && !worlds[1].Row.GCBudgetKB &&
            worlds[2].Row.GCBudgetKB <= 1 && worlds[3].Row.GCBudgetKB == 8;
        if (i == 300)
        {
            REQUIRE(worlds[1].W.Vm.CollectGarbage());
            const auto old = worlds[1].W.Vm.GetRuntimeId();
            REQUIRE(worlds[1].W.Vm.Reboot() && old != worlds[1].W.Vm.GetRuntimeId());
            worlds[1].W.Frame = 0;
        }
    }
    REQUIRE(distinct > 1100 && worlds[1].Assists && !worlds[3].Assists);
    worlds[0].Finish("mixed-heavy");
    worlds[1].Finish("mixed-auto");
    worlds[2].Finish("mixed-idle");
    worlds[3].Finish("mixed-low");
}
}

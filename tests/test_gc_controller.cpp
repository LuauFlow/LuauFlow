// Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
#include "core_acceptance.hpp"
#include "lua.h"

namespace acceptance
{
namespace
{
struct GCWorld
{
    RuntimeFrameTrace Row{};
    RuntimeTraceRing Trace{&Row,1};
    World W;

    void Start(unsigned bytes, unsigned stop = 0)
    {
        W.Config.Trace = &Trace;
        W.SetEntry(bytes ? "local LF=require('@luauflow/core')\nlocal ring=table.create(8)\n"
            "require('@luauflow/step').onPostStep(function() local f=LF.frame()\n"
            "if " + std::to_string(stop) + " == 0 or f <= " + std::to_string(stop) +
            " then ring[1+f%8] = buffer.create(" + std::to_string(bytes) + ") end end)" : "");
        W.Boot();
        REQUIRE(W.Vm.CollectGarbage());
    }

    void Step()
    {
        W.Step();
        REQUIRE(Row.Frame == W.Frame && Row.RuntimeId == W.Vm.GetRuntimeId());
        REQUIRE(Row.GCBudgetKB <= W.Config.GCStepBudgetKB && Row.GCWorkKB <= Row.GCBudgetKB);
        REQUIRE((Row.GCSegments == 0) == (Row.GCBudgetKB == 0));
        REQUIRE(!W.Vm.GetStats().AllocationFailures);
    }
};
}

void GCAdaptiveLowPressure()
{
    GCWorld low;
    low.Start(1024);
    unsigned normal = 0, cycles = 0;
    for (int i=0; i<3600; ++i)
    {
        low.Step();
        if (i < 100) continue;
        normal += low.Row.GCBudgetKB == 8;
        cycles += low.Row.Cycles != 0;
        REQUIRE(low.Row.GCBudgetKB < 64);
    }
    REQUIRE(normal >= 3400 && cycles > 10);
}

void GCAdaptiveSustainedAllocation()
{
    for (const unsigned bytes : {8192u,65536u})
    {
        GCWorld gc;
        gc.Start(bytes);
        auto* const state = RuntimeTestAccess::VmState(gc.W.Vm);
        // Deliberately choose a non-default value. A protected explicit step must
        // leave the multiplier used by the VM's automatic collector intact.
        lua_gc(state, LUA_GCSETSTEPMUL, 203);
        std::uint64_t midpoint = 0;
        std::uint64_t assists = 0, cycles = 0;
        for (int i=0; i<3600; ++i)
        {
            gc.Step();
            REQUIRE(lua_gc(state, LUA_GCSETSTEPMUL, 203) == 203);
            if (i == 1800) midpoint = gc.Row.VMBytes;
            if (i >= 600)
            {
                cycles += gc.Row.Cycles;
                assists += gc.Row.Assists;
            }
        }
        REQUIRE(cycles > 0 && assists == 0);
        REQUIRE(gc.Row.VMBytes <= midpoint + 8 * bytes);
        REQUIRE(gc.W.Vm.CollectGarbage() && gc.W.Vm.GetStats().VMBytes <= midpoint + 8 * bytes);
    }
}

void GCAdaptiveBurstRecovery()
{
    GCWorld burst;
    burst.Start(65536, 120);
    unsigned high = 0, skipped = 0;
    for (int i=0; i<1800; ++i)
    {
        burst.Step();
        high += i < 120 && burst.Row.GCBudgetKB >= 40;
        skipped += i >= 1000 && !burst.Row.GCBudgetKB;
    }
    REQUIRE(high >= 110 && skipped > 200);
}

void GCAdaptiveMemoryLimit()
{
    GCWorld gc;
    gc.W.Config.MaxVMMemoryMB = 3;
    gc.W.Config.GCStepBudgetKB = 24;
    gc.W.Config.Trace = &gc.Trace;
    gc.W.SetEntry(R"lua(
local LF = require("@luauflow/core")
local keep = {}
require("@luauflow/step").onPostStep(function()
    local f = LF.frame()
    if f <= 42 then keep[f] = buffer.create(32768) end
    if f == 65 then table.clear(keep) end
end)
)lua");
    gc.W.Boot();
    bool hard = false, restored = false;
    for (int i=0; i<500; ++i)
    {
        gc.Step();
        if (gc.Row.GCSchedule == GCReason::MemoryLimit)
        {
            REQUIRE(gc.Row.GCBudgetKB == 24);
            hard = true;
        }
        restored |= i > 100 && !gc.Row.GCBudgetKB;
    }
    REQUIRE(hard && restored);

    GCWorld growing;
    growing.W.Config.Trace = &growing.Trace;
    growing.W.Config.GCStepBudgetKB = 128;
    growing.W.SetEntry(R"lua(
local LF = require("@luauflow/core")
local keep = {}
require("@luauflow/step").onPostStep(function()
    local f = LF.frame()
    if f <= 180 then keep[f] = buffer.create(2048) end
    if f == 181 then table.clear(keep) end
end)
)lua");
    growing.W.Boot();
    bool caughtUp = false, paused = false;
    for (int i=0; i<1200; ++i)
    {
        growing.Step();
        caughtUp |= growing.Row.GCSchedule == GCReason::CatchUp && growing.Row.GCBudgetKB == 128;
        paused |= i > 500 && !growing.Row.GCBudgetKB;
    }
    REQUIRE(caughtUp && paused);
}

void GCAdaptiveMultiRuntime()
{
    GCWorld worlds[4];
    for (unsigned i=0; i<4; ++i) worlds[i].Start(std::array<unsigned,4>{0,1024,8192,65536}[i]);
    unsigned diverged = 0;
    for (int i=0; i<1200; ++i)
    {
        for (auto& gc : worlds) gc.Step();
        diverged += worlds[0].Row.GCBudgetKB <= 1 && worlds[1].Row.GCBudgetKB == 8 &&
            worlds[2].Row.GCBudgetKB <= 24 && worlds[3].Row.GCBudgetKB == 64;
    }
    REQUIRE(diverged > 1000);
}

void GCAdaptiveLifecycle()
{
    GCWorld gc;
    gc.Start(1024, 35);
    for (int i=0; i<80; ++i) gc.Step();
    REQUIRE(gc.W.Vm.CollectGarbage());
    gc.Step();
    REQUIRE(gc.Row.GCBudgetKB <= 1 && gc.Row.GCDebtBytes == 0);
    gc.W.SetEntry("local moduleValue=buffer.create(131072)");
    const std::string_view changed[] = {Entry};
    HotReloadResult reload;
    REQUIRE(gc.W.Vm.HotReload(changed, reload) == HotReloadStatus::Ok);
    gc.Step();
    REQUIRE(gc.Row.GCBudgetKB <= 8);
    const auto id = gc.Row.RuntimeId;
    REQUIRE(gc.W.Vm.Reboot());
    gc.W.Frame = 0;
    gc.Step();
    REQUIRE(id != gc.Row.RuntimeId && gc.Row.GCBudgetKB <= 8);
}

void GCFixedDeterministicCompatibility()
{
    GCWorld fixed, off;
    fixed.W.Config.PerformanceConfig.GarbageCollection = GCMode::Fixed;
    fixed.Start(0);
    off.W.Config.GCStepBudgetKB = 0;
    off.Start(1024);
    World det;
    det.EnableDeterministicExecution();
    det.SetEntry("");
    det.Boot();
    for (int i=0; i<300; ++i)
    {
        fixed.Step();
        REQUIRE(fixed.Row.GCSchedule == GCReason::Fixed && fixed.Row.GCSegments == 1 && fixed.Row.GCWorkKB == 64);
        off.Step();
        REQUIRE(!off.Row.GCWorkKB && !off.Row.ExplicitGC);
        det.Step();
    }
    REQUIRE(det.Vm.GetStats().GCNanoseconds > 0 && det.Vm.CollectGarbage());
}
}

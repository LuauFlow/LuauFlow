// Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
#nullable enable
using System;
using System.Collections.Generic;
using System.IO;
using System.Threading.Tasks;
using LuauFlow.ECS;
using LuauFlow.Protocol;
using LuauFlow.Protocol.Core;
using LuauFlow.Protocol.CoreRealtime;
using LuauFlow.Runtime;
using Microsoft.VisualStudio.TestTools.UnitTesting;

[TestClass, DoNotParallelize]
public sealed class EcsTests : IEcsIntentBatchExecutor
{
    private readonly List<ushort> _order = new();
    private readonly List<EcsReceiptCandidate> _receipts = new();
    private int _unbound;
    private bool _rejectControls;
    public void GetSupportedIntents(List<ushort> ids) { ids.Add(MoveToEntity.MessageId); ids.Add(MoveTo.MessageId); }
    public bool TryEnqueue(EcsEntityKey key, uint order, in LfMessageView msg, in LuauFlowActionTicket t, bool hasTicket)
    {
        if (_rejectControls && !hasTicket) return false;
        _order.Add(msg.MessageId);
        if (hasTicket) _receipts.Add(new EcsReceiptCandidate(key, t, ActionResult.Succeeded));
        return true;
    }
    public void FlushFrame() { }
    public void OnEntitiesUnbinding(ReadOnlySpan<EcsEntityKey> keys) => _unbound += keys.Length;
    private LuauFlowRuntime Setup(string entry, out LuauFlowStepDriverToken token, out LuauFlowEcsHost host, out SoaEcsWorld world)
    {
        var o = new LuauFlowOptions(new DirectoryScriptSource(Path.Combine(AppContext.BaseDirectory,"Scripts")), "@game/" + entry)
            { Driver = LuauFlowStepDriverMode.EcsSystemGroup, WatchdogMs = 0 };
        var rt = LuauFlowRuntime.Create(o);
        token = rt.RegisterDriver(o.Driver);
        host = new LuauFlowEcsHost(rt, world = new SoaEcsWorld(2000), this);
        Assert.IsTrue(rt.Boot());
        return rt;
    }
    private sealed class CallbackMap : IEcsEntityKeyMap
    {
        public Action<LfHandle>? AfterBind;
        private LfHandle _value;
        public bool IsAlive(EcsEntityKey key) => true;
        public bool TryResolve(EcsEntityKey key, out LfHandle h) { h = _value; return h.Raw != 0; }
        public bool TryBind(EcsEntityKey key, LfHandle h)
        {
            _value = h;
            AfterBind?.Invoke(h);
            return true;
        }
        public void Unbind(EcsEntityKey key, LfHandle h) { if (h.Raw == _value.Raw) _value = default; }
    }

    [TestMethod] public void BindingInterruptedByDestroyOrReboot()
    {
        var options = new LuauFlowOptions(new DirectoryScriptSource(Path.Combine(AppContext.BaseDirectory,"Scripts")), "@game/agent")
            { Driver = LuauFlowStepDriverMode.EcsSystemGroup };
        using var rt = LuauFlowRuntime.Create(options);
        rt.RegisterDriver(options.Driver);
        var map = new CallbackMap();
        var host = new LuauFlowEcsHost(rt, map, this);
        Assert.IsTrue(rt.Boot());
        var key = new EcsEntityKey(1, 1);
        map.AfterBind = h => Assert.AreEqual(LfDestroyStatus.Ok, rt.TryDestroy(h));
        Assert.AreEqual(0UL, host.Spawn(key, rt.InternName("Agent")).Raw);
        Assert.IsFalse(map.TryResolve(key, out _));
        map.AfterBind = _ => rt.Reboot();
        Assert.AreEqual(0UL, host.Spawn(key, rt.InternName("Agent")).Raw);
        Assert.IsFalse(map.TryResolve(key, out _));
        Assert.AreEqual(0, _unbound);
        map.AfterBind = null;
        Assert.AreNotEqual(0UL, host.Spawn(key, rt.InternName("Agent")).Raw);
    }

    [TestMethod] public void OrderAndVersion()
    {
        using var rt = Setup("cancel",out var token,out var host,out var world);
        var key = world.Create(0);
        var h = host.Spawn(key, rt.InternName("Agent"));
        Assert.AreEqual(LfStepStatus.Ok, rt.ExecuteStep(token, 1, .02));
        Assert.AreEqual(LfStepStatus.Ok, rt.ExecuteStep(token, 2, .02));
        CollectionAssert.AreEqual(new ushort[]{MoveToEntity.MessageId, CancelAction.MessageId,MoveTo.MessageId,CancelAction.MessageId},_order);
        world.Remove(key);
        var next = world.Create(0);
        Assert.IsFalse(host.Submit(_receipts[1]));
        Assert.IsFalse(host.Destroy(next,h));
        Assert.IsTrue(host.Destroy(key,h));
        Assert.AreEqual(1,_unbound);
    }
    [TestMethod] public void FirstFrameAndConcurrentCandidates()
    {
        using var rt = Setup("agent",out var token,out var host,out var world);
        var keys = new EcsEntityKey[2000];
        var handles = new LfHandle[2000];
        for (int i=0; i<keys.Length; i++) keys[i] = world.Create(i);
        Assert.AreEqual(2000, host.SpawnBatch(keys, rt.InternName("Agent"), handles));
        Assert.AreEqual(LfStepStatus.Ok, rt.ExecuteStep(token,1,.02));
        Assert.AreEqual(2000,_receipts.Count);
        Parallel.For(0,2000,i => Assert.IsTrue(host.Staging.TrySubmit(_receipts[i])));
        Assert.IsTrue(host.Staging.TrySubmit(_receipts[1]));
        world.Remove(keys[0]);
        Assert.IsTrue(host.Destroy(keys[0],handles[0]));
        Assert.AreEqual(1999,host.Drain());
        Assert.AreEqual(0,host.Drain());
        Assert.AreEqual(LfStepStatus.Ok, rt.ExecuteStep(token,2,.02));
        Assert.AreEqual(3999,_order.Count);
        Assert.AreEqual(1999,host.DestroyBatch(handles));
        Assert.AreEqual(2000,_unbound);
    }
    [TestMethod] public void RejectedCancelFailsClosed()
    {
        using var rt = Setup("cancel",out var token,out var host,out var world);
        host.Spawn(world.Create(0),rt.InternName("Agent"));
        _rejectControls = true;
        Assert.AreEqual(LfStepStatus.Ok,rt.ExecuteStep(token,1,.02));
        Assert.AreEqual(LfStepStatus.Faulted,rt.ExecuteStep(token,2,.02));
        Assert.AreEqual(1,_unbound);
    }
    [TestMethod] public void TwoExecutorsCanShareAnIntent()
    {
        var o = new LuauFlowOptions(new DirectoryScriptSource(Path.Combine(AppContext.BaseDirectory,"Scripts")), "@game/agent")
            { Driver = LuauFlowStepDriverMode.EcsSystemGroup };
        using var rt = LuauFlowRuntime.Create(o);
        var token = rt.RegisterDriver(o.Driver);
        var world = new SoaEcsWorld(2);
        var host = new LuauFlowEcsHost(rt, world, this);
        var other = new EcsTests();
        int second = host.RegisterExecutor(other);
        Assert.IsTrue(rt.Boot());
        host.Spawn(world.Create(0), rt.InternName("Agent"));
        host.Spawn(world.Create(1), rt.InternName("Agent"), executorIndex:second);
        Assert.AreEqual(LfStepStatus.Ok,rt.ExecuteStep(token,1,.02));
        Assert.AreEqual(0,_receipts[0].Key.Index);
        Assert.AreEqual(1,other._receipts[0].Key.Index);
        rt.Dispose();
        Assert.AreEqual(1,_unbound);
        Assert.AreEqual(1,other._unbound);
    }
    private sealed class ThrowingMap : IEcsEntityKeyMap
    {
        public LfHandle Created;
        public bool Cleaned;
        public bool IsAlive(EcsEntityKey key) => true;
        public bool TryBind(EcsEntityKey k, LfHandle h) { Created = h; throw new ApplicationException(); }
        public bool TryResolve(EcsEntityKey k, out LfHandle h) { h = default; return false; }
        public void Unbind(EcsEntityKey k, LfHandle h) => Cleaned = h.Raw == Created.Raw;
    }
    [TestMethod] public void FailedMappingRollsBackNativeEntity()
    {
        var o = new LuauFlowOptions(new DirectoryScriptSource(Path.Combine(AppContext.BaseDirectory,"Scripts")), "@game/agent")
            { Driver = LuauFlowStepDriverMode.EcsSystemGroup };
        using var rt = LuauFlowRuntime.Create(o);
        rt.RegisterDriver(o.Driver);
        var map = new ThrowingMap();
        var host = new LuauFlowEcsHost(rt, map, this);
        Assert.IsTrue(rt.Boot());
        Assert.ThrowsException<ApplicationException>(() => host.Spawn(new EcsEntityKey(0,1),rt.InternName("Agent")));
        Assert.AreNotEqual(0UL, map.Created.Raw);
        Assert.IsTrue(map.Cleaned);
        Assert.AreEqual(0UL, rt.Resolve(map.Created.EntityId).Raw);
    }

    [TestMethod] public void FullStagingHasBackpressure()
    {
        var queue = new EcsReceiptStaging(1);
        Assert.IsTrue(queue.TrySubmit(default));
        Assert.IsFalse(queue.TrySubmit(default));
        Assert.IsTrue(queue.TryPop(out _));
        Assert.IsFalse(queue.TryPop(out _));
    }
}

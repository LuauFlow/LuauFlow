// Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
#nullable enable
using System;
using System.Collections.Generic;
using System.IO;
using LuauFlow.Object;
using LuauFlow.Runtime;
using LuauFlow.Protocol;
using LuauFlow.Protocol.Core;
using LuauFlow.Protocol.CoreRealtime;
using Microsoft.VisualStudio.TestTools.UnitTesting;

[TestClass, DoNotParallelize]
public sealed class ObjectTests
{
    private sealed class Agent : ILuauFlowObjectBinding, ILuauFlowIntentExecutor, ILuauFlowBindingOwner
    {
        public string Script => "Agent";
        public uint SpawnFlags => 0;
        public LfHandle Handle;
        public LuauFlowActionTicket Ticket;
        public Agent? Second;
        public Action? WhenBound;
        public Func<bool>? OnClaim;
        public bool AcceptsRuntime(LuauFlowRuntime runtime) => OnClaim?.Invoke() ?? true;
        public ushort Supported = MoveToEntity.MessageId;
        public bool Reject;
        public int Unbindings, Cancelled, Despawns, Reason;
        public void CollectExecutors(List<ILuauFlowIntentExecutor> list)
        { list.Add(this); if (Second != null) list.Add(Second); }
        public void OnBound(LfHandle h) { Handle = h; WhenBound?.Invoke(); }
        public void OnUnbound(LfHandle h) => Handle = default;
        public void GetSupportedIntents(List<ushort> ids) => ids.Add(Supported);
        public bool Execute(ulong h, ILuauFlowObjectBinding? binding, in LfMessageView msg,
            in LuauFlowActionTicket ticket, bool hasTicket)
        {
            if (msg.MessageId == MoveToEntity.MessageId && msg.PayloadTarget.Raw != h) throw new InvalidDataException();
            Ticket = ticket;
            return !Reject;
        }
        public void CancelAction(ulong h, ILuauFlowObjectBinding? binding, uint token)
        { if (token == Ticket.Token) ++Cancelled; }
        public void OnEntityUnbinding(ulong h, ILuauFlowObjectBinding? binding) => ++Unbindings;
        public void HandleRequestDespawn(ulong h, ILuauFlowObjectBinding? binding, byte reason)
        { ++Despawns; Reason = reason; }
    }

    private static LuauFlowRuntime Setup(out LuauFlowObjectHost host, out LuauFlowStepDriverToken driver,
        string script = "agent", bool external = false)
    {
        var o = new LuauFlowOptions(new DirectoryScriptSource(Path.Combine(AppContext.BaseDirectory,"Scripts")), "@game/" + script);
        if (external)
        {
            o.Authority = CompletionAuthority.ProjectSimulation;
            o.Driver = LuauFlowStepDriverMode.ExternalLogicFrame;
            o.SpawnPolicy = EntitySpawnPolicy.ExternalCommandOnly;
        }
        var rt = LuauFlowRuntime.Create(o);
        driver = rt.RegisterDriver(o.Driver);
        host = new LuauFlowObjectHost(rt);
        Assert.IsTrue(rt.Boot());
        return rt;
    }

    [TestMethod] public void RejectedThenPooled()
    {
        using var rt = Setup(out var host, out var driver);
        var agent = new Agent { Reject = true };
        var old = host.Bind(agent);
        Assert.AreEqual(LfStepStatus.Ok, rt.ExecuteStep(driver, 1, .02));
        var ticket = agent.Ticket;
        Assert.AreEqual(LfSubmitStatus.InvalidTicket, host.Submit(ticket, ActionResult.Succeeded));
        Assert.AreEqual(LfStepStatus.Ok, rt.ExecuteStep(driver, 2, .02));
        Assert.AreEqual(2, agent.Reason);
        Assert.AreEqual(1, agent.Despawns);
        Assert.IsTrue(host.Unbind(old,agent));
        Assert.IsFalse(host.DestroyLogical(old));
        agent.Reject = false;
        var next = host.Bind(agent);
        Assert.AreNotEqual(old.Raw, next.Raw);
        Assert.AreEqual(LfSubmitStatus.InvalidTicket, host.Submit(ticket, ActionResult.Succeeded));
        Assert.AreEqual(LfStepStatus.Ok, rt.ExecuteStep(driver, 3, .02));
        Assert.AreEqual(LfSubmitStatus.Ok, host.Submit(agent.Ticket, ActionResult.Succeeded));
        Assert.AreEqual(LfSubmitStatus.InvalidTicket, host.Submit(agent.Ticket, ActionResult.Succeeded));
        Assert.AreEqual(LfDestroyStatus.Invalid, rt.TryDestroy(old));
        Assert.AreEqual(next.Raw, agent.Handle.Raw);
        Assert.AreEqual(LfDestroyStatus.Ok, rt.TryDestroy(next));
        Assert.AreEqual(2, agent.Unbindings);
        Assert.AreEqual(0UL, agent.Handle.Raw);
    }

    [TestMethod] public void OriginalExecutorGetsCancellation()
    {
        using var rt = Setup(out var host, out var driver, "cancel");
        var second = new Agent();
        var first = new Agent { Second = second };
        Assert.ThrowsException<ArgumentException>(() => host.Bind(first));
        second.Supported = MoveTo.MessageId;
        host.Bind(first);
        Assert.AreEqual(LfStepStatus.Ok,rt.ExecuteStep(driver, 1, .02));
        Assert.AreEqual(LfStepStatus.Ok,rt.ExecuteStep(driver, 2, .02));
        Assert.AreEqual(1, first.Cancelled);
        Assert.AreEqual(0, second.Cancelled);
        Assert.AreEqual(2u, second.Ticket.Token);
        Assert.AreEqual(LfSubmitStatus.InvalidTicket, host.Submit(first.Ticket,ActionResult.Succeeded));
        rt.Fault(new ApplicationException());
        Assert.AreEqual(1, first.Unbindings);
        Assert.AreEqual(1, second.Unbindings);
        Assert.AreEqual(0UL, first.Handle.Raw);
    }

    [TestMethod] public void FailedOldCallbackCannotDestroyReplacement()
    {
        using var rt = Setup(out var host, out _);
        var next = new Agent();
        var old = new Agent
        {
            WhenBound = () =>
            {
                rt.Reboot();
                host.Bind(next);
                throw new ApplicationException();
            }
        };
        Assert.ThrowsException<ApplicationException>(() => host.Bind(old));
        Assert.AreNotEqual(0UL, next.Handle.Raw);
        Assert.AreEqual(next.Handle.Raw, rt.Resolve(next.Handle.EntityId).Raw);
    }

    [TestMethod] public void WorkerCompletionsAreOwnerDrained()
    {
        using var rt = Setup(out var host, out var driver);
        var actor = new Agent();
        host.Bind(actor);
        Assert.AreEqual(LfStepStatus.Ok, rt.ExecuteStep(driver, 1, .02));
        System.Threading.Tasks.Task.Run(() => host.EnqueueCompletion(actor.Ticket, ActionResult.Succeeded)).Wait();
        Assert.AreEqual(1, host.Drain());
        Assert.AreEqual(0, host.Drain());
    }

    [TestMethod] public void ReentrantOwnershipCheckCannotStealOrLeakAnAttachment()
    {
        using var rt = Setup(out var host, out _, external:true);
        var shell = new Agent();
        var other = new Agent();
        var h = host.SpawnLogical("Agent",0,1,new List<ILuauFlowIntentExecutor>{shell});
        shell.OnClaim = () => host.AttachVisual(h, other);
        Assert.IsFalse(host.AttachVisual(h, shell));
        Assert.AreEqual(h.Raw, other.Handle.Raw);
        Assert.IsTrue(host.Unbind(h,other));
        shell.OnClaim = null;
        Assert.IsTrue(host.AttachVisual(h,shell));
        Assert.IsTrue(host.Unbind(h,shell));
        Assert.IsTrue(host.AttachVisual(h,other));
    }

    [TestMethod] public void ExternalVisualIsIndependent()
    {
        using var rt = Setup(out var host, out _, external:true);
        var agent = new Agent();
        var h = host.SpawnLogical("Agent",0,1,new List<ILuauFlowIntentExecutor>{agent});
        Assert.IsTrue(host.AttachVisual(h,agent));
        Assert.IsTrue(host.Unbind(h,agent));
        Assert.AreEqual(h.Raw,rt.Resolve(h.EntityId).Raw);
        Assert.AreEqual(0,agent.Unbindings);
        Assert.IsTrue(host.DestroyLogical(h));
        Assert.AreEqual(1,agent.Unbindings);
    }
}

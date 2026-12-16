// Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
#include "core_acceptance.hpp"

#include "luauflow/c_api.h"

#include <array>
#include <algorithm>
#include <chrono>
#include <thread>

namespace acceptance
{
namespace
{
struct ActionWorld : World
{
    explicit ActionWorld(bool realtime = false) : World(true)
    {
        if (realtime)
            Realtime::RegisterSchema(Vm.GetSchemaRegistry());
        else
            Presentation::RegisterSchema(Vm.GetSchemaRegistry());
        SetFixture("actions.luau");
    }

    ActionTicket Start(std::uint32_t flags = 0)
    {
        const auto subject = Spawn("OneAction", flags);
        Begin(1);
        const auto ticket = Acquire();
        REQUIRE(ticket.Handle == subject && ticket.Token == 1 && ticket.StartEpoch == 1);
        Vm.EndStep();
        return ticket;
    }

    void ExpectResult(Handle subject, Result result)
    {
        const auto message = FrameReader(Vm.GetOutboundView()).Next();
        REQUIRE(message.Target.GetEntityId() == subject.GetEntityId());
        REQUIRE(Payload<Core::RequestDespawn>(message).Reason == static_cast<std::uint8_t>(result));
    }
};

struct Executor final : IBufferDispatcher
{
    Runtime& Vm;
    bool Accept;
    unsigned Calls = 0;
    ActionTicket Last;

    Executor(Runtime& runtime, bool accept) : Vm(runtime), Accept(accept) {}

    bool Dispatch(const MessageView& message, Handle target, const ActionTicket* ticket) override
    {
        REQUIRE(message.Target == target);
        ++Calls;
        if (!ticket)
        {
            REQUIRE(message.MessageId == Realtime::StopMove::MessageId);
            return true;
        }
        REQUIRE(message.MessageId == Realtime::MoveToEntity::MessageId);
        REQUIRE(ticket->Handle == target && ticket->Token == 1 && ticket->StartEpoch == 1);
        REQUIRE(ReadUnaligned<Handle>(message.Payload + offsetof(Realtime::MoveToEntity, GoalEntity)) == target);
        Last = *ticket;
        if (Accept)
            REQUIRE(Vm.SubmitActionDone(*ticket, Result::Failed) == BufferStatus::Ok);
        return Accept;
    }
};

struct SimulationQueue final : IBufferDispatcher
{
    ActionCatalog LocalCatalog;
    ActionTicket Queued;
    unsigned MissingAssets = 0;
    unsigned Rejected = 0;

    bool Dispatch(const MessageView& message, Handle target, const ActionTicket* ticket) override
    {
        REQUIRE(ticket && ticket->Handle == target);
        const auto action = Payload<Presentation::PlayAction>(message);
        if (!LocalCatalog.FindByNameId(action.Action))
            ++MissingAssets;
        if (Queued.Token != 0)
        {
            ++Rejected;
            return false;
        }
        Queued = *ticket;
        return true;
    }
};

void HostRejection()
{
    for (const bool hasDispatcher : {false, true})
    {
        ActionWorld world(true);
        Executor unsupported(world.Vm, false);
        if (hasDispatcher)
            REQUIRE(world.Vm.RegisterHostDispatcher(HostType::Actor, &unsupported));
        world.Boot();
        const auto entity = world.Spawn("OneAction");
        world.Begin(1);
        const auto* slot = world.Vm.GetHandleRegistry().FindInFlight(entity);
        REQUIRE(slot && slot->ActiveToken == 1 && slot->ActiveEpoch == 1 && !slot->bCompleted);
        world.Vm.DispatchOutbound();
        REQUIRE(unsupported.Calls == static_cast<unsigned>(hasDispatcher));
        world.Vm.EndStep();
        world.Begin(1);
        world.ExpectResult(entity, Result::Failed);
        ExpectInbound(world, {Core::Id::ActionDone});
        world.Vm.EndStep();
        world.Step();
    }
}

void ExternalCompletion()
{
    // The C ABI supports externally acquired tickets. Exercise
    // ProjectSimulation and CoreDeterministicSim via their host-side queues.
    for (const bool deterministic : {false, true})
    {
        ActionWorld world;
        SimulationQueue simulation;
        REQUIRE(world.Vm.RegisterHostDispatcher(HostType::Actor, &simulation));
        if (deterministic)
            world.EnableDeterministicExecution();
        world.Boot();
        const auto a = world.Spawn("OneAction");
        const auto b = world.Spawn("OneAction");
        world.Begin(2);
        world.Vm.DispatchOutbound();
        REQUIRE(simulation.Queued.Handle == a && simulation.Queued.Token == 1);
        REQUIRE(simulation.MissingAssets == 2 && simulation.Rejected == 1);
        world.Vm.EndStep();
        // Only the rejected command produces a receipt. The unavailable
        // presentation asset for the accepted one cannot complete it.
        world.Begin(1);
        ExpectInbound(world, {Core::Id::ActionDone});
        world.ExpectResult(b, Result::Failed);
        const auto* slot = world.Vm.GetHandleRegistry().FindInFlight(a);
        REQUIRE(slot && !slot->bCompleted);
        world.Vm.EndStep();

        world.Complete(simulation.Queued);
        world.Begin(1);
        ExpectInbound(world, {Core::Id::ActionDone});
        world.ExpectResult(a, Result::Succeeded);
        world.Vm.EndStep();
        REQUIRE(world.Vm.SubmitActionDone(simulation.Queued, Result::Succeeded) == BufferStatus::InvalidTicket);
        world.Step();
    }
}

void ScriptCancellationRevokesHostTicket()
{
    ActionWorld world;
    world.Boot();
    const auto old = world.Start(4);
    world.Begin(1);
    const auto cancel = Payload<Core::CancelAction>(FrameReader(world.Vm.GetOutboundView()).Next());
    REQUIRE(cancel.Token == old.Token);
    Handle premature;
    uint16_t epoch = 0;
    bool issued = false;
    ActionTicket unused;
    REQUIRE(!world.Vm.Rebind(old.Handle, HostType::Mass, 0, Handoff::ContinueExisting,
        premature, epoch, unused, issued));
    REQUIRE(!world.Vm.HasHostActionToContinue(old.Handle));
    REQUIRE(world.Vm.SubmitActionDone(old, Result::Cancelled) == BufferStatus::InvalidTicket);
    REQUIRE(world.Vm.AcquireActionTicket(0, unused) == lf::LF_TICKET_NO_TICKET_VALID);
    REQUIRE(world.Vm.GetActiveActionToken(old.Handle) == 0);
    REQUIRE(world.Vm.SubmitActionDone(old, Result::Succeeded) == BufferStatus::InvalidTicket);
    REQUIRE(world.Vm.SubmitActionDone(old, Result::Cancelled) == BufferStatus::Ok);
    REQUIRE(world.Vm.SubmitActionDone(old, Result::Cancelled) == BufferStatus::InvalidTicket);
    const auto moved = world.Rebind(old.Handle, HostType::Mass, Handoff::ContinueExisting);
    world.Vm.EndStep();
    REQUIRE(world.Vm.GetActiveActionToken(moved) == 0);
    world.Begin(1);
    ExpectInbound(world, {Core::Id::HostMigrated});
    const auto next = world.Acquire();
    REQUIRE(next.Token == old.Token + 1 && next.Handle == moved);
    world.Vm.EndStep();
    world.Complete(next);
}

void DeferredStopAcknowledgement()
{
    ActionWorld world;
    world.Boot();
    const auto old = world.Start(4);
    world.Begin(1);
    ActionTicket unused;
    REQUIRE(world.Vm.AcquireActionTicket(0, unused) == lf::LF_TICKET_NO_TICKET_VALID);
    world.Vm.EndStep();
    REQUIRE(world.Vm.SubmitActionDone(old, Result::Succeeded) == BufferStatus::InvalidTicket);
    REQUIRE(world.Vm.SubmitActionDone(old, Result::Cancelled) == BufferStatus::Ok);
    REQUIRE(world.Vm.SubmitActionDone(old, Result::Cancelled) == BufferStatus::InvalidTicket);
    REQUIRE(!world.Vm.HasHostActionToContinue(old.Handle));
    world.Begin(1);
    ExpectInbound(world, {});
    REQUIRE(world.Acquire().Token == old.Token + 1);
    world.Vm.EndStep();
}

void RepeatedAndDelayedCancel()
{
    ActionWorld world;
    world.SetEntry(R"lua(
local HFSM = require("@luauflow/hfsm")
local LF = require("@luauflow/core")
local Step = require("@luauflow/step")
local Wire = require("@luauflow/wire")
local Core = require("@luauflow-gen/Core.buffer.gen")
local P = require("@luauflow-gen/CorePresentation.buffer.gen")
local action = LF.name("Test")
local id
HFSM.register(LF.name("OneAction"), HFSM.define({
    name = "OneAction", initial = "Active",
    states = { Active = { enter = function(ctx) id = ctx.id end } },
}))
Step.onPostStep(function()
    local frame = LF.frame()
    if frame == 1 then
        assert(P.write_PlayAction(Wire.out, id, 1, action, 1000))
    elseif frame == 2 then
        assert(Core.write_CancelAction(Wire.out, id, 1))
        assert(P.write_PlayAction(Wire.out, id, 2, action, 1000))
        assert(Core.write_CancelAction(Wire.out, id, 1))
    else
        assert(Core.write_CancelAction(Wire.out, id, 1))
    end
end)
)lua");
    world.Boot();
    const auto old = world.Start();
    world.Begin(3);
    const auto next = world.Acquire(1);
    REQUIRE(next.Token == 2 && next.Handle == old.Handle);
    REQUIRE(world.Vm.SubmitActionDone(old, Result::Succeeded) == BufferStatus::InvalidTicket);
    world.Vm.EndStep();
    world.Step(1);
    REQUIRE(world.Vm.GetActiveActionToken(old.Handle) == next.Token);
    world.Complete(next);
}

void StagedHandoffBothDirections()
{
    for (bool fromMass : {false, true})
    {
        ActionWorld world;
        world.Boot();
        auto ticket = world.Start();
        if (fromMass)
        {
            ActionTicket moved;
            world.Rebind(ticket.Handle, HostType::Mass, Handoff::ContinueExisting, &moved);
            ticket = moved;
        }
        REQUIRE(world.Vm.HasHostActionToContinue(ticket.Handle));
        REQUIRE(world.Vm.GetInboundStaging().PushReceiptCandidate(0, ticket, Result::Succeeded) == BufferStatus::Ok);
        REQUIRE(world.Vm.DrainStagingForMigration());
        REQUIRE(!world.Vm.HasHostActionToContinue(ticket.Handle));
        REQUIRE(world.Vm.GetActiveActionToken(ticket.Handle) == ticket.Token);
        const auto final = world.Rebind(ticket.Handle, fromMass ? HostType::Actor : HostType::Mass, Handoff::ContinueExisting);
        world.Begin(1);
        world.ExpectResult(final, Result::Succeeded);
        world.Vm.EndStep();
    }
}

void RevokedHandoffAcrossFrames()
{
    for (const bool deterministic : {false, true})
        for (const auto policy : {Handoff::Cancel, Handoff::Reemit})
        {
            ActionWorld world;
            if (deterministic)
                world.EnableDeterministicExecution();
            world.Boot();
            // Without a reemit callback the scheduler also settles Reemit as Cancelled.
            const auto original = world.Start(policy == Handoff::Reemit ? 5 : 0);
            const auto moved = world.Rebind(original.Handle, HostType::Mass, policy);
            world.Begin(1);
            ExpectInbound(world, {Core::Id::HostMigrated});
            const auto migration = Payload<Core::HostMigrated>(FrameReader(RuntimeTestAccess::Inbound(world.Vm)).Next());
            REQUIRE(migration.ActiveToken == original.Token && migration.HandoffPolicy == policy);
            world.ExpectResult(moved, Result::Cancelled);
            world.Vm.EndStep();

            // Return to the same full handle, but in a later epoch. No executor owns the old token.
            REQUIRE(!world.Vm.HasHostActionToContinue(moved));
            const auto active = world.Vm.GetActiveActionToken(moved);
            Handle returned;
            std::uint16_t epoch = 0;
            ActionTicket replacement = original;
            bool issued = true;
            REQUIRE(world.Vm.Rebind(moved, HostType::Actor, 0, Handoff::ContinueExisting,
                returned, epoch, replacement, issued));
            REQUIRE(returned == original.Handle && epoch == 3);
            REQUIRE(!issued && replacement.Token == 0);
            REQUIRE(active == 0 && world.Vm.GetActiveActionToken(returned) == 0);
            REQUIRE(world.Vm.SubmitActionDone(original, Result::Succeeded) == BufferStatus::InvalidTicket);
            auto stale = original;
            stale.StartEpoch = epoch;
            REQUIRE(world.Vm.SubmitActionDone(stale, Result::Succeeded) == BufferStatus::InvalidTicket);
            world.Begin(0);
            ExpectInbound(world, {Core::Id::HostMigrated});
            const auto next = Payload<Core::HostMigrated>(FrameReader(RuntimeTestAccess::Inbound(world.Vm)).Next());
            REQUIRE(next.ActiveToken == 0 && next.PrevEpoch == 2 && next.NewEpoch == 3);
            world.Vm.EndStep();
            world.Step();
        }
}

void ReemittedHandoffAcrossFrames()
{
    ActionWorld world;
    world.Boot();
    const auto original = world.Start();
    const auto moved = world.Rebind(original.Handle, HostType::Mass, Handoff::Reemit);
    world.Begin(1);
    const auto reissued = world.Acquire();
    REQUIRE(reissued.Handle == moved && reissued.Token == original.Token && reissued.StartEpoch == 2);
    world.Vm.EndStep();
    REQUIRE(world.Vm.HasHostActionToContinue(moved));
    ActionTicket continued;
    const auto returned = world.Rebind(moved, HostType::Actor, Handoff::ContinueExisting, &continued);
    REQUIRE(continued.Token == original.Token && continued.StartEpoch == 3);
    REQUIRE(world.Vm.SubmitActionDone(original, Result::Succeeded) == BufferStatus::InvalidTicket);
    REQUIRE(world.Vm.SubmitActionDone(reissued, Result::Succeeded) == BufferStatus::InvalidTicket);
    world.Complete(continued);
    world.Begin(1);
    ExpectInbound(world, {Core::Id::HostMigrated, Core::Id::ActionDone});
    world.ExpectResult(returned, Result::Succeeded);
    world.Vm.EndStep();
    world.Step();
}

void BackloggedReplacement()
{
    for (const bool hadOldAction : {false, true})
    {
        ActionWorld world;
        world.Config.MaxBufferBytes = 58;
        world.Boot();
        ActionTicket old;
        Handle entity;
        if (hadOldAction)
        {
            old = world.Start(4);
            entity = old.Handle;
        }
        else
        {
            entity = world.Spawn("OneAction", 2);
            world.Step();
        }
        world.Spawn("Passive");
        if (hadOldAction)
            world.Spawn("Passive");
        ActionTicket migratedOld;
        const auto migrated = world.Rebind(entity, HostType::Mass,
            hadOldAction ? Handoff::ContinueExisting : Handoff::Reemit, hadOldAction ? &migratedOld : nullptr);
        if (hadOldAction)
        {
            REQUIRE(migratedOld.Token == old.Token);
            world.Complete(migratedOld);
            world.Begin(1);
            ExpectInbound(world, {Core::Id::EntitySpawned});
            const auto cancel = Payload<Core::CancelAction>(FrameReader(world.Vm.GetOutboundView()).Next());
            REQUIRE(cancel.Token == old.Token);
            world.Vm.EndStep();
        }
        world.Begin(1);
        ExpectInbound(world, {Core::Id::EntitySpawned});
        const auto replacement = world.Acquire();
        REQUIRE(replacement.Handle == migrated && replacement.StartEpoch == 2);
        REQUIRE(replacement.Token == (hadOldAction ? 2u : 1u));
        world.Vm.EndStep();

        world.Begin(0);
        ExpectInbound(world, {Core::Id::HostMigrated});
        const auto migration = Payload<Core::HostMigrated>(FrameReader(RuntimeTestAccess::Inbound(world.Vm)).Next());
        REQUIRE(migration.ActiveToken == replacement.Token && migration.HandoffPolicy == Handoff::ContinueExisting);
        world.Vm.EndStep();
        if (hadOldAction)
        {
            world.Begin(0);
            ExpectInbound(world, {Core::Id::ActionDone});
            const auto oldReceipt = Payload<Core::ActionDone>(FrameReader(RuntimeTestAccess::Inbound(world.Vm)).Next());
            REQUIRE(oldReceipt.Token == old.Token && oldReceipt.HostEpoch == 2);
            const auto* slot = world.Vm.GetHandleRegistry().FindInFlight(migrated);
            REQUIRE(slot && slot->ActiveToken == replacement.Token && !slot->bTerminalDeliveredToLuau);
            world.Vm.EndStep();
        }
        world.Complete(replacement);
        world.Begin(1);
        world.ExpectResult(migrated, Result::Succeeded);
        world.Vm.EndStep();
        world.Step();
    }
}

void ControlFifo()
{
    ActionWorld clamp;
    clamp.Config.InitialInboundBytes = 64;
    clamp.Config.MaxBufferBytes = 90;
    clamp.Boot();
    clamp.Spawn("Passive");
    clamp.Spawn("Passive");
    clamp.Begin(0);
    ExpectInbound(clamp, {Core::Id::EntitySpawned, Core::Id::EntitySpawned});
    REQUIRE(RuntimeTestAccess::Inbound(clamp.Vm).Size == 84);
    REQUIRE(RuntimeTestAccess::InboundCapacity(clamp.Vm) == 90);
    clamp.Vm.EndStep();

    ActionWorld world;
    world.Config.MaxBufferBytes = 70;
    world.Boot();
    const std::array tickets{world.Start(), world.Start(), world.Start(), world.Start()};
    const auto subject = world.Spawn("Passive");
    world.Step();

    world.Complete(tickets[0]);
    const auto moved = world.Rebind(subject, HostType::Mass, Handoff::ContinueExisting);
    for (std::size_t i = 1; i < tickets.size(); ++i)
        world.Complete(tickets[i]);
    REQUIRE(world.Vm.DestroyEntity(moved, 17));
    world.Signal(tickets[0].Handle, "SupplyGoal");

    world.Begin(1);
    ExpectInbound(world, {Core::Id::ActionDone}); // 19 bytes remain, but the 23-byte migration is next.
    world.ExpectResult(tickets[0].Handle, Result::Succeeded);
    world.Vm.EndStep();
    world.Begin(0);
    ExpectInbound(world, {Core::Id::HostMigrated});
    world.Vm.EndStep();
    world.Begin(2);
    ExpectInbound(world, {Core::Id::ActionDone, Core::Id::ActionDone});
    FrameReader receipts(RuntimeTestAccess::Inbound(world.Vm));
    REQUIRE(receipts.Next().Target == tickets[1].Handle);
    REQUIRE(receipts.Next().Target == tickets[2].Handle);
    world.Vm.EndStep();
    world.Begin(1);
    ExpectInbound(world, {Core::Id::ActionDone, Core::Id::EntityDespawned});
    world.ExpectResult(tickets[3].Handle, Result::Succeeded);
    world.Vm.EndStep();
    world.Begin(0);
    ExpectInbound(world, {Core::Id::Signal});
    world.Vm.EndStep();

    const auto fresh = world.Spawn("Passive");
    const auto freshMoved = world.Rebind(fresh, HostType::Mass, Handoff::ContinueExisting);
    world.Signal(freshMoved, "SupplyGoal");
    world.Begin(0);
    ExpectInbound(world, {Core::Id::EntitySpawned});
    world.Vm.EndStep();
    world.Begin(0);
    ExpectInbound(world, {Core::Id::HostMigrated});
    world.Vm.EndStep();
    world.Begin(0);
    ExpectInbound(world, {Core::Id::Signal});
    world.Vm.EndStep();
}

void TerminalMerge()
{
    for (const bool deterministic : {false, true})
        for (const bool completeAfterFirstMove : {false, true})
            for (const auto handoff : {Handoff::Reemit, Handoff::Cancel})
            {
                ActionWorld world;
                if (deterministic)
                    world.EnableDeterministicExecution();
                world.Boot();
                ActionTicket ticket = world.Start();
                auto subject = ticket.Handle;
                if (completeAfterFirstMove)
                    subject = world.Rebind(subject, HostType::Mass, Handoff::ContinueExisting, &ticket);
                world.Complete(ticket);
                const auto final = world.Rebind(subject, HostType::Virtual, handoff);
                world.Begin(1);
                world.ExpectResult(final, Result::Succeeded);
                const auto mergeFirst = deterministic || completeAfterFirstMove;
                if (mergeFirst)
                    ExpectInbound(world, {Core::Id::HostMigrated, Core::Id::ActionDone});
                else
                    ExpectInbound(world, {Core::Id::ActionDone, Core::Id::HostMigrated});
                FrameReader inbound(RuntimeTestAccess::Inbound(world.Vm));
                auto message = inbound.Next();
                if (!mergeFirst)
                    message = inbound.Next();
                const auto migration = Payload<Core::HostMigrated>(message);
                REQUIRE(migration.ActiveToken == ticket.Token && migration.HandoffPolicy == Handoff::ContinueExisting);
                world.Vm.EndStep();
                world.Step();
            }
}

void ExternalHostBoundary()
{
    ActionWorld world;
    REQUIRE(!world.Vm.DrainStagingForMigration());
    world.Boot();
    const auto ticket = world.Start();
    REQUIRE(world.Vm.GetActiveActionToken(ticket.Handle) == ticket.Token);
    REQUIRE(world.Vm.GetActiveActionToken({}) == 0);
    REQUIRE(world.Vm.HasHostActionToContinue(ticket.Handle));
    REQUIRE(world.Vm.GetInboundStaging().PushReceiptCandidate(0, ticket, Result::Succeeded) == BufferStatus::Ok);
    REQUIRE(world.Vm.DrainStagingForMigration());
    const auto* slot = world.Vm.GetHandleRegistry().FindInFlight(ticket.Handle);
    REQUIRE(slot && slot->bCompleted && !slot->bTerminalDeliveredToLuau);

    REQUIRE(!world.Vm.HasHostActionToContinue(ticket.Handle));
    const auto moved = world.Rebind(ticket.Handle, HostType::Mass, Handoff::ContinueExisting);
    REQUIRE(world.Vm.GetActiveActionToken(ticket.Handle) == 0);
    REQUIRE(world.Vm.GetActiveActionToken(moved) == ticket.Token);
    world.Begin(1);
    world.ExpectResult(moved, Result::Succeeded);
    world.Vm.EndStep();
    REQUIRE(world.Vm.GetActiveActionToken(moved) == 0);

    std::thread worker([&] {
        REQUIRE(world.Vm.GetActiveActionToken(moved) == 0);
        REQUIRE(!world.Vm.DrainStagingForMigration());
        world.Vm.FaultExternal("worker cannot fault the VM");
    });
    worker.join();
    REQUIRE(world.Vm.GetState() == RuntimeState::Running);
    world.Vm.FaultExternal("Mass deferred commands did not drain");
    REQUIRE(world.Vm.GetState() == RuntimeState::Faulted);
    REQUIRE(world.Vm.BeginStep(0, 3).Status == StepStatus::Faulted);
}

void WorkerCompletionBurst()
{
    ActionWorld world;
    world.Boot();
    constexpr std::uint32_t entityCount = 2048;
    for (std::uint32_t i = 0; i < entityCount; ++i)
        world.Spawn("OneAction", 0, HostType::Mass);
    world.Begin(entityCount);
    std::vector<ActionTicket> tickets;
    tickets.reserve(entityCount);
    for (std::uint32_t i = 0; i < entityCount; ++i)
        tickets.push_back(world.Acquire(i));
    world.Vm.EndStep();

    auto& staging = world.Vm.GetInboundStaging();
    std::thread worker([&] {
        for (const auto& ticket : tickets)
            REQUIRE(staging.PushReceiptCandidate(0, ticket, Result::Succeeded) == BufferStatus::Ok);
    });
    worker.join();
    world.Begin(entityCount);
    FrameReader results(world.Vm.GetOutboundView());
    for (const auto& ticket : tickets)
    {
        const auto message = results.Next();
        REQUIRE(message.Target.GetEntityId() == ticket.Handle.GetEntityId());
        REQUIRE(Payload<Core::RequestDespawn>(message).Reason == static_cast<std::uint8_t>(Result::Succeeded));
    }
    world.Vm.EndStep();
    REQUIRE(world.Vm.GetState() == RuntimeState::Running && world.Vm.GetStats().OverflowCount == 0);
}

void CoalescedRebind()
{
    for (const auto handoff : {Handoff::Reemit, Handoff::Cancel})
    {
        ActionWorld world;
        world.Config.MaxBufferBytes = 74;
        world.Boot();
        const auto blocker = world.Start();
        const auto action = world.Start();
        world.Complete(blocker);
        const auto b = world.Rebind(action.Handle, HostType::Mass, Handoff::Reemit);
        const auto c = world.Rebind(b, HostType::Virtual, handoff);
        REQUIRE(world.Vm.SubmitActionDone(action, Result::Succeeded) == BufferStatus::InvalidTicket);
        world.Begin(2);
        ExpectInbound(world, {Core::Id::ActionDone, Core::Id::HostMigrated});
        FrameReader input(RuntimeTestAccess::Inbound(world.Vm));
        input.Next();
        const auto migration = Payload<Core::HostMigrated>(input.Next());
        REQUIRE(migration.PrevEpoch == 1 && migration.NewEpoch == 3);
        REQUIRE(migration.ActiveToken == action.Token && migration.HandoffPolicy == handoff);
        FrameReader output(world.Vm.GetOutboundView());
        bool sentToFinal = false;
        for (std::uint32_t index = 0; index < 2; ++index)
        {
            const auto message = output.Next();
            if (message.Target.GetEntityId() == c.GetEntityId())
            {
                REQUIRE(!sentToFinal);
                sentToFinal = true;
                if (handoff == Handoff::Reemit)
                {
                    REQUIRE(message.MessageId == Presentation::PlayAction::MessageId);
                    const auto finalTicket = world.Acquire(index);
                    REQUIRE(finalTicket.Handle == c && finalTicket.Token == action.Token && finalTicket.StartEpoch == 3);
                    world.Complete(finalTicket);
                }
                else
                    REQUIRE(Payload<Core::RequestDespawn>(message).Reason == static_cast<std::uint8_t>(Result::Cancelled));
            }
            else
                REQUIRE(message.Target.GetEntityId() == blocker.Handle.GetEntityId() &&
                    Payload<Core::RequestDespawn>(message).Reason == static_cast<std::uint8_t>(Result::Succeeded));
        }
        REQUIRE(sentToFinal);
        output.ExpectEnd();
        world.Vm.EndStep();
        world.Step(handoff == Handoff::Reemit ? 1 : 0);
        world.Step();
    }
}

void ControlQueueFull()
{
    ActionWorld world;
    world.Boot();
    const auto ticket = world.Start();
    const auto name = world.Vm.GetNameTable().Find("Passive");
    constexpr std::size_t runtimeControlSlots = 65'536;
    for (std::size_t i = 0; i < runtimeControlSlots; ++i)
        REQUIRE(!world.Vm.CreateEntity(HostType::Virtual, name, 0, 0).IsZero());
    REQUIRE(world.Vm.SubmitActionDone(ticket, Result::Succeeded) == BufferStatus::Overflow);
    REQUIRE(world.Vm.GetState() == RuntimeState::Faulted);
    REQUIRE(world.Vm.BeginStep(0.01, 2).Status == StepStatus::Faulted);
    REQUIRE(world.Vfs.Log.find("Could not queue authoritative ActionDone") != std::string::npos);
}
}

void CancellationAndHandoff()
{
    ScriptCancellationRevokesHostTicket();
    DeferredStopAcknowledgement();
    RepeatedAndDelayedCancel();
    StagedHandoffBothDirections();
    RevokedHandoffAcrossFrames();
    ReemittedHandoffAcrossFrames();
}

void CompletionAuthorityMatrix()
{
    HostRejection();
    ExternalCompletion();
    SchemaRegistry schema;
    Core::RegisterSchema(schema);
    REQUIRE(schema.Finalize(false) == SchemaStatus::Ok);
    HandleRegistry handles;
    InboundBuffer raw(schema, handles, 1, 58, 1, false);
    REQUIRE(raw.Write(Handle{}, Core::ActionDone{1, 1, Result::Succeeded}) == BufferStatus::ForbiddenMessage);
    // The four C acquisition statuses and C raw-write rejection are also
    // exercised in Core.CAbiSmoke using the real framework and generated writers.
    BackloggedReplacement();
    ControlFifo();
    TerminalMerge();
    ExternalHostBoundary();
    WorkerCompletionBurst();
    CoalescedRebind();
    ControlQueueFull();
}

void SyncFailureReceiptInDispatch()
{
    ActionWorld world(true);
    Executor executor(world.Vm, true);
    REQUIRE(world.Vm.RegisterHostDispatcher(HostType::Actor, &executor));
    world.Boot();
    const auto entity = world.Spawn("OneAction");
    world.Begin(1);
    ExpectInbound(world, {Core::Id::EntitySpawned});
    world.Vm.DispatchOutbound();
    REQUIRE(executor.Calls == 1 && executor.Last.Handle == entity);
    ExpectInbound(world, {Core::Id::EntitySpawned});
    world.Vm.EndStep();
    world.Begin(1);
    world.ExpectResult(entity, Result::Failed);
    ExpectInbound(world, {Core::Id::ActionDone});
    world.Vm.EndStep();
    world.Step();
}

void HandleGenerationAndPayload()
{
    ActionWorld world(true);
    Executor executor(world.Vm, true);
    REQUIRE(world.Vm.RegisterHostDispatcher(HostType::Actor, &executor));
    world.Boot();
    const auto stale = world.Spawn("OneAction");
    world.Begin(1);
    REQUIRE(world.Vm.DestroyEntity(stale, 0));
    const auto recycled = world.Spawn("Passive");
    REQUIRE(stale.GetSlot() == recycled.GetSlot() && stale.GetGeneration() != recycled.GetGeneration());
    REQUIRE(world.Vm.GetHandleRegistry().ResolveById(stale.GetEntityId()).Handle.IsZero());
    ActionTicket unused;
    REQUIRE(world.Vm.AcquireActionTicket(0, unused) == lf::LF_TICKET_INVALID);
    world.Vm.DispatchOutbound();
    REQUIRE(executor.Calls == 0);
    world.Vm.EndStep();
    const auto live = world.Spawn("OneAction", 3);
    world.Begin(1); // Despawning the stale Lua context emits its unticketed CancelAction.
    ExpectInbound(world, {Core::Id::EntityDespawned, Core::Id::EntitySpawned, Core::Id::EntitySpawned});
    REQUIRE(FrameReader(world.Vm.GetOutboundView()).Next().MessageId == Core::CancelAction::MessageId);
    world.Vm.EndStep();
    const auto event = world.Vm.GetNameTable().Find("SupplyGoal");
    world.Send(live, Core::Signal{event, 0, stale});
    world.Begin(1);
    const auto move = FrameReader(world.Vm.GetOutboundView()).Next();
    REQUIRE(move.MessageId == Realtime::MoveToEntity::MessageId);
    REQUIRE(ReadUnaligned<Handle>(move.Payload + offsetof(Realtime::MoveToEntity, GoalEntity)).Raw == stale.GetEntityId());
    REQUIRE(world.Vm.AcquireActionTicket(0, unused) == lf::LF_TICKET_INVALID);
    world.Vm.DispatchOutbound();
    REQUIRE(executor.Calls == 0);
    world.Vm.EndStep();
    world.Begin(1);
    ExpectInbound(world, {Core::Id::ActionDone});
    world.ExpectResult(live, Result::Failed);
    world.Vm.EndStep();
}

void CAbiCallbackGuards()
{
    struct CallbackProbe
    {
        LfRuntime* Runtime = nullptr;
        bool Logged = false;
        unsigned Reads = 0;
    } probe;
    LfRuntimeConfigC guarded;
    lf_runtime_config_init(&guarded);
    guarded.UserData = &probe;
    guarded.ReadScript = [](void* ud, const char*, uint8_t**, size_t*, uint8_t*, LfVfsFreeFn*) -> int32_t {
        auto& ctx = *static_cast<CallbackProbe*>(ud);
        ++ctx.Reads;
        REQUIRE(lf_intern_name(ctx.Runtime, "VfsReentry") == 0);
        lf_runtime_destroy(ctx.Runtime);
        return 0;
    };
    guarded.Log = [](void* ud, uint8_t, const char* message) {
        auto& ctx = *static_cast<CallbackProbe*>(ud);
        if (!ctx.Logged && std::strstr(message, "Runtime boot failed"))
        {
            ctx.Logged = true;
            const auto reads = ctx.Reads;
            REQUIRE(lf_runtime_boot(ctx.Runtime) != 0);
            REQUIRE(ctx.Reads == reads);
            REQUIRE(lf_runtime_begin_step(ctx.Runtime, 0.01, 1) != 0);
            REQUIRE(lf_intern_name(ctx.Runtime, "LogReentry") == 0);
        }
    };
    probe.Runtime = lf_runtime_create(&guarded);
    REQUIRE(probe.Runtime && lf_runtime_register_core_schemas(probe.Runtime, 0) == 0);
    std::thread wrongOwner([&probe] {
        REQUIRE(lf_runtime_configure_determinism(probe.Runtime, 10, 0) != 0);
        REQUIRE(lf_runtime_boot(probe.Runtime) != 0);
        lf_runtime_destroy(probe.Runtime);
    });
    wrongOwner.join();
    REQUIRE(lf_runtime_boot(probe.Runtime) != 0 && probe.Logged && probe.Reads > 0);
    REQUIRE(lf_runtime_begin_step(probe.Runtime, 0.01, 1) != 0);
    lf_runtime_destroy(probe.Runtime);
}

void CAbiSmoke()
{
    Host host;
    LoadFrameworkScripts(host, true);
    host.Scripts.emplace(Entry, R"lua(
local boot = require("@luauflow/boot")
local Core = require("@luauflow-gen/Core.buffer.gen")
local Realtime = require("@luauflow-gen/CoreRealtime.buffer.gen")
local HFSM = require("@luauflow/hfsm")
local LF = require("@luauflow/core")
local Step = require("@luauflow/step")
local Wire = require("@luauflow/wire")
local Scheduler = require("@luauflow/scheduler")
local subject, stale
local function enter(ctx)
    if ctx.spawnFlags == 0 then subject = ctx else stale = ctx.id end
end
local function emit(ctx, token)
    assert(Realtime.write_MoveToEntity(Wire.out, ctx.id, token, ctx.id, 3, 2))
    return Realtime.write_MoveToEntity(Wire.out, ctx.id, token, ctx.id, 3, 2)
end
local function run(ctx)
    if ctx.spawnFlags == 0 then
        local result = Scheduler.runAction(ctx, emit, nil)
        assert(result == Core.ActionResult.Succeeded)
        assert(LF.requestDespawn(ctx, 77))
    end
end
HFSM.register(LF.name("CAbi"), HFSM.define({
    name = "CAbi", initial = "Active", stateNames = { "Active" },
    states = { Active = { enter = enter, run = run } },
}))
Step.onPostStep(function()
    assert(not subject._faulted, subject._error)
    if LF.frame() == 2 then
        assert(Realtime.write_StopMove(Wire.out, subject.id))
        assert(Realtime.write_StopMove(Wire.out, stale))
    end
end)
return boot
)lua");
    LfRuntimeConfigC config;
    lf_runtime_config_init(&config);
    config.EnableNativeCodegen = 0;
    config.WatchdogMs = 1000;
    config.EntryModule = "@acceptance/entry";
    config.UserData = &host;
    config.ReadScript = [](void* context, const char* path, std::uint8_t** data, std::size_t* size,
                            std::uint8_t* bytecode, LfVfsFreeFn* release) -> std::int32_t {
        bool native = *bytecode != 0;
        const bool found = Host::Read(context, path, data, size, &native, release);
        *bytecode = static_cast<std::uint8_t>(native);
        return found;
    };
    auto* runtime = lf_runtime_create(&config);
    REQUIRE(runtime && lf_runtime_register_script_root(runtime, "acceptance", ".") == 0);
    REQUIRE(lf_runtime_register_core_schemas(runtime, LF_CORE_SCHEMA_REALTIME) == 0);
    static_assert(sizeof(void*) != 8 || (sizeof(LfRuntimeConfigC) == 80 && offsetof(LfRuntimeConfigC, WatchdogMs) == 68));
    REQUIRE(lf_runtime_configure_watchdogs(nullptr, 1, 1, 1) == -1);
    host.DelayOnRead = Entry;
    host.ReadDelay = std::chrono::milliseconds(40);
    REQUIRE(lf_runtime_configure_watchdogs(runtime, 10, 1, 1) == 0);
    REQUIRE(lf_runtime_boot(runtime) == -1);
    REQUIRE(lf_runtime_configure_watchdogs(runtime, 0, 1000, 1000) == 0);
    REQUIRE(lf_runtime_boot(runtime) == 0);
    REQUIRE(lf_runtime_configure_watchdogs(runtime, 1, 1, 1) == -1);
    const auto name = lf_intern_name(runtime, "CAbi");
    REQUIRE(name != 0);
    const auto entity = lf_entity_create(runtime, 1, name, 0, 0);
    const auto destroyed = lf_entity_create(runtime, 1, name, 1, 0);
    REQUIRE(entity && destroyed);
    LfBufferSlice slice{};
    REQUIRE(lf_outbound_view(runtime, &slice) != 0);
    REQUIRE(lf_runtime_begin_step(runtime, 0.01, 1) == 0);
    REQUIRE(lf_outbound_view(runtime, &slice) == 0 && slice.MessageCount == 2);
    FrameReader first({slice.Data, slice.Size});
    for (int i = 0; i < 2; ++i)
    {
        const auto message = first.Next();
        REQUIRE(message.Target.GetEntityId() == Handle{entity}.GetEntityId());
        REQUIRE(Payload<Realtime::MoveToEntity>(message).Token == 1);
    }
    first.ExpectEnd();
    LfActionTicketC ticket{}, unused{};
    REQUIRE(lf_acquire_action_ticket(runtime, 0, &ticket) == ::LF_TICKET_OK);
    REQUIRE(ticket.Handle == entity && ticket.Token == 1 && ticket.StartEpoch == 1);
    REQUIRE(lf_acquire_action_ticket(runtime, 1, &unused) == ::LF_TICKET_DUPLICATE_SKIP);
    const Core::ActionDone raw{1, 1, Result::Succeeded};
    REQUIRE(lf_inbound_write_raw(runtime, 0x0010, entity, &raw, Core::ActionDone::WireSize) != 0);
    lf_runtime_end_step(runtime);
#ifndef NDEBUG
    // The backing buffer is still allocated here. Only test code inspects its poison.
    for (std::uint32_t i = 0; i < slice.Size; ++i)
        REQUIRE(slice.Data[i] == 0xDD);
#endif
    REQUIRE(lf_outbound_view(runtime, &slice) != 0 && slice.Data == nullptr);
    REQUIRE(lf_submit_action_done(runtime, &ticket, static_cast<std::uint8_t>(Result::Succeeded)) == 0);
    REQUIRE(lf_submit_action_done(runtime, &ticket, static_cast<std::uint8_t>(Result::Succeeded)) != 0);
    lf_entity_destroy(runtime, destroyed, 0);
    REQUIRE(lf_runtime_begin_step(runtime, 0.01, 2) == 0);
    REQUIRE(lf_outbound_view(runtime, &slice) == 0 && slice.MessageCount == 3);
    REQUIRE(lf_acquire_action_ticket(runtime, 1, &unused) == ::LF_TICKET_NO_TICKET_VALID && unused.Token == 0);
    REQUIRE(lf_acquire_action_ticket(runtime, 2, &unused) == ::LF_TICKET_INVALID);
    REQUIRE(Payload<Core::RequestDespawn>(FrameReader({slice.Data, slice.Size}).Next()).Reason == 77);
    lf_runtime_end_step(runtime);
    unsigned calls = 0;
    REQUIRE(lf_runtime_step_with_callback(runtime, 0.01, 3,
        [](void* context, const LfBufferSlice* view, std::uint32_t frame) {
            REQUIRE(frame == 3 && view->Data && view->Size == sizeof(FrameHeader) && view->MessageCount == 0);
            ++*static_cast<unsigned*>(context);
        }, &calls) == 0);
    REQUIRE(calls == 1 && lf_outbound_view(runtime, &slice) != 0);
    lf_runtime_destroy(runtime);

    ActionWorld cpp(true);
    Executor executor(cpp.Vm, true);
    REQUIRE(cpp.Vm.RegisterHostDispatcher(HostType::Actor, &executor));
    cpp.SetEntry(R"lua(
local HFSM = require("@luauflow/hfsm")
local LF = require("@luauflow/core")
local Realtime = require("@luauflow-gen/CoreRealtime.buffer.gen")
local Wire = require("@luauflow/wire")
HFSM.register(LF.name("Control"), HFSM.define({
    name = "Control", initial = "Active", stateNames = { "Active" },
    states = { Active = { enter = function(ctx) assert(Realtime.write_StopMove(Wire.out, ctx.id)) end } },
}))
)lua");
    cpp.Boot();
    cpp.Spawn("Control");
    cpp.Begin(1);
    ActionTicket control;
    REQUIRE(cpp.Vm.AcquireActionTicket(0, control) == lf::LF_TICKET_NO_TICKET_VALID);
    cpp.Vm.DispatchOutbound();
    REQUIRE(executor.Calls == 1);
    cpp.Vm.EndStep();
    cpp.Begin(0);
    ExpectInbound(cpp, {});
    cpp.Vm.EndStep();
}
}

namespace acceptance
{
static void SampleIsolatedRuntimes()
{
    using Clock = std::chrono::steady_clock;
    auto record = [](auto& samples, auto fn) {
        const auto start = Clock::now();
        fn();
        samples.push_back(std::chrono::duration<double, std::micro>(Clock::now() - start).count());
    };
    auto report = [](const char* label, auto& samples) {
        std::sort(samples.begin(), samples.end());
        double total = 0;
        for (double us : samples) total += us;
        std::printf("LF_BENCH %s n=%zu mean_us=%.4f p95_us=%.4f p99_us=%.4f max_us=%.4f\n", label, samples.size(),
            total / static_cast<double>(samples.size()), samples[samples.size() * 95 / 100 - 1],
            samples[samples.size() * 99 / 100 - 1], samples.back());
    };
    World source;
    source.SetEntry("");
    source.Config.WatchdogMs = 0;
    std::vector<double> create, boot, reboot, dispose, steps;
    steps.reserve(10000);
    for (unsigned i = 0; i < 100; ++i)
    {
        std::unique_ptr<Runtime> runtime;
        record(create, [&] { runtime = std::make_unique<Runtime>(); });
        Core::RegisterSchema(runtime->GetSchemaRegistry());
        REQUIRE(runtime->RegisterScriptRoot("acceptance", "."));
        record(boot, [&] { REQUIRE(runtime->Boot(source.Config)); });
        const auto id = runtime->GetRuntimeId();
        record(reboot, [&] { REQUIRE(runtime->Reboot()); });
        REQUIRE(runtime->GetRuntimeId() != id);
        if (i == 0)
        {
            std::uint32_t frame = 0;
            const auto tick = [&] { REQUIRE(runtime->Step(1.0 / 60.0, ++frame).Status == StepStatus::Ok); };
            for (int n = 0; n < 1000; ++n) tick();
            const auto stats = runtime->GetStats();
            for (int n = 0; n < 10000; ++n) record(steps, tick);
            const auto allocated = runtime->GetStats().AllocatedBytes - stats.AllocatedBytes;
            std::printf("LF_VM empty_bytes=%llu allocated_per_step=%.4f\n",
                static_cast<unsigned long long>(stats.VMBytes), static_cast<double>(allocated) / 10000);
            REQUIRE(allocated < 1024u * 10000u);
        }
        record(dispose, [&] { runtime.reset(); });
        REQUIRE(source.Vfs.Bytes == 0);
    }
    report("empty_step", steps);
    report("create", create);
    report("boot", boot);
    report("reboot", reboot);
    report("dispose", dispose);
}

void RuntimeIsolation()
{
    SampleIsolatedRuntimes();
    std::array<ActionWorld, 4> rooms;
    std::array<ActionTicket, 4> tickets{};
    for (unsigned i = 0; i < rooms.size(); ++i)
    {
        auto& room = rooms[i];
        room.Boot();
        tickets[i] = room.Start();
        REQUIRE(tickets[i].Handle == tickets[0].Handle && tickets[i].Token == tickets[0].Token);
        REQUIRE(room.Vm.IsCurrent({tickets[i].RuntimeId, tickets[i].Handle}));
        if (i)
        {
            REQUIRE(!room.Vm.IsCurrent({tickets[0].RuntimeId, tickets[i].Handle}));
            REQUIRE(room.Vm.SubmitActionDone(tickets[0], Result::Failed) == BufferStatus::InvalidTicket);
        }
    }
    rooms[0].Begin(0);
    REQUIRE(rooms[1].Vm.BeginStep(0.02, 2).Status == StepStatus::Busy);
    rooms[0].Vm.EndStep();
    REQUIRE(rooms[0].Vm.Reboot());
    REQUIRE(rooms[0].Vm.GetRuntimeId() != tickets[0].RuntimeId);
    REQUIRE(rooms[0].Vm.SubmitActionDone(tickets[0], Result::Failed) == BufferStatus::InvalidTicket);
    rooms[0].Vm.Shutdown();
    for (unsigned i = 1; i < rooms.size(); ++i)
    {
        auto& room = rooms[i];
        REQUIRE(room.Vm.SubmitActionDone(tickets[i], Result::Failed) == BufferStatus::Ok);
        room.Begin(1);
        room.ExpectResult(tickets[i].Handle, Result::Failed);
        room.Vm.EndStep();
    }
}

void QueueCapacities()
{
    World normal;
    normal.SetEntry("");
    normal.Boot();
    const auto initial = normal.Vm.GetNativeMemoryStats();
    REQUIRE(initial.WorkerShardBytes && initial.WorkerRecordBytes && !initial.WorkerPayloadBytes);
    REQUIRE(initial.ControlQueueBytes && initial.VMBytes == normal.Vm.GetStats().VMBytes);
    REQUIRE(initial.InboundBufferBytes == normal.Config.InitialInboundBytes);
    REQUIRE(initial.OutboundBufferBytes == normal.Config.InitialOutboundBytes);
    REQUIRE(normal.Vm.GetInboundStaging().GetShardCount() == 32 && !normal.Vm.GetPolicyHash());

    for (const auto invalid : {RuntimeQueueConfig{0}, RuntimeQueueConfig{1, true, 0, 1},
        RuntimeQueueConfig{1, true, 1, 0}, RuntimeQueueConfig{UINT32_MAX, false},
        RuntimeQueueConfig{1, true, 1, UINT32_MAX}, RuntimeQueueConfig{1, true, UINT32_MAX, UINT32_MAX}})
    {
        World rejected;
        rejected.SetEntry("");
        rejected.Config.QueueConfig = invalid;
        REQUIRE(!invalid.IsValid() && !rejected.Vm.Boot(rejected.Config));
    }

    const Core::Signal signal{1, 2, {}};
    const BufferSlice bytes{reinterpret_cast<const std::uint8_t*>(&signal), signal.WireSize};
    World light;
    light.Config.QueueConfig = RuntimeQueueConfig::ObjectOnly();
    light.SetEntry("");
    light.Boot();
    auto& disabled = light.Vm.GetInboundStaging();
    REQUIRE(disabled.GetShardCount() == 0 && disabled.Drain(nullptr, nullptr, nullptr) == BufferStatus::Ok);
    REQUIRE(disabled.PushEvent(0, signal.MessageId, {}, bytes) != BufferStatus::Ok);
    REQUIRE(disabled.PushReceiptCandidate(0, {}, Result::Succeeded) != BufferStatus::Ok);
    const auto stats = light.Vm.GetNativeMemoryStats();
    REQUIRE(!stats.WorkerShardBytes && !stats.WorkerRecordBytes && !stats.WorkerPayloadBytes);
    REQUIRE(stats.ControlQueueBytes == initial.ControlQueueBytes && light.Vm.GetPolicyHash());
    light.Step();

    World one;
    one.Config.QueueConfig = {1, true, 1, 1};
    one.SetEntry("require('@luauflow/core').name('Test')");
    one.Boot();
    one.Config.QueueConfig = {}; // The caller no longer owns the live configuration.
    auto& staging = one.Vm.GetInboundStaging();
    REQUIRE(staging.GetShardCount() == 1);
    REQUIRE(staging.PushEvent(1, signal.MessageId, {}, bytes) == BufferStatus::InvalidArgument);
    REQUIRE(staging.PushEvent(0, signal.MessageId, {}, bytes) == BufferStatus::Ok);
    REQUIRE(staging.PushEvent(0, signal.MessageId, {}, bytes) == BufferStatus::Overflow);
    REQUIRE(one.Vm.GetNativeMemoryStats().WorkerPayloadBytes == signal.WireSize);
    REQUIRE(one.Vm.GetPolicyHash() && one.Vm.GetPolicyHash() != light.Vm.GetPolicyHash());
    const auto name = one.Vm.GetNameTable().Find("Test");
    REQUIRE(!one.Vm.CreateEntity(HostType::Virtual, name, 0, 0).IsZero());
    REQUIRE(one.Vm.GetNativeMemoryStats().HandleRegistryBytes);
    REQUIRE(one.Vm.CreateEntity(HostType::Virtual, name, 0, 0).IsZero());
    REQUIRE(one.Vm.GetState() == RuntimeState::Faulted);
}

void RuntimePolicies()
{
    World small;
    small.Config.MaxVMMemoryMB = 1;
    // Force a real rejected allocation even if the framework shrinks in future.
    small.SetEntry("local tooLarge = buffer.create(1024 * 1024)");
    REQUIRE(!small.Vm.Boot(small.Config));
    const auto& fault = small.Vm.GetFaultInfo();
    REQUIRE(fault.Kind == FaultKind::ResourceLimit && fault.Limit == Resource::VMBytes);
    REQUIRE(fault.Phase == FaultPhase::Boot && fault.Usage > 1024 * 1024);
    REQUIRE(small.Vm.GetResourceStats().Usage[static_cast<unsigned>(Resource::VMBytes)].Rejections != 0);
    small.Config.MaxVMMemoryMB = 16;
    small.Boot();
    REQUIRE(small.Vm.GetFaultInfo().Kind == FaultKind::None);

    REQUIRE(!small.Vm.GetResourceStats().Usage[static_cast<unsigned>(Resource::VMBytes)].Rejections);
    small.SetEntry("local oversized=buffer.create(16*1024*1024)");
    HotReloadResult candidate;
    REQUIRE(small.Vm.HotReload({&Entry, 1}, candidate) == HotReloadStatus::Failed);
    REQUIRE(!candidate.Diagnostics.empty() && small.Vm.GetFaultInfo().Kind == FaultKind::None);
    small.Step();
    small.Vm.FaultExternal("unrelated");
    REQUIRE(small.Vm.GetFaultInfo().Limit == Resource::None && small.Vm.GetFaultInfo().Usage == 0);

    World caught;
    caught.Config.MaxVMMemoryMB = 8;
    caught.Vfs.Scripts["@acceptance/oom.luau"] = "return buffer.create(8*1024*1024)";
    caught.SetEntry("assert(not pcall(require, './oom')) error('unrelated')");
    REQUIRE(!caught.Vm.Boot(caught.Config));
    REQUIRE(caught.Vm.GetResourceStats().Usage[static_cast<unsigned>(Resource::VMBytes)].Rejections);
    REQUIRE(caught.Vm.GetFaultInfo().Kind == FaultKind::Script && caught.Vm.GetFaultInfo().Usage == 0);

    World prewarm;
    prewarm.Config.MaxVMMemoryMB = 8;
    prewarm.Vfs.Scripts[std::string(Entry)] = R"lua(
local boot = require("@luauflow/boot")
return {schemaHashes=boot.schemaHashes, stepLoop=function() buffer.create(8*1024*1024) end}
)lua";
    REQUIRE(!prewarm.Vm.Boot(prewarm.Config));
    REQUIRE(prewarm.Vm.GetFaultInfo().Kind == FaultKind::ResourceLimit);
    REQUIRE(prewarm.Vm.GetFaultInfo().Limit == Resource::VMBytes);

    World recovering;
    recovering.Config.MaxVMMemoryMB = 8;
    recovering.SetEntry(R"lua(
local frame = 0
require("@luauflow/step").onPostStep(function()
    frame += 1
    if frame == 1 then assert(not pcall(buffer.create, 8*1024*1024))
    else error("unrelated script error") end
end)
)lua");
    recovering.Boot();
    recovering.Step();
    REQUIRE(recovering.Vm.GetFaultInfo().Kind == FaultKind::None);
    REQUIRE(recovering.Vm.GetResourceStats().Usage[static_cast<unsigned>(Resource::VMBytes)].FirstFrame == 1);
    REQUIRE(recovering.Vm.BeginStep(0.01, 2).Status == StepStatus::Faulted);
    REQUIRE(recovering.Vm.GetFaultInfo().Limit == Resource::None);

    World lazy;
    lazy.Config.MaxVMMemoryMB = 8;
    lazy.Vfs.Scripts["@acceptance/oom.luau"] = "return buffer.create(8*1024*1024)";
    lazy.SetEntry("require('@luauflow/step').onPostStep(function() require('./oom') end)");
    lazy.Boot();
    REQUIRE(lazy.Vm.BeginStep(0.01, 3).Status == StepStatus::Faulted);
    REQUIRE(lazy.Vm.GetFaultInfo().Kind == FaultKind::ResourceLimit);
    REQUIRE(lazy.Vm.GetFaultInfo().Limit == Resource::VMBytes && lazy.Vm.GetFaultInfo().FrameIndex == 3);

    World fatal;
    fatal.Config.MaxVMMemoryMB = 8;
    fatal.SetEntry("require('@luauflow/step').onPostStep(function() buffer.create(8*1024*1024) end)");
    fatal.Boot();
    REQUIRE(fatal.Vm.BeginStep(0.01, 7).Status == StepStatus::Faulted);
    REQUIRE(fatal.Vm.GetFaultInfo().Kind == FaultKind::ResourceLimit);
    REQUIRE(fatal.Vm.GetFaultInfo().Limit == Resource::VMBytes && fatal.Vm.GetFaultInfo().FrameIndex == 7);
    REQUIRE(fatal.Vm.GetFaultInfo().Usage > 8 * 1024 * 1024);

    // Sealing can grow the Luau-owned front buffer before the step thread resumes.
    World sealing;
    sealing.Config.MaxVMMemoryMB = 8;
    sealing.Config.MaxBufferBytes = 16 * 1024 * 1024;
    sealing.SetEntry("");
    sealing.Boot();
    const Core::Signal signal{1, 0, {}};
    for (std::size_t i = 0; i < 300000; ++i)
        sealing.Send({}, signal);
    REQUIRE(sealing.Vm.BeginStep(0.01, 7).Status == StepStatus::Faulted);
    const auto& sealFault = sealing.Vm.GetFaultInfo();
    REQUIRE(sealFault.Kind == FaultKind::ResourceLimit && sealFault.Limit == Resource::VMBytes);
    REQUIRE(sealFault.Phase == FaultPhase::Step && sealFault.FrameIndex == 7);
    REQUIRE(sealFault.Usage > 8 * 1024 * 1024);
    const auto& memory = sealing.Vm.GetResourceStats().Usage[static_cast<unsigned>(Resource::VMBytes)];
    REQUIRE(memory.FirstFrame == 7 && memory.Rejections != 0);

    World idle;
    idle.SetEntry("");
    RuntimePolicy inboundLimit;
    inboundLimit.Limits.MaxInboundMessagesPerStep = 2;
    REQUIRE(idle.Vm.SetPolicy(inboundLimit));
    idle.Boot();
    const Core::Signal ping{1, 0, {}};
    idle.Send({}, ping);
    idle.Send({}, ping);
    REQUIRE(idle.Vm.WriteInboundRaw(Core::Id::Signal, {}, &ping, ping.WireSize) == BufferStatus::InvalidCapacity);
    idle.Step();
    idle.Step();
    const auto& inbound = idle.Vm.GetResourceStats().Usage[static_cast<unsigned>(Resource::Inbound)];
    REQUIRE(inbound.Current == 0 && inbound.Peak == 2 && inbound.Rejections == 1 && inbound.FirstFrame == 0);

    ActionWorld world(true);
    RuntimePolicy policy;
    policy.RestrictIntents = true;
    std::uint16_t allowed[] = {Core::RequestDespawn::MessageId};
    policy.Intents = allowed;
    policy.Limits.MaxEntities = 1;
    REQUIRE(world.Vm.SetPolicy(policy));
    allowed[0] = Realtime::MoveToEntity::MessageId;
    world.Boot();
    REQUIRE(world.Vm.GetPolicyHash() && !world.Vm.SetPolicy(policy));
    const auto subject = world.Spawn("OneAction");
    REQUIRE(world.Vm.CreateEntity(HostType::Actor, world.Vm.InternName("OneAction"), 0, 0).IsZero());
    world.Step();
    REQUIRE(world.Vm.GetResourceStats().IntentDenials == 1);
    world.Begin(1);
    world.ExpectResult(subject, Result::Failed);
    world.Vm.EndStep();
    world.Step();

    ActionWorld mixed(true);
    RuntimePolicy auth;
    unsigned calls = 0;
    auth.UserData = &calls;
    auth.AuthorizeIntent = [](void* data, const IntentAuthorizationContext& request) -> std::int32_t {
        if (!request.HasAsyncToken) return 1;
        REQUIRE(request.Subject == ReadUnaligned<Handle>(request.Payload + offsetof(Realtime::MoveToEntity, GoalEntity)));
        return ++*static_cast<unsigned*>(data) % 2 == 0;
    };
    REQUIRE(mixed.Vm.SetPolicy(auth));
    mixed.Boot();
    mixed.Spawn("OneAction");
    const auto kept = mixed.Spawn("OneAction");
    mixed.Begin(1);
    REQUIRE(calls == 2 && mixed.Acquire().Handle == kept);
    mixed.Vm.EndStep();

    World cache;
    cache.SetEntry("local a = require('./data') assert(a == 42) local ok = pcall(require, '@acceptance/data') assert(not ok)");
    cache.Vfs.Scripts["@acceptance/data.luau"] = "return 42";
    unsigned reads = 0;
    RuntimePolicy access;
    access.UserData = &reads;
    access.CheckModule = [](void* count, const ModuleAccessContext& ctx) -> std::int32_t {
        if (std::string_view(ctx.RequestedModule) != "@acceptance/data") return 1;
        REQUIRE(!ctx.IsEntryModule && std::string_view(ctx.Importer) == "@acceptance/entry");
        return ++*static_cast<unsigned*>(count) == 1;
    };
    REQUIRE(cache.Vm.SetPolicy(access));
    cache.Boot();
    REQUIRE(reads == 2 && cache.Vm.GetResourceStats().ModuleDenials == 1);

    World denied;
    denied.SetEntry("");
    RuntimePolicy deny;
    deny.CheckModule = [](void*, const ModuleAccessContext& request) { return request.IsEntryModule ? 0 : 1; };
    REQUIRE(denied.Vm.SetPolicy(deny) && !denied.Vm.Boot(denied.Config));
    REQUIRE(denied.Vm.GetResourceStats().ModuleDenials == 1);
    World limit;
    limit.SetEntry("");
    RuntimePolicy tiny;
    tiny.Limits.MaxModuleBytes = 1;
    REQUIRE(limit.Vm.SetPolicy(tiny) && !limit.Vm.Boot(limit.Config));
    REQUIRE(limit.Vm.GetResourceStats().Usage[static_cast<unsigned>(Resource::ModuleBytes)].Rejections);
    World deterministic;
    deterministic.EnableDeterministicExecution();
    deterministic.SetEntry("");
    REQUIRE(deterministic.Vm.SetPolicy(auth) && !deterministic.Vm.Boot(deterministic.Config));
    REQUIRE(deterministic.Vm.GetFaultInfo().Kind == FaultKind::Policy);

    World budgeted;
    budgeted.Config.WatchdogMs = 0;
    budgeted.Config.BootWatchdogMs = 0;
    budgeted.SetEntry("local n = 0 for i=1,1000000 do n += i end assert(n > 0)");
    RuntimePolicy budget;
    budget.Limits.MaxExecutionSafepoints = 500;
    REQUIRE(budgeted.Vm.SetPolicy(budget));
    REQUIRE(!budgeted.Vm.Boot(budgeted.Config));
    REQUIRE(budgeted.Vm.GetFaultInfo().Kind == FaultKind::ResourceLimit);
    REQUIRE(budgeted.Vm.GetResourceStats().Usage[static_cast<unsigned>(Resource::Safepoints)].Rejections);

    World hot;
    hot.SetEntry("");
    budget.Limits.MaxExecutionSafepoints = 50000;
    REQUIRE(hot.Vm.SetPolicy(budget));
    hot.Boot();
    const auto generation = hot.Vm.GetRuntimeId();
    hot.SetEntry("local n = 0 for i=1,1000000 do n += i end assert(n > 0)");
    HotReloadResult reload;
    REQUIRE(hot.Vm.HotReload({&Entry, 1}, reload) == HotReloadStatus::Failed);
    REQUIRE(hot.Vm.GetRuntimeId() == generation);
    hot.Step();
    hot.SetEntry("");
    REQUIRE(hot.Vm.HotReload({&Entry, 1}, reload) == HotReloadStatus::Ok);
    hot.Step();
}
}

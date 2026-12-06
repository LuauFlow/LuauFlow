// Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
#include "luauflow/replay.hpp"

#include "luauflow/generated/CoreDeterminism.buffer.gen.hpp"
#include "luauflow/generated/CorePresentation.buffer.gen.hpp"
#include "wide_math.hpp"
#include "wire_io.hpp"

#include <algorithm>

namespace lf::det
{
namespace
{
namespace Core = gen::Core;
namespace Movement = gen::CoreDeterminism;
namespace Presentation = gen::CorePresentation;
using Core::ActionResult;
using detail::Magnitude;
using detail::Multiply;

bool ValidPosition(FixedVec3 value)
{
    return value.X.IsInValidRange() && value.Y.IsInValidRange() && value.Z.IsInValidRange();
}

auto DistanceSquared(const std::array<std::int64_t, 3>& delta)
{
    return detail::Add(detail::Add(Multiply(Magnitude(delta[0]), Magnitude(delta[0])),
        Multiply(Magnitude(delta[1]), Magnitude(delta[1]))), Multiply(Magnitude(delta[2]), Magnitude(delta[2])));
}

bool Move(FixedVec3& position, FixedVec3 goal, std::uint64_t step, std::uint64_t radius)
{
    const auto radiusSquared = Multiply(radius, radius);
    std::array delta{goal.X.Raw - position.X.Raw, goal.Y.Raw - position.Y.Raw, goal.Z.Raw - position.Z.Raw};
    const auto distanceSquared = DistanceSquared(delta);
    if (distanceSquared <= radiusSquared)
        return true;
    if (distanceSquared <= Multiply(step, step))
    {
        position = goal;
        return true;
    }
    if (step == 0)
        return false;

    // The full fixed domain needs up to 110 bits for squared distance. Retain the
    // raw products to compare radii exactly, including separations below one unit.
    auto distance = detail::Sqrt(distanceSquared, std::uint64_t{1} << 55);
    distance += Multiply(distance, distance) != distanceSquared;
    std::array<std::int64_t, 3> offset{};
    std::size_t largest = 0;
    for (std::size_t axis = 0; axis < delta.size(); ++axis)
    {
        const auto amount = detail::Divide(Multiply(Magnitude(delta[axis]), step), distance);
        offset[axis] = delta[axis] < 0 ? -static_cast<std::int64_t>(amount) : static_cast<std::int64_t>(amount);
        if (Magnitude(delta[axis]) > Magnitude(delta[largest]))
            largest = axis;
    }
    // Quantization must still make progress on a diagonal with a one-tick step.
    if (offset == std::array<std::int64_t, 3>{})
        offset[largest] = delta[largest] < 0 ? -1 : 1;

    position.X.Raw += offset[0];
    position.Y.Raw += offset[1];
    position.Z.Raw += offset[2];
    for (std::size_t axis = 0; axis < delta.size(); ++axis)
        delta[axis] -= offset[axis];
    return DistanceSquared(delta) <= radiusSquared;
}

void WritePosition(detail::Writer& writer, FixedVec3 position)
{
    writer.Put(position.X.Raw);
    writer.Put(position.Y.Raw);
    writer.Put(position.Z.Raw);
}

bool ReadPosition(detail::Reader& reader, FixedVec3& position)
{
    return reader.Get(position.X.Raw) && reader.Get(position.Y.Raw) &&
        reader.Get(position.Z.Raw) && ValidPosition(position);
}
}

bool CoreDeterministicSim::GetPosition(std::uint64_t entityId, FixedVec3& outPosition) const
{
    if (!m_Runtime.IsOwner())
        return false;
    const auto found = m_Entities.find(entityId);
    if (found == m_Entities.end())
        return false;
    outPosition = found->second.Position;
    return true;
}

bool CoreDeterministicSim::SetPosition(std::uint64_t entityId, FixedVec3 position)
{
    if (!m_Runtime.IsOwner() || m_Runtime.m_Phase != Runtime::FramePhase::Idle ||
        m_Runtime.GetState() != RuntimeState::Running || !ValidPosition(position))
        return false;
    const auto found = m_Entities.find(entityId);
    if (found == m_Entities.end())
        return false;
    found->second.Position = position;
    return true;
}

bool CoreDeterministicSim::Complete(Action& action, ActionResult result)
{
    const auto ticket = action.Ticket;
    action = {};
    return m_Runtime.SubmitActionDone(ticket, result,
        ProducerKey::Make(ProducerDomain::DeterministicSimEntity, ticket.Handle.GetEntityId(), 1)) == BufferStatus::Ok;
}

void CoreDeterministicSim::Consume(const MessageView& message, Handle target, const ActionTicket* ticket)
{
    const auto found = m_Entities.find(target.GetEntityId());
    if (found == m_Entities.end())
        return;
    auto& action = found->second.Active;
    const bool moving = action.Kind == Intent::MoveTo || action.Kind == Intent::Follow;
    if (!ticket)
    {
        if (message.MessageId == Movement::Id::StopMoveFixed && moving)
            Complete(action, ActionResult::Cancelled);
        else if (const auto cancel = message.ReadAs<Core::CancelAction>();
            action.Kind != Intent::Idle && cancel && cancel->Token == action.Ticket.Token)
        {
            // BuildTickets can already have reserved the slot for a newer command in this frame.
            auto* slot = m_Runtime.m_Handles.FindInFlight(action.Ticket.Handle);
            if (slot && slot->ActiveToken == action.Ticket.Token && !slot->bCompleted &&
                Complete(action, ActionResult::Cancelled))
                slot->bCancelledByScript = true;
        }
        return;
    }

    action = {};
    action.Ticket = *ticket;
    if (const auto play = message.ReadAs<Presentation::PlayAction>())
    {
        const auto* catalog = m_Runtime.m_Config.ActionCatalog;
        const auto* entry = catalog ? catalog->FindByNameId(play->Action) : nullptr;
        const std::uint64_t rate = play->PlayRateMilli;
        if (rate != 0 && entry && entry->DurationMs != 0)
        {
            action.Kind = Intent::PlayAction;
            action.RemainingMs = (std::max)(std::uint64_t{1}, (std::uint64_t{entry->DurationMs} * 1000 + rate - 1) / rate);
            return;
        }
    }
    else if (message.MessageId == Movement::Id::MoveToFixed)
    {
        message.ReadField(offsetof(Movement::MoveToFixed, Goal), action.Goal);
        message.ReadField(offsetof(Movement::MoveToFixed, AcceptRadius), action.Radius);
        message.ReadField(offsetof(Movement::MoveToFixed, SpeedMode), action.SpeedMode);
        if (ValidPosition(action.Goal) && action.Radius.IsInValidRange() && action.Radius.Raw >= 0)
        {
            action.Kind = Intent::MoveTo;
            return;
        }
    }
    else if (message.MessageId == Movement::Id::MoveToEntityFixed)
    {
        Handle goal;
        message.ReadField(offsetof(Movement::MoveToEntityFixed, GoalEntity), goal);
        message.ReadField(offsetof(Movement::MoveToEntityFixed, AcceptRadius), action.Radius);
        message.ReadField(offsetof(Movement::MoveToEntityFixed, SpeedMode), action.SpeedMode);
        if (m_Entities.contains(goal.GetEntityId()) && action.Radius.IsInValidRange() && action.Radius.Raw >= 0)
        {
            action.Kind = Intent::Follow;
            action.GoalEntity = goal.GetEntityId();
            return;
        }
    }
    Complete(action, ActionResult::Failed);
}

void CoreDeterministicSim::Advance(std::uint32_t dtMs)
{
    for (auto& [id, entity] : m_Entities)
    {
        entity.NextPosition = entity.Position;
        auto& action = entity.Active;
        if (action.Kind == Intent::Idle)
            continue;
        const auto* slot = m_Runtime.m_Handles.FindInFlight(action.Ticket.Handle);
        if (!slot || slot->bCompleted || slot->ActiveToken != action.Ticket.Token ||
            slot->ActiveEpoch != action.Ticket.StartEpoch)
        {
            action = {};
            continue;
        }
        if (action.Kind == Intent::PlayAction)
        {
            if (action.RemainingMs <= dtMs)
                Complete(action, ActionResult::Succeeded);
            else
                action.RemainingMs -= dtMs;
            continue;
        }

        auto goal = action.Goal;
        if (action.Kind == Intent::Follow)
        {
            const auto target = m_Entities.find(action.GoalEntity);
            if (target == m_Entities.end())
            {
                Complete(action, ActionResult::Failed);
                continue;
            }
            goal = target->second.Position;
        }
        // Built-in speed modes are 1 through 256 simulation units per second.
        std::int64_t step = 0;
        FixedMul((std::int64_t{action.SpeedMode} + 1) * Fixed::Scale, std::int64_t{dtMs} * 10, step);
        if (Move(entity.NextPosition, goal, static_cast<std::uint64_t>(step), static_cast<std::uint64_t>(action.Radius.Raw)))
            Complete(action, ActionResult::Succeeded);
    }
    for (auto& [id, entity] : m_Entities)
        entity.Position = entity.NextPosition;
}

std::vector<std::uint8_t> CoreDeterministicSim::SaveState() const
{
    if (!m_Runtime.IsOwner() || m_Runtime.GetState() != RuntimeState::Running ||
        m_Runtime.m_Phase != Runtime::FramePhase::Idle)
        return {};
    detail::Writer writer;
    writer.Put(static_cast<std::uint32_t>(m_Entities.size()));
    for (const auto& [id, entity] : m_Entities)
    {
        const auto& action = entity.Active;
        writer.Put(id);
        WritePosition(writer, entity.Position);
        writer.Put(static_cast<std::uint8_t>(action.Kind));
        if (action.Kind == Intent::Idle)
            continue;
        writer.Put(action.Ticket.Handle.Raw);
        writer.Put(action.Ticket.Token);
        writer.Put(action.Ticket.StartEpoch);
        switch (action.Kind)
        {
        case Intent::PlayAction:
            writer.Put(action.RemainingMs);
            break;
        case Intent::MoveTo:
            WritePosition(writer, action.Goal);
            break;
        case Intent::Follow:
            writer.Put(action.GoalEntity);
            break;
        case Intent::Idle:
            break;
        }
        if (action.Kind == Intent::MoveTo || action.Kind == Intent::Follow)
        {
            writer.Put(action.Radius.Raw);
            writer.Put(action.SpeedMode);
        }
    }
    return std::move(writer.Bytes);
}

bool CoreDeterministicSim::LoadState(std::span<const std::uint8_t> bytes)
{
    if (!m_Runtime.IsOwner() || m_Runtime.GetState() != RuntimeState::Running ||
        m_Runtime.m_Phase != Runtime::FramePhase::Idle)
        return false;
    detail::Reader reader(bytes);
    std::uint32_t count = 0;
    if (!reader.Get(count) || count != m_Entities.size())
        return false;
    std::map<std::uint64_t, Entity> entities;
    for (const auto& entry : m_Entities)
    {
        Entity entity;
        auto& action = entity.Active;
        std::uint64_t id = 0;
        std::uint8_t kind = 0;
        if (!reader.Get(id) || id != entry.first || !ReadPosition(reader, entity.Position) ||
            !reader.Get(kind) || kind > static_cast<std::uint8_t>(Intent::Follow))
            return false;
        action.Kind = static_cast<Intent>(kind);
        const auto current = m_Runtime.m_Handles.ResolveById(id).Handle;
        const auto* slot = m_Runtime.m_Handles.FindInFlight(current);
        if (!slot)
            return false;
        if (action.Kind == Intent::Idle)
        {
            if (slot->ActiveToken != 0 && !slot->bCompleted && slot->ActiveHandle == current)
                return false;
        }
        else
        {
            if (!reader.Get(action.Ticket.Handle.Raw) || !reader.Get(action.Ticket.Token) ||
                !reader.Get(action.Ticket.StartEpoch) || action.Ticket.Handle.GetEntityId() != id)
                return false;
            if (slot->bCompleted || action.Ticket.Token == 0 || slot->ActiveToken != action.Ticket.Token ||
                slot->ActiveHandle != action.Ticket.Handle || slot->ActiveEpoch != action.Ticket.StartEpoch)
                return false;
            action.Ticket.RuntimeId = m_Runtime.GetRuntimeId();
            if (action.Kind == Intent::PlayAction &&
                (!reader.Get(action.RemainingMs) || action.RemainingMs == 0 || action.RemainingMs > std::uint64_t{UINT32_MAX} * 1000))
                return false;
            if (action.Kind == Intent::MoveTo && !ReadPosition(reader, action.Goal))
                return false;
            if (action.Kind == Intent::Follow && (!reader.Get(action.GoalEntity) ||
                action.GoalEntity == 0 || action.GoalEntity > Handle::EntityIdMask))
                return false;
            if ((action.Kind == Intent::MoveTo || action.Kind == Intent::Follow) &&
                (!reader.Get(action.Radius.Raw) || action.Radius.Raw < 0 || !action.Radius.IsInValidRange() ||
                    !reader.Get(action.SpeedMode)))
                return false;
        }
        entities.emplace(id, entity);
    }
    if (!reader.Rest.empty())
        return false;
    m_Entities.swap(entities);
    return true;
}
}

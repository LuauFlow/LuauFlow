// Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
#pragma once

#include "luauflow/runtime.hpp"

namespace lf::det
{
// An optional Runtime-owned completion authority. Mutations use the Runtime owner thread.
class CoreDeterministicSim
{
public:
    LF_API bool GetPosition(std::uint64_t entityId, FixedVec3& outPosition) const;
    LF_API bool SetPosition(std::uint64_t entityId, FixedVec3 position);
    LF_API std::vector<std::uint8_t> SaveState() const;
    // The Runtime must already have matching live entities and in-flight action slots.
    LF_API bool LoadState(std::span<const std::uint8_t> bytes);

private:
    friend class lf::Runtime;
    friend struct ReplayCheckpointAccess;
    explicit CoreDeterministicSim(Runtime& runtime) : m_Runtime(runtime) {}

    enum class Intent : std::uint8_t { Idle, PlayAction, MoveTo, Follow };
    struct Action
    {
        Intent Kind = Intent::Idle;
        ActionTicket Ticket;
        FixedVec3 Goal;
        std::uint64_t GoalEntity = 0;
        std::uint64_t RemainingMs = 0;
        Fixed Radius;
        std::uint8_t SpeedMode = 0;
    };
    struct Entity
    {
        FixedVec3 Position;
        FixedVec3 NextPosition;
        Action Active;
    };

    void Consume(const MessageView& message, Handle target, const ActionTicket* ticket);
    void Advance(std::uint32_t dtMs);
    bool Complete(Action& action, gen::Core::ActionResult result);

    Runtime& m_Runtime;
    std::map<std::uint64_t, Entity> m_Entities;
};

inline constexpr std::uint32_t ReplayMagic = 0x0052464c; // LFR\0
inline constexpr std::uint16_t ReplayFormatVersion = 2;

struct ReplayHeader
{
    std::string RuntimeVersion;
    std::uint64_t ScriptBundleHash = 0;
    std::vector<std::string> EnabledModules; // Sorted UTF-8 names.
    std::uint64_t CombinedSchemaHash = 0;
    std::uint64_t ActionCatalogHash = 0;
    std::uint64_t MatchSeed = 0;
    std::uint32_t FixedDtMs = 0;
    std::uint32_t CheckpointInterval = 0;
    std::uint64_t PolicyHash = 0;
};

struct ReplayInput
{
    std::uint16_t MessageId = 0;
    Handle Target;
    ProducerKey Producer;
    std::vector<std::uint8_t> Payload;
};

struct ReplayFrame
{
    std::uint32_t FrameIndex = 0;
    std::uint64_t ExpectedFrameHash = 0;
    std::vector<ReplayInput> Inputs; // In submission order, including external lifecycle changes.
    std::vector<std::uint8_t> Inbound; // Sealed frame including generated receipts.
    std::vector<std::uint8_t> Outbound; // Reference bytes for Desync Dump.
    std::vector<std::uint8_t> Checkpoint;
};

struct ReplayRecording
{
    ReplayHeader Header;
    std::vector<ReplayFrame> Frames;
};

LF_API bool ValidateReplayHeader(const ReplayHeader& recorded, const ReplayHeader& local, std::string& error);
LF_API bool EncodeReplay(const ReplayRecording& recording, std::vector<std::uint8_t>& bytes, std::string& error);
LF_API bool DecodeReplay(std::span<const std::uint8_t> bytes, ReplayRecording& recording, std::string& error);
LF_API bool ApplyReplayInputs(Runtime& runtime, std::span<const ReplayInput> inputs, std::string& error);

// Capture after EndStep. Restore on a Runtime already at this frame with matching entities and tickets.
LF_API std::vector<std::uint8_t> CaptureCheckpoint(const Runtime& runtime, std::uint32_t frameIndex);
LF_API bool RestoreCheckpoint(Runtime& runtime, std::uint32_t frameIndex, std::span<const std::uint8_t> bytes);

// A restart checkpoint also stores native lifecycle/action state and caller-owned script data.
// Capture at a frame boundary with no host input queued. Staging producers must be quiescent.
LF_API std::vector<std::uint8_t> CaptureRestartCheckpoint(const Runtime& runtime, std::uint32_t frameIndex,
    std::span<const std::uint8_t> scriptState);
LF_API bool ReadRestartScriptState(std::uint32_t frameIndex, std::uint64_t frameHash,
    std::span<const std::uint8_t> checkpoint, std::span<const std::uint8_t>& scriptState, std::uint64_t policyHash = 0);
// Restore after Boot and before the first step or host input. The caller reconstructs its script state.
LF_API bool RestoreRestartCheckpoint(Runtime& runtime, std::uint32_t frameIndex, std::uint64_t frameHash,
    std::span<const std::uint8_t> checkpoint);

LF_API bool ValidateReplayFrame(const ReplayFrame& frame, const SchemaRegistry& schema, std::string& error);
LF_API std::string DumpDesync(const ReplayFrame& expected, std::uint64_t actualHash,
    BufferSlice inbound, BufferSlice outbound, const Runtime& runtime);
}

// Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
#pragma once

#include "luauflow/replay.hpp"

namespace replay_fixture
{
enum class VerifyStatus { Ok, InvalidRecording, Desync };

inline constexpr std::uint32_t DefaultCheckpointInterval = 500;
bool Generate(std::uint32_t frames, lf::det::ReplayRecording& recording, std::string& error,
    std::uint32_t checkpointInterval = DefaultCheckpointInterval, lf::RuntimeQueueConfig queues = {});
VerifyStatus Verify(const lf::det::ReplayRecording& recording, std::uint32_t injectFrame,
    std::vector<std::uint64_t>& hashes, std::string& dump, std::string& error,
    std::uint32_t fromCheckpoint = 0, std::uint32_t throughFrame = 0, lf::RuntimeQueueConfig queues = {});
}

// Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
#include "replay_fixture.hpp"

#include <charconv>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <locale>

namespace
{
using lf::det::ReplayRecording;
constexpr std::uintmax_t MaxFileBytes = 256u * 1024 * 1024;

struct Options
{
    std::filesystem::path Replay, Hashes, Dump;
    bool Generate = false;
    std::uint32_t Frames = 10000;
    std::uint32_t CheckpointInterval = replay_fixture::DefaultCheckpointInterval;
    std::uint32_t Inject = 0;
    std::uint32_t FromCheckpoint = 0;
    std::uint32_t ThroughFrame = 0;
};

bool Number(std::string_view arg, std::uint32_t& value, bool allowZero = false)
{
    const auto [end, error] = std::from_chars(arg.data(), arg.data() + arg.size(), value);
    return error == std::errc{} && end == arg.data() + arg.size() && (allowZero || value > 0);
}

bool Parse(int argc, char** argv, Options& options)
{
    if (argc < 5 || argc % 2 == 0)
        return false;
    const std::string_view mode = argv[1];
    if (mode != "--generate-fixture" && mode != "--verify")
        return false;
    options.Generate = mode == "--generate-fixture";
    options.Replay = argv[2];
    bool specifiedFrames = false;
    bool specifiedInterval = false;
    for (int i = 3; i < argc; i += 2)
    {
        const std::string_view flag = argv[i], value = argv[i + 1];
        if (value.empty() || value.starts_with("--"))
            return false;
        if (flag == "--hashes" && options.Hashes.empty())
            options.Hashes = argv[i + 1];
        else if (options.Generate && flag == "--frames" && !specifiedFrames &&
            Number(value, options.Frames) && options.Frames <= 100000)
            specifiedFrames = true;
        else if (options.Generate && flag == "--checkpoint-interval" && !specifiedInterval &&
            Number(value, options.CheckpointInterval, true))
            specifiedInterval = true;
        else if (!options.Generate && flag == "--from-checkpoint" && options.FromCheckpoint == 0 &&
            Number(value, options.FromCheckpoint))
            continue;
        else if (!options.Generate && flag == "--through-frame" && options.ThroughFrame == 0 &&
            Number(value, options.ThroughFrame))
            continue;
        else if (!options.Generate && flag == "--inject-desync-frame" && options.Inject == 0 &&
            Number(value, options.Inject))
            continue;
        else if (!options.Generate && flag == "--desync-dump" && options.Dump.empty())
            options.Dump = argv[i + 1];
        else
            return false;
    }
    return !options.Replay.empty() && !options.Hashes.empty() && (!options.Inject || !options.Dump.empty());
}

bool SameFile(const std::filesystem::path& lhs, const std::filesystem::path& rhs)
{
    if (lhs.empty() || rhs.empty())
        return false;
    std::error_code ec;
    if (std::filesystem::equivalent(lhs, rhs, ec))
        return true;
    const auto left = std::filesystem::weakly_canonical(lhs, ec);
    if (ec)
        return false;
    const auto right = std::filesystem::weakly_canonical(rhs, ec);
    return !ec && left == right;
}

bool ReadRecording(const std::filesystem::path& path, ReplayRecording& recording, std::string& error)
{
    std::ifstream stream(path, std::ios::binary | std::ios::ate);
    const auto size = stream ? static_cast<std::streamoff>(stream.tellg()) : -1;
    if (size <= 0 || static_cast<std::uintmax_t>(size) > MaxFileBytes)
    {
        error = "Cannot read replay file or file exceeds the replay size limit";
        return false;
    }
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(size));
    stream.seekg(0);
    stream.read(reinterpret_cast<char*>(bytes.data()), size);
    if (!stream)
    {
        error = "Could not read complete replay file";
        return false;
    }
    return lf::det::DecodeReplay(bytes, recording, error);
}

bool WriteBytes(const std::filesystem::path& path, const char* bytes, std::size_t size)
{
    std::ofstream stream(path, std::ios::binary);
    stream.write(bytes, static_cast<std::streamsize>(size));
    stream.close();
    return stream.good();
}

bool WriteHashes(const std::filesystem::path& path, const std::vector<std::uint64_t>& hashes,
    std::uint32_t afterFrame = 0)
{
    std::ofstream stream(path, std::ios::binary);
    stream.imbue(std::locale::classic());
    for (std::size_t i = 0; i < hashes.size(); ++i)
        stream << std::dec << (afterFrame + i + 1) << ' ' << std::hex << std::setfill('0') << std::setw(16) << hashes[i] << '\n';
    stream.close();
    return stream.good();
}

int Error(std::string_view error, int code = 1)
{
    std::cerr << "LuauFlowReplay: ";
    std::cerr.write(error.data(), static_cast<std::streamsize>(error.size()));
    std::cerr.put('\n');
    return code;
}
}

int main(int argc, char** argv)
{
    Options options;
    if (!Parse(argc, argv, options))
    {
        std::cerr << "Usage:\n"
            "  LuauFlowReplay --generate-fixture <replay.lfr> --frames 10000 --hashes <hashes.txt>"
            " [--checkpoint-interval 500]\n"
            "  LuauFlowReplay --verify <replay.lfr> --hashes <out_hashes.txt>"
            " [--from-checkpoint 5000] [--through-frame 5432]"
            " [--inject-desync-frame 5432 --desync-dump <dump.txt>]\n";
        return 2;
    }
    if (SameFile(options.Replay, options.Hashes) || SameFile(options.Replay, options.Dump) ||
        SameFile(options.Hashes, options.Dump))
        return Error("Replay, hash list and dump require distinct paths", 2);

    ReplayRecording recording;
    std::string error;
    std::vector<std::uint64_t> hashes;
    if (options.Generate)
    {
        std::vector<std::uint8_t> bytes;
        if (!replay_fixture::Generate(options.Frames, recording, error, options.CheckpointInterval) ||
            !lf::det::EncodeReplay(recording, bytes, error))
            return Error(error.empty() ? "Fixture generation failed" : error);
        if (bytes.size() > MaxFileBytes ||
            !WriteBytes(options.Replay, reinterpret_cast<const char*>(bytes.data()), bytes.size()))
            return Error("Could not write replay file");
        for (const auto& frame : recording.Frames)
            hashes.push_back(frame.ExpectedFrameHash);
        if (!WriteHashes(options.Hashes, hashes))
            return Error("Could not write recorded hashes");
        std::cout << "Recorded " << hashes.size() << " frames\n";
        return 0;
    }
    if (!ReadRecording(options.Replay, recording, error))
        return Error(error);
    std::string dump;
    const auto status = replay_fixture::Verify(recording, options.Inject, hashes, dump, error,
        options.FromCheckpoint, options.ThroughFrame);
    if (status == replay_fixture::VerifyStatus::InvalidRecording)
        return Error(error);
    if (!WriteHashes(options.Hashes, hashes, options.FromCheckpoint))
        return Error("Could not write replayed hashes");
    if (status == replay_fixture::VerifyStatus::Desync)
    {
        if (options.Dump.empty())
            std::cerr.write(dump.data(), static_cast<std::streamsize>(dump.size()));
        else if (!WriteBytes(options.Dump, dump.data(), dump.size()))
            return Error("Could not write Desync Dump");
        return Error(error, 3);
    }
    std::cout << "Verified " << hashes.size() << " frame hashes through frame "
        << options.FromCheckpoint + hashes.size() << '\n';
    return 0;
}

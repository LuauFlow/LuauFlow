// Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
#pragma once

#include "luauflow/runtime.hpp"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <string_view>

namespace lf
{
struct RuntimeTestAccess
{
    static auto RemainingAtPause(const Runtime& runtime)
    {
        return runtime.m_Watchdog.Deadline - runtime.m_Watchdog.PausedAt;
    }
    static auto PausedBudget(const Runtime& runtime)
    {
        return runtime.m_Watchdog.Paused ? runtime.m_Watchdog.BudgetMs : 0u;
    }
    static std::size_t ModuleCount(const Runtime& runtime) { return runtime.m_Modules.size(); }
    static lua_State* VmState(const Runtime& runtime) { return runtime.m_Lua; }
    static lua_State* FormulaThread(const Runtime& runtime) { return runtime.m_FormulaThread; }
    using FramePhase = Runtime::FramePhase;
    static void SetPhase(Runtime& runtime, FramePhase phase)
    {
        runtime.m_Phase = phase;
    }
    static NumericEvalStatus TestDuringReload(Runtime& runtime, NumericFormulaHandle handle, double& result)
    {
        auto* previous = runtime.m_Reload;
        runtime.m_Reload = reinterpret_cast<Runtime::Reload*>(&runtime);
        const auto status = runtime.EvaluateNumeric(handle, {}, result);
        runtime.m_Reload = previous;
        return status;
    }
    static void SetDebugPaused(Runtime& runtime, bool paused)
    {
        runtime.m_State = paused ? RuntimeState::DebugPaused : RuntimeState::Running;
    }
    static auto PausedThreads(const Runtime& runtime) { return runtime.m_PausedThreads.Active(); }
    static std::span<const int> DebugValueRefs(const Runtime& runtime) { return runtime.m_DebugValueRefs; }
    static BufferSlice Inbound(const Runtime& runtime) { return runtime.m_Inbound->Front(); }
    static std::size_t InboundCapacity(const Runtime& runtime)
    {
        return runtime.m_Inbound->FrontStorage().Capacity();
    }
    static const std::uint8_t* InboundData(const Runtime& runtime)
    {
        return runtime.m_Inbound->FrontStorage().Data();
    }
};
}

namespace runtime_test
{
using namespace lf;
namespace Core = lf::gen::Core;

inline void Require(bool condition, const char* expression, int line)
{
    if (!condition)
    {
        std::fprintf(stderr, "Line %d: %s\n", line, expression);
        std::exit(1);
    }
}
#define REQUIRE(...) Require(bool(__VA_ARGS__), #__VA_ARGS__, __LINE__)

struct Host
{
    std::map<std::string, std::string, std::less<>> Scripts;
    std::string Log;
    std::size_t Allocations = 0;
    std::size_t FailAt = (std::numeric_limits<std::size_t>::max)();
    std::size_t RejectSize = (std::numeric_limits<std::size_t>::max)();
    std::string_view FailOnRead;
    std::string_view DelayOnRead;
    std::chrono::milliseconds ReadDelay{0};
    std::size_t Bytes = 0;
    unsigned Released = 0;
    unsigned Observed = 0;

    static void* Allocate(void* context, void* ptr, std::size_t oldSize, std::size_t newSize)
    {
        auto& host = *static_cast<Host*>(context);
        if (newSize == 0)
        {
            REQUIRE(host.Bytes >= oldSize);
            host.Bytes -= oldSize;
            std::free(ptr);
            return nullptr;
        }
        if (++host.Allocations == host.FailAt || newSize >= host.RejectSize)
            return nullptr;
        void* result = std::realloc(ptr, newSize);
        if (result)
            host.Bytes = host.Bytes - oldSize + newSize;
        return result;
    }

    static void Release(void* context, std::uint8_t* data)
    {
        ++static_cast<Host*>(context)->Released;
        std::free(data);
    }

    static bool Read(void* context, const char* path, std::uint8_t** data,
        std::size_t* size, bool* bytecode, VfsFreeFn* release)
    {
        auto& host = *static_cast<Host*>(context);
        const auto found = host.Scripts.find(path);
        if (found == host.Scripts.end())
            return false;
        if (!host.DelayOnRead.empty() && std::string_view(path).starts_with(host.DelayOnRead))
            std::this_thread::sleep_for(host.ReadDelay);
        *bytecode = false;
        *size = found->second.size();
        *data = static_cast<std::uint8_t*>(std::malloc(*size));
        REQUIRE(*data);
        std::memcpy(*data, found->second.data(), *size);
        *release = Release;
        if (host.FailOnRead == path)
            host.RejectSize = 1;
        return true;
    }

    static void WriteLog(void* context, LogLevel level, const char* message)
    {
        REQUIRE(level != LogLevel::Fatal);
        auto& log = static_cast<Host*>(context)->Log;
        log += message;
        log += '\n';
    }

    static void Observe(void* context, const std::uint8_t* data, std::uint32_t size,
        std::uint32_t count, std::uint32_t frame)
    {
        REQUIRE(data && size >= sizeof(FrameHeader));
        const auto header = ReadUnaligned<FrameHeader>(data);
        REQUIRE(header.FrameIndex == frame && header.MessageCount == count);
        ++static_cast<Host*>(context)->Observed;
    }

    RuntimeConfig Config()
    {
        RuntimeConfig config;
        config.UserData = this;
        config.Alloc = Allocate;
        config.Log = WriteLog;
        config.ReadScript = Read;
        config.OnOutboundReady = Observe;
        config.EnableNativeCodegen = false;
        config.WatchdogMs = 0;
        return config;
    }
};

inline std::string ReadTextFile(const std::filesystem::path& path)
{
    std::ifstream file(path, std::ios::binary);
    REQUIRE(file.good());
    return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

inline void LoadFrameworkScripts(Host& host, bool withSpecs)
{
    const auto scripts = std::filesystem::path(__FILE__).parent_path().parent_path() / "Scripts";
    const auto load = [&](const std::filesystem::path& path, std::string key) {
        host.Scripts.emplace(std::move(key), ReadTextFile(path));
    };
    for (const auto& file : std::filesystem::directory_iterator(scripts / "LuauFlow"))
    {
        if (file.path().extension() == ".luau")
            load(file.path(), "@luauflow/" + file.path().filename().string());
    }
    load(scripts / "Generated/Core.buffer.gen.luau", "@luauflow-gen/Core.buffer.gen.luau");
    if (withSpecs)
    {
        load(scripts / "Generated/CoreRealtime.buffer.gen.luau", "@luauflow-gen/CoreRealtime.buffer.gen.luau");
        load(scripts / "Generated/CorePresentation.buffer.gen.luau", "@luauflow-gen/CorePresentation.buffer.gen.luau");
        load(scripts / "Generated/CoreDeterminism.buffer.gen.luau", "@luauflow-gen/CoreDeterminism.buffer.gen.luau");
        load(scripts / "Tests/core_framework.spec.luau", "@spec/core_framework.spec.luau");
    }
}

}

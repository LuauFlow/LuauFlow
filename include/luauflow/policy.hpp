// Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
#pragma once
#include "luauflow/types.hpp"
#include <array>
#include <span>

namespace lf
{
struct RuntimeEntityRef
{
    std::uint64_t RuntimeId = 0;
    Handle Entity{};
};

enum class ScriptLoadPolicy : std::uint8_t { Legacy, SourceOnly, VerifiedBytecodeOnly, PreferVerifiedBytecode };
enum class ScriptReadResult : std::int32_t { Error = -1, Missing = 0, Found = 1 };
enum class Resource : std::uint32_t
{
    None, Safepoints, ModuleBytes, LoadedModules, RequireDepth, Entities, Queries, Outbound, Inbound, Names, VMBytes, Count
};
enum class FaultKind : std::uint32_t { None, Runtime, ResourceLimit, Policy, External, Script };
enum class FaultPhase : std::uint32_t { Idle, Boot, Step, Dispatch, EndStep, Reload };
struct RuntimeLimits
{
    std::uint64_t MaxExecutionSafepoints = 0;
    std::uint32_t MaxModuleBytes = 0, MaxLoadedModules = 0, MaxRequireDepth = 0, MaxEntities = 0;
    std::uint32_t MaxQueriesPerStep = 0, MaxOutboundMessagesPerStep = 0, MaxInboundMessagesPerStep = 0;
    std::uint32_t MaxInternedNames = 0;
};
struct ResourceUsage
{
    std::uint64_t Current = 0, Peak = 0, Rejections = 0;
    std::uint32_t FirstFrame = 0, Reserved = 0;
};
struct RuntimeResourceStats
{
    std::array<ResourceUsage, static_cast<std::size_t>(Resource::Count)> Usage{};
    std::uint64_t ModuleDenials = 0, ScriptDenials = 0, IntentDenials = 0;
};
struct RuntimeFaultInfo
{
    std::uint64_t RuntimeId = 0, EntityId = 0, Usage = 0;
    std::uint32_t FrameIndex = 0;
    FaultKind Kind = FaultKind::None;
    FaultPhase Phase = FaultPhase::Idle;
    Resource Limit = Resource::None;
    char Module[192]{};
    char Text[384]{};
};
struct ModuleAccessContext
{
    const char* Importer;
    const char* RequestedModule;
    bool IsEntryModule;
    bool IsHotReload;
};
struct ScriptValidationContext
{
    const char* Path;
    const std::uint8_t* Data;
    std::size_t Size;
    bool IsBytecode;
    bool IsHotReload;
};
struct IntentAuthorizationContext
{
    std::uint64_t RuntimeId;
    std::uint32_t FrameIndex;
    std::uint16_t MessageId;
    Handle Subject;
    const std::uint8_t* Payload;
    std::uint32_t PayloadSize;
    bool HasAsyncToken;
};
// Borrowed contexts. Return 1 to allow, 0 to reject, or -1 on host failure.
using ModulePolicyFn = std::int32_t (*)(void*, const ModuleAccessContext&);
using ScriptValidatorFn = std::int32_t (*)(void*, const ScriptValidationContext&);
using IntentAuthorizerFn = std::int32_t (*)(void*, const IntentAuthorizationContext&);
struct RuntimePolicy
{
    RuntimeLimits Limits;
    ScriptLoadPolicy Load = ScriptLoadPolicy::Legacy;
    bool ExternalLockstep = false;
    bool RestrictModules = false, RestrictQueries = false, RestrictIntents = false;
    // Exact canonical module, or a root/directory ending with '/'. Optional importer restrictions use CheckModule.
    std::span<const char* const> Modules, Queries;
    std::span<const std::uint16_t> Intents;
    ModulePolicyFn CheckModule = nullptr;
    ScriptValidatorFn ValidateScript = nullptr;
    IntentAuthorizerFn AuthorizeIntent = nullptr;
    void* UserData = nullptr;
    // Stable project identity for externally defined static load rules.
    std::uint64_t RulesHash = 0;
};
}

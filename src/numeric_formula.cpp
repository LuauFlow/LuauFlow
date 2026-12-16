// Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
#include "luauflow/runtime.hpp"

#include "lua.h"
#include "lualib.h"
#include "luauflow_thirdparty_bridge.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>

namespace lf
{
namespace
{
constexpr std::uint32_t FormulaGeneration = 1; // Indices are never recycled within a RuntimeId.

void InstallFormulaEnvironment(lua_State* thread, void*)
{
    lua_settop(thread, 0); // Discard the trampoline's context argument.
    lua_getglobal(thread, "math");
    lua_newtable(thread);
    lua_newtable(thread);
    for (const char* name : LuauFlowNumericMathFunctions)
    {
        lua_getfield(thread, 1, name);
        lua_setfield(thread, 3, name);
    }
    lua_setreadonly(thread, 3, true);
    lua_setfield(thread, 2, "math");
    lua_setsafeenv(thread, 2, false);
    lua_setreadonly(thread, 2, true);
    lua_replace(thread, LUA_GLOBALSINDEX);
    lua_pop(thread, 1);
}

struct FormulaLoad
{
    const char* Name;
    const char* Bytes;
    std::size_t Size;
    std::uint32_t Arity;
    int Reference = LUA_NOREF;
};

void LoadFormula(lua_State* thread, void* context)
{
    auto& formula = *static_cast<FormulaLoad*>(context);
    lua_settop(thread, 0);
    const int status = luau_load(thread, formula.Name, formula.Bytes, formula.Size, 0);
    if (status != LUA_OK)
        lua_error(thread);
    lua_call(thread, 0, LUA_MULTRET);
    lua_Debug info{};
    if (lua_gettop(thread) != 1 || !lua_getinfo(thread, -1, "au", &info) ||
        info.isvararg || info.nupvals != 0 || info.nparams != formula.Arity)
        luaL_error(thread, "Numeric formula module must return one Luau function of the registered arity");
    formula.Reference = lua_ref(thread, -1);
    lua_pop(thread, 1);
}

struct FormulaEvaluation
{
    const double* Inputs;
    int Count;
    int Reference;
    double Value = 0;
    NumericEvalStatus Status = NumericEvalStatus::InvalidReturn;
};

void CallFormula(lua_State* thread, void* context)
{
    auto& call = *static_cast<FormulaEvaluation*>(context);
    lua_settop(thread, 0);
    if (!lua_checkstack(thread, call.Count + 1))
    {
        call.Status = NumericEvalStatus::OutOfMemory;
        return;
    }
    lua_getref(thread, call.Reference);
    for (int i = 0; i < call.Count; ++i)
        lua_pushnumber(thread, call.Inputs[i]);
    lua_call(thread, call.Count, LUA_MULTRET);
    if (lua_gettop(thread) != 1 || lua_type(thread, 1) != LUA_TNUMBER)
        return;
    const double value = lua_tonumber(thread, 1);
    if (std::isfinite(value))
    {
        call.Value = value;
        call.Status = NumericEvalStatus::Ok;
    }
}
}

bool Runtime::IsNumericFormula(std::string_view canonical) const
{
    return std::any_of(m_NumericFormulaModules.begin(), m_NumericFormulaModules.end(),
        [canonical](const NumericFormulaModule& module) { return module.Path == canonical; });
}

NumericEvalStatus Runtime::RegisterNumericFormula(std::string_view virtualPath, std::uint32_t arity,
    NumericFormulaHandle& outHandle, std::uint32_t safepointBudget)
{
    outHandle = {};
    if (!CanRegister())
        return NumericEvalStatus::InvalidState;
    auto path = NormalizeModule(virtualPath, {});
    if (path.empty() || arity > MaxNumericFormulaArity || m_NumericFormulas.size() >= UINT32_MAX)
        return NumericEvalStatus::InvalidArgument;

    const auto module = std::find_if(m_NumericFormulaModules.begin(), m_NumericFormulaModules.end(),
        [&path](const NumericFormulaModule& entry) { return entry.Path == path; });
    const auto moduleIndex = static_cast<std::uint32_t>(module - m_NumericFormulaModules.begin());
    if (module == m_NumericFormulaModules.end())
        m_NumericFormulaModules.push_back({std::move(path), arity, LUA_NOREF});
    else if (module->Arity != arity)
        return NumericEvalStatus::InvalidArgument;

    const auto binding = std::find_if(m_NumericFormulas.begin(), m_NumericFormulas.end(),
        [moduleIndex, safepointBudget](const NumericFormula& entry) {
            return entry.ModuleIndex == moduleIndex && entry.Budget == safepointBudget;
        });
    const auto index = static_cast<std::uint32_t>(binding - m_NumericFormulas.begin());
    if (binding == m_NumericFormulas.end())
        m_NumericFormulas.push_back({moduleIndex, safepointBudget});
    if (!m_PendingNumericRuntimeId)
        m_PendingNumericRuntimeId = AllocateRuntimeId();
    outHandle = {m_PendingNumericRuntimeId, index, FormulaGeneration};
    return NumericEvalStatus::Ok;
}

bool Runtime::BootNumericFormulas()
{
    if (ProtectedCall(m_Lua, [](lua_State* root, void* context) {
        auto& runtime = *static_cast<Runtime*>(context);
        runtime.m_FormulaThread = lua_newthread(root);
        lua_ref(root, -1); // Pin for the lifetime of this VM.
        lua_pop(root, 1);
    }, this) != LUA_OK ||
        ProtectedCall(m_FormulaThread, InstallFormulaEnvironment, nullptr) != LUA_OK)
        return false;

    det::VerifiedBytecodeManifest manifest;
    bool manifestLoaded = false;
    for (auto& formula : m_NumericFormulaModules)
    {
        std::uint8_t* raw = nullptr;
        std::size_t size = 0;
        if (!Account(Resource::LoadedModules, Usage(Resource::LoadedModules).Current + 1, m_Policy.Limits.MaxLoadedModules) ||
            !PermitModule(formula.Path, {}))
            return false;
        const bool prefer = m_Config.BytecodeOnly || m_Policy.Load == ScriptLoadPolicy::PreferVerifiedBytecode;
        bool bytecode = prefer;
        auto path = formula.Path + (prefer ? ".luauc" : ".luau");
        auto read = prefer ? ReadScriptFile(path, bytecode, raw, size) :
            ReadScriptFile(path, bytecode, raw, size, m_Config.MaxNumericFormulaSourceBytes);
        if (read == FileStatus::Missing && !m_Config.BytecodeOnly && m_Policy.Load != ScriptLoadPolicy::SourceOnly)
        {
            bytecode = !prefer;
            path = formula.Path + (bytecode ? ".luauc" : ".luau");
            read = bytecode ? ReadScriptFile(path, bytecode, raw, size) :
                ReadScriptFile(path, bytecode, raw, size, m_Config.MaxNumericFormulaSourceBytes);
        }
        const std::unique_ptr<std::uint8_t, decltype(&std::free)> bytes(raw, std::free);
        if (read != FileStatus::Found || bytecode != path.ends_with(".luauc") || !PermitScript(path, raw, size, bytecode))
        {
            Log(LogLevel::Error, (path + ": cannot read numeric formula or source exceeds configured size").c_str());
            return false;
        }

        char* compiled = nullptr;
        int status = LUAUFLOW_THIRDPARTY_OK;
        if (bytecode)
        {
            std::string error;
            if (!manifestLoaded)
            {
                bool manifestIsBytecode = false;
                std::uint8_t* text = nullptr;
                std::size_t length = 0;
                const auto manifestStatus = ReadScriptFile("@luauflow-gen/numeric_verified.manifest",
                    manifestIsBytecode, text, length);
                manifestLoaded = manifestStatus == FileStatus::Found && !manifestIsBytecode &&
                    manifest.Parse({reinterpret_cast<const char*>(text), length}, error);
                std::free(text);
            }
            if (!manifestLoaded || !manifest.Verify(path, {raw, size}, error))
            {
                Log(LogLevel::Error, (path + ": numeric_verified.manifest verification failed " + error).c_str());
                return false;
            }
        }
        else
        {
            status = luauflow_compile_numeric_formula_safe(reinterpret_cast<const char*>(raw), size, &compiled, &size);
        }
        const std::unique_ptr<char, decltype(&luauflow_free_buffer)> code(compiled, luauflow_free_buffer);
        if (status != LUAUFLOW_THIRDPARTY_OK)
        {
            Log(LogLevel::Error, (path + (compiled ? std::string(compiled, size) : ": numeric formula compilation failed")).c_str());
            return false;
        }

        FormulaLoad load{path.c_str(), bytecode ? reinterpret_cast<const char*>(raw) : compiled, size, formula.Arity};
        // Apply the same independent budget to module initialization.
        m_InNumericEval = true;
        m_NumericSafepointsRemaining = m_Config.NumericFormulaSafepointBudget;
        m_NumericBudgetExceeded = false;
        const auto rejected = Usage(Resource::VMBytes).Rejections;
        const int loadStatus = ProtectedCall(m_FormulaThread, LoadFormula, &load);
        if (loadStatus != LUA_OK && rejected != Usage(Resource::VMBytes).Rejections)
            RecordVmLimit();
        m_InNumericEval = false;
        if (loadStatus != LUA_OK)
            return false;
        formula.Reference = load.Reference;
    }
    return true;
}

NumericEvalStatus Runtime::EvaluateNumeric(NumericFormulaHandle handle, std::span<const double> inputs,
    double& outResult)
{
    if (!IsOwner())
        return NumericEvalStatus::InvalidState;
    if (m_InNumericEval)
        return NumericEvalStatus::Busy;
    if (!m_Config.EnableNumericEval || m_Config.DeterministicExecution)
        return NumericEvalStatus::Disabled;
    if (m_State != RuntimeState::Running)
        return NumericEvalStatus::InvalidState;
    if ((m_Phase != FramePhase::Idle && m_Phase != FramePhase::Dispatching) || m_Reload)
        return NumericEvalStatus::Busy;
    if (!handle.IsValid() || handle.RuntimeId != m_RuntimeId || handle.Generation != FormulaGeneration ||
        handle.FormulaIndex >= m_NumericFormulas.size())
        return NumericEvalStatus::InvalidHandle;
    const auto& formula = m_NumericFormulas[handle.FormulaIndex];
    const auto& module = m_NumericFormulaModules[formula.ModuleIndex];
    if (inputs.size() != module.Arity ||
        !std::all_of(inputs.begin(), inputs.end(), [](double input) { return std::isfinite(input); }))
        return NumericEvalStatus::InvalidArgument;

    FormulaEvaluation call{inputs.data(), static_cast<int>(inputs.size()), module.Reference};
    m_NumericBudgetExceeded = false;
    m_NumericSafepointsRemaining = formula.Budget ? formula.Budget : m_Config.NumericFormulaSafepointBudget;
    m_InNumericEval = true;
    const int status = ProtectedCall(m_FormulaThread, CallFormula, &call, nullptr, false);
    m_InNumericEval = false;
    if (status == LUA_ERRMEM)
        return NumericEvalStatus::OutOfMemory;
    if (m_NumericBudgetExceeded)
        return NumericEvalStatus::BudgetExceeded;
    if (status != LUA_OK)
        return NumericEvalStatus::ScriptError;
    if (call.Status == NumericEvalStatus::Ok)
        outResult = call.Value;
    return call.Status;
}
}

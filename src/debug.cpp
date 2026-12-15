// Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
#include "luauflow/runtime.hpp"

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4530) // Upstream declares an unrelated inline statistics merge.
#endif
#include "Luau/CodeGen.h"
#ifdef _MSC_VER
#pragma warning(pop)
#endif
#include "lua.h"
#include "lualib.h"

#include <algorithm>
#include <charconv>
#include <cstring>

namespace lf
{
namespace
{
enum class Comparison { Truthy, Falsy, Equal, NotEqual, Less, LessEqual, Greater, GreaterEqual };
enum class Literal { Nil, Boolean, Number, String };

struct Condition
{
    std::string_view Path;
    Comparison Op = Comparison::Truthy;
    Literal Type = Literal::Nil;
    double Number = 0;
    bool Boolean = false;
    std::string_view Text;
};

std::string_view Trim(std::string_view text)
{
    const auto first = text.find_first_not_of(" \t");
    return first == text.npos ? std::string_view{} : text.substr(first, text.find_last_not_of(" \t") - first + 1);
}

bool IsIdentifierStart(char c)
{
    return c == '_' || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

bool ParseCondition(std::string_view text, Condition& parsed)
{
    text = Trim(text);
    if (text.empty())
        return true;
    if (text.starts_with("not ") || text.starts_with("not\t"))
    {
        parsed.Op = Comparison::Falsy;
        text = Trim(text.substr(4));
    }
    std::size_t offset = 0;
    do
    {
        if (offset != 0)
            ++offset; // dot
        if (offset == text.size() || !IsIdentifierStart(text[offset]))
            return false;
        while (++offset < text.size())
        {
            const char c = text[offset];
            if (!IsIdentifierStart(c) && (c < '0' || c > '9'))
                break;
        }
    } while (offset < text.size() && text[offset] == '.');
    parsed.Path = text.substr(0, offset);
    text = Trim(text.substr(offset));
    if (text.empty())
        return true;
    if (parsed.Op == Comparison::Falsy)
        return false;

    struct Operator { std::string_view Token; Comparison Value; };
    constexpr Operator operators[] = {{"==", Comparison::Equal}, {"~=", Comparison::NotEqual},
        {"<=", Comparison::LessEqual}, {">=", Comparison::GreaterEqual},
        {"<", Comparison::Less}, {">", Comparison::Greater}};
    const auto op = std::find_if(std::begin(operators), std::end(operators),
        [text](Operator candidate) { return text.starts_with(candidate.Token); });
    if (op == std::end(operators))
        return false;
    parsed.Op = op->Value;
    text = Trim(text.substr(op->Token.size()));
    if (text.empty())
        return false;
    if (text == "nil")
        parsed.Type = Literal::Nil;
    else if (text == "true" || text == "false")
    {
        parsed.Type = Literal::Boolean;
        parsed.Boolean = text == "true";
    }
    else if (text.size() >= 2 && (text.front() == '"' || text.front() == '\'') && text.back() == text.front())
    {
        parsed.Type = Literal::String;
        parsed.Text = text.substr(1, text.size() - 2);
        if (parsed.Text.find_first_of("\\\r\n") != text.npos || parsed.Text.find(text.front()) != text.npos)
            return false;
    }
    else
    {
        parsed.Type = Literal::Number;
        const auto result = std::from_chars(text.data(), text.data() + text.size(), parsed.Number);
        if (result.ec != std::errc{} || result.ptr != text.data() + text.size())
            return false;
    }
    return parsed.Type == Literal::Number || parsed.Type == Literal::String ||
        parsed.Op == Comparison::Equal || parsed.Op == Comparison::NotEqual;
}

bool PushNamedValue(lua_State* state, std::string_view name)
{
    for (int index = 1; const char* local = lua_getlocal(state, 0, index); ++index)
    {
        if (name == local)
            return true;
        lua_pop(state, 1);
    }
    lua_Debug frame{};
    if (!lua_getinfo(state, 0, "f", &frame))
        return false;
    for (int index = 1; const char* upvalue = lua_getupvalue(state, -1, index); ++index)
    {
        if (name == upvalue)
        {
            lua_remove(state, -2);
            return true;
        }
        lua_pop(state, 1);
    }
    lua_pop(state, 1);
    return false;
}

template<class Value>
bool Compare(Value lhs, Value rhs, Comparison op)
{
    switch (op)
    {
    case Comparison::Equal: return lhs == rhs;
    case Comparison::NotEqual: return lhs != rhs;
    case Comparison::Less: return lhs < rhs;
    case Comparison::LessEqual: return lhs <= rhs;
    case Comparison::Greater: return lhs > rhs;
    case Comparison::GreaterEqual: return lhs >= rhs;
    default: return false;
    }
}

bool EvaluateCondition(lua_State* state, const std::string& text)
{
    Condition parsed;
    if (!ParseCondition(text, parsed))
        return false;
    if (parsed.Path.empty())
        return true;
    if (!lua_checkstack(state, 3))
        return false;
    const int top = lua_gettop(state);
    auto dot = parsed.Path.find('.');
    if (!PushNamedValue(state, parsed.Path.substr(0, dot)))
        return false;
    while (dot != parsed.Path.npos)
    {
        if (!lua_istable(state, -1))
        {
            lua_settop(state, top);
            return false;
        }
        parsed.Path.remove_prefix(dot + 1);
        dot = parsed.Path.find('.');
        const auto key = parsed.Path.substr(0, dot);
        lua_pushlstring(state, key.data(), key.size());
        lua_rawget(state, -2);
        lua_remove(state, -2);
    }

    const int type = lua_type(state, -1);
    bool matches = parsed.Op == Comparison::NotEqual;
    if (parsed.Op == Comparison::Truthy || parsed.Op == Comparison::Falsy)
        matches = (lua_toboolean(state, -1) != 0) == (parsed.Op == Comparison::Truthy);
    else if (parsed.Type == Literal::Nil)
        matches = (type == LUA_TNIL) == (parsed.Op == Comparison::Equal);
    else if (parsed.Type == Literal::Boolean && type == LUA_TBOOLEAN)
        matches = Compare(lua_toboolean(state, -1) != 0, parsed.Boolean, parsed.Op);
    else if (parsed.Type == Literal::Number && type == LUA_TNUMBER)
        matches = Compare(lua_tonumber(state, -1), parsed.Number, parsed.Op);
    else if (parsed.Type == Literal::String && type == LUA_TSTRING)
    {
        std::size_t length = 0;
        const char* value = lua_tolstring(state, -1, &length);
        matches = Compare(std::string_view(value, length), parsed.Text, parsed.Op);
    }
    lua_settop(state, top);
    return matches;
}

std::string NumberText(double number)
{
    char text[32];
    const auto result = std::to_chars(text, text + sizeof(text), number);
    return result.ec == std::errc{} ? std::string(text, result.ptr) : std::string("<number>");
}
}

bool Runtime::SetDebuggerAttached(bool attached)
{
    if (!IsOwner() || m_InNumericEval || !m_Lua || !m_Config.EnableDebugger || m_Config.DeterministicExecution ||
        (m_Phase != FramePhase::Idle && m_State != RuntimeState::DebugPaused))
        return false;
    if (m_DebuggerAttached == attached)
        return true;

    if (!attached)
    {
        for (auto& [path, module] : m_Modules)
        {
            if (module.DebugClosure <= LUA_REFNIL || module.DebugLines.empty())
                continue;
            struct Clear { Runtime& Owner; Module& Script; } clear{*this, module};
            ProtectedCall(m_Lua, [](lua_State* state, void* context) {
                auto& call = *static_cast<Clear*>(context);
                lua_getref(state, call.Script.DebugClosure);
                call.Owner.ApplyDebugBreakpoints(state, call.Script, -1, false);
            }, &clear);
        }
        m_DebugBreakpoints.clear();
        m_DebugStepArmed = m_DebugPauseRequested = m_DebugSkipBreakpoint = false;
        ClearDebugValues();
    }
    auto* callbacks = lua_callbacks(m_Lua);
    callbacks->debugbreak = attached ? DebugBreakHook : nullptr;
    callbacks->debugstep = attached ? DebugStepHook : nullptr;
    callbacks->debuginterrupt = attached ? DebugInterruptHook : nullptr;
    if (m_Codegen)
        Luau::CodeGen::setNativeExecutionEnabled(m_Lua, !attached); // Only switches the VM entry callback.
    lua_singlestep(m_StepThread, 0);
    m_DebuggerAttached = attached;
    return true;
}

bool Runtime::SetDebugBreakpoints(std::string_view source, std::span<DebugBreakpoint> breakpoints)
{
    if (!IsOwner() || m_InNumericEval || !m_DebuggerAttached ||
        (m_Phase != FramePhase::Idle && m_State != RuntimeState::DebugPaused))
        return false;
    std::string path(source);
    std::ranges::replace(path, '\\', '/');
    path = NormalizeModule(path, {});
    if (path.empty())
        return false;

    auto& requests = m_DebugBreakpoints[path];
    requests.clear();
    for (auto& breakpoint : breakpoints)
    {
        Condition condition;
        breakpoint.ResolvedLine = 0;
        breakpoint.Accepted = breakpoint.Line > 0 && breakpoint.Line < INT32_MAX &&
            breakpoint.Condition.size() <= 512 && ParseCondition(breakpoint.Condition, condition);
        if (breakpoint.Accepted)
            requests.push_back(breakpoint);
    }
    if (const auto module = m_Modules.find(path); module != m_Modules.end() && module->second.DebugClosure > LUA_REFNIL)
    {
        struct Install { Runtime& Owner; Module& Script; } install{*this, module->second};
        if (ProtectedCall(m_Lua, [](lua_State* state, void* context) {
            auto& call = *static_cast<Install*>(context);
            lua_getref(state, call.Script.DebugClosure);
            call.Owner.ApplyDebugBreakpoints(state, call.Script, -1, false);
            call.Owner.ApplyDebugBreakpoints(state, call.Script, -1, true);
        }, &install) != LUA_OK)
            return false;
    }
    std::size_t i = 0;
    for (auto& breakpoint : breakpoints)
        if (breakpoint.Accepted)
            breakpoint.ResolvedLine = requests[i++].ResolvedLine;
    if (requests.empty())
        m_DebugBreakpoints.erase(path);
    return true;
}

void Runtime::ApplyDebugBreakpoints(lua_State* state, Module& module, int closureIndex, bool enabled)
{
    if (!enabled)
    {
        for (int line : module.DebugLines)
            lua_breakpoint(state, closureIndex, line, 0);
        module.DebugLines.clear();
        return;
    }
    if (const auto entry = m_DebugBreakpoints.find(module.Path); entry != m_DebugBreakpoints.end())
        for (auto& breakpoint : entry->second)
        {
            const int line = lua_breakpoint(state, closureIndex, breakpoint.Line, 1);
            breakpoint.ResolvedLine = line > 0 ? line : 0;
            if (line > 0)
                module.DebugLines.push_back(line);
        }
}

void Runtime::ReleaseModuleReferences(Module& module)
{
    if (module.Reference > LUA_REFNIL)
        module.Reference = lua_unref(m_Lua, module.Reference);
    if (module.DebugClosure > LUA_REFNIL)
        module.DebugClosure = lua_unref(m_Lua, module.DebugClosure);
}

Runtime::DebugPosition Runtime::ReadDebugPosition(lua_State* state, int level)
{
    lua_Debug info{};
    lua_getinfo(state, level, "lp", &info);
    return {state, lua_stackdepth(state) - level, info.protoid, info.currentline};
}

void Runtime::DebugBreakHook(lua_State* state, lua_Debug*)
{
    auto& runtime = FromVm(state);
    if (runtime.m_Phase != FramePhase::Preparing || runtime.m_ExecutingModule || !lua_isyieldable(state))
        return;
    lua_Debug info{};
    if (!lua_getinfo(state, 0, "slp", &info) || !info.source)
        return;
    if (runtime.m_DebugSkipBreakpoint && runtime.m_DebugOrigin.Thread == state &&
        runtime.m_DebugOrigin.Proto == info.protoid && runtime.m_DebugOrigin.Line == info.currentline)
    {
        runtime.m_DebugSkipBreakpoint = false;
        return;
    }
    const auto found = runtime.m_DebugBreakpoints.find(std::string_view(info.source));
    if (found == runtime.m_DebugBreakpoints.end())
        return;
    for (const auto& breakpoint : found->second)
        if (breakpoint.ResolvedLine == info.currentline && EvaluateCondition(state, breakpoint.Condition))
        {
            runtime.m_DebugStopReason = DebugStopReason::Breakpoint;
            runtime.m_DebugLocation = {state, lua_stackdepth(state), info.protoid, info.currentline};
            lua_break(state);
            return;
        }
}

void Runtime::DebugStepHook(lua_State* state, lua_Debug*)
{
    auto& runtime = FromVm(state);
    if (runtime.m_Phase != FramePhase::Preparing || runtime.m_ExecutingModule || !lua_isyieldable(state))
        return;
    const auto position = ReadDebugPosition(state);
    if (position.Line <= 0)
        return;
    if (runtime.m_DebugPauseRequested)
        runtime.m_DebugStopReason = DebugStopReason::Pause;
    else if (runtime.m_DebugStepArmed)
    {
        const auto& origin = runtime.m_DebugOrigin;
        // A yield with no source information has no line to skip on resume.
        if (origin.Depth != 0)
        {
            const bool sameThread = position.Thread == origin.Thread;
            const auto stack = runtime.m_PausedThreads.Active();
            const auto current = std::ranges::find(stack, position.Thread, &DebugThread::State);
            const auto previous = std::ranges::find(stack, origin.Thread, &DebugThread::State);
            const bool shallower = sameThread ? position.Depth < origin.Depth : current != stack.end() && current < previous;
            const bool sameLine = sameThread && position.Depth == origin.Depth && position.Proto == origin.Proto &&
                position.Line == origin.Line;
            if (sameLine || (runtime.m_DebugMode == DebugResumeMode::StepOut && !shallower) ||
                (runtime.m_DebugMode == DebugResumeMode::StepOver && !shallower &&
                    (!sameThread || position.Depth > origin.Depth)))
                return;
        }
        runtime.m_DebugStopReason = DebugStopReason::Step;
    }
    else
        return;
    runtime.m_DebugLocation = position;
    lua_break(state);
}

void Runtime::DebugInterruptHook(lua_State* state, lua_Debug* info)
{
    auto& stack = FromVm(state).m_PausedThreads;
    if (stack.InterruptCount < stack.Interrupted.size())
        stack.Interrupted[stack.InterruptCount++] = static_cast<lua_State*>(info->userdata);
    else
        stack.Overflowed = true;
}

int Runtime::ResumeDebugThreads(int argumentCount)
{
    auto& stack = m_PausedThreads;
    for (;;)
    {
        auto* thread = stack.Count == 0 ? m_StepThread : stack.Active().back().State;
        lua_singlestep(thread, m_DebuggerAttached && (m_DebugStepArmed || m_DebugPauseRequested));
        stack.InterruptCount = 0;
        const int result = lua_resume(thread, nullptr, argumentCount);
        if (m_State == RuntimeState::Faulted)
            return result;
        if (stack.Overflowed || std::max<std::size_t>(stack.Count, 1) + stack.InterruptCount > stack.MaxThreads)
        {
            Fault("Paused Luau thread stack exceeded the debugger nesting limit");
            return result;
        }
        if (result == LUA_BREAK)
        {
            if (stack.Count == 0)
                stack.Threads[stack.Count++] = {thread};
            // The VM reports children in the order they unwind out of coroutine.resume.
            while (stack.InterruptCount != 0)
                stack.Threads[stack.Count++] = {stack.Interrupted[--stack.InterruptCount]};
            if (ProtectedCall(m_Lua, [](lua_State* state, void* context) {
                for (auto& paused : static_cast<Runtime*>(context)->m_PausedThreads.Active())
                    if (paused.Reference <= LUA_REFNIL)
                    {
                        if (!lua_checkstack(paused.State, 1))
                            luaL_error(state, "Could not reserve stack space for paused Luau thread");
                        lua_pushthread(paused.State);
                        lua_xmove(paused.State, state, 1);
                        paused.Reference = lua_ref(state, -1);
                        lua_pop(state, 1);
                    }
            }, this) != LUA_OK)
                Fault("Could not retain paused Luau threads");
            m_DebugPauseRequested = false;
            m_DebugStepArmed = false;
            return result;
        }
        if (stack.Count != 0)
        {
            if (m_DebugOrigin.Thread == thread)
                m_DebugOrigin.Thread = nullptr;
            ReleaseDebugThread(stack.Threads[--stack.Count]);
        }
        if (thread == m_StepThread)
            return result;
        // Resume the parent's C continuation, which consumes the child's yield or error.
        argumentCount = 0;
    }
}

bool Runtime::RequestDebugPause()
{
    if (!IsOwner() || m_InNumericEval || !m_DebuggerAttached ||
        m_State != RuntimeState::Running || m_Phase != FramePhase::Idle)
        return false;
    m_DebugPauseRequested = true;
    return true;
}

StepResult Runtime::ResumeDebugStep(DebugResumeMode mode)
{
    if (!IsOwner())
        return {StepStatus::InvalidState};
    if (m_State == RuntimeState::Faulted)
        return {StepStatus::Faulted};
    if (m_State != RuntimeState::DebugPaused || m_Phase != FramePhase::Preparing ||
        (mode != DebugResumeMode::Continue && !m_DebuggerAttached))
        return {StepStatus::InvalidState};
    if (s_ActiveStep || s_CallbackDepth)
        return {StepStatus::Busy};
    s_ActiveStep = this;
    ClearDebugValues();
    const auto stack = m_PausedThreads.Active();
    auto* thread = stack.empty() ? m_StepThread : stack.back().State;
    m_DebugOrigin = m_DebugLocation.Thread == thread ? m_DebugLocation : ReadDebugPosition(thread);
    m_DebugLocation = {};
    m_DebugSkipBreakpoint = m_DebuggerAttached && m_DebugStopReason == DebugStopReason::Breakpoint;
    m_DebugMode = mode;
    m_DebugStepArmed = m_DebuggerAttached && mode != DebugResumeMode::Continue;
    m_State = RuntimeState::Running;
    return ResumeFrame(0);
}

DebugStopReason Runtime::GetDebugStopReason() const { return m_DebugStopReason; }

void Runtime::GetDebugStack(DebugStackVisitor visit, void* userData) const
{
    if (!IsOwner() || m_State != RuntimeState::DebugPaused || !visit)
        return;
    int id = 0;
    const auto stack = m_PausedThreads.Active();
    for (auto thread = stack.rbegin(); thread != stack.rend(); ++thread)
        for (int level = 0; level < lua_stackdepth(thread->State); ++level)
        {
            lua_Debug info{};
            ++id;
            if (lua_getinfo(thread->State, level, "sln", &info))
            {
                // Outside the hook Luau has restored savedpc to the instruction about to run.
                const int line = level == 0 && thread->State == m_DebugLocation.Thread ? m_DebugLocation.Line :
                    info.currentline;
                const CallbackScope callback;
                if (line > 0)
                    visit(userData, {id, info.source ? info.source : "", info.name ? info.name : "<anonymous>", line});
            }
        }
}

bool Runtime::FindDebugFrame(int frameId, lua_State*& thread, int& level) const
{
    if (frameId <= 0)
        return false;
    const auto stack = m_PausedThreads.Active();
    for (auto entry = stack.rbegin(); entry != stack.rend(); ++entry)
    {
        const int depth = lua_stackdepth(entry->State);
        if (frameId <= depth)
        {
            thread = entry->State;
            level = frameId - 1;
            return true;
        }
        frameId -= depth;
    }
    return false;
}

struct Runtime::DebugVariable
{
    std::string Name;
    std::string Value;
    std::string Type;
    int TableId = 0;
};

void Runtime::ReadDebugValue(lua_State* target, lua_State* source, std::string_view name, std::vector<DebugVariable>& out)
{
    auto& variable = out.emplace_back();
    variable.Name = name;
    const int type = lua_type(source, -1);
    variable.Type = lua_typename(source, type);
    variable.Value = variable.Type;
    switch (type)
    {
    case LUA_TBOOLEAN:
        variable.Value = lua_toboolean(source, -1) ? "true" : "false";
        break;
    case LUA_TNUMBER:
        variable.Value = NumberText(lua_tonumber(source, -1));
        break;
    case LUA_TSTRING:
    {
        std::size_t length = 0;
        const char* value = lua_tolstring(source, -1, &length);
        variable.Value.assign(value, std::min<std::size_t>(length, 1024));
        break;
    }
    case LUA_TTABLE:
        if (m_DebugValueRefs.size() < 4096)
        {
            lua_xpush(source, target, -1);
            m_DebugValueRefs.push_back(lua_ref(target, -1));
            lua_pop(target, 1);
            variable.TableId = static_cast<int>(m_DebugValueRefs.size());
        }
        break;
    }
}

bool Runtime::GetDebugVariables(int frameId, DebugScope scope, DebugVariableVisitor visit, void* userData)
{
    lua_State* thread = nullptr;
    int level = 0;
    if (!IsOwner() || m_State != RuntimeState::DebugPaused || !visit || !FindDebugFrame(frameId, thread, level) ||
        !lua_checkstack(thread, 2))
        return false;
    const int top = lua_gettop(thread);
    const auto previousRefs = m_DebugValueRefs.size();
    std::vector<DebugVariable> variables;
    struct Read { Runtime& Owner; lua_State* Thread; int Level; DebugScope Scope; std::vector<DebugVariable>& Out; };
    Read read{*this, thread, level, scope, variables};
    const int status = ProtectedCall(m_Lua, [](lua_State* state, void* context) {
        auto& call = *static_cast<Read*>(context);
        lua_Debug frame{};
        if (call.Scope == DebugScope::Upvalues && !lua_getinfo(call.Thread, call.Level, "f", &frame))
            return;
        for (int index = 1; index <= 256; ++index)
        {
            const char* name = call.Scope == DebugScope::Locals ? lua_getlocal(call.Thread, call.Level, index) :
                lua_getupvalue(call.Thread, -1, index);
            if (!name)
                break;
            call.Owner.ReadDebugValue(state, call.Thread, name, call.Out);
            lua_pop(call.Thread, 1);
        }
    }, &read);
    lua_settop(thread, top);
    return PublishDebugVariables(status, previousRefs, variables, visit, userData);
}

bool Runtime::GetDebugTable(int tableId, DebugVariableVisitor visit, void* userData)
{
    if (!IsOwner() || m_State != RuntimeState::DebugPaused || !visit || tableId <= 0 ||
        static_cast<std::size_t>(tableId) > m_DebugValueRefs.size())
        return false;
    const auto previousRefs = m_DebugValueRefs.size();
    std::vector<DebugVariable> variables;
    struct Read { Runtime& Owner; int Reference; std::vector<DebugVariable>& Out; };
    Read read{*this, m_DebugValueRefs[tableId - 1], variables};
    const int status = ProtectedCall(m_Lua, [](lua_State* state, void* context) {
        auto& call = *static_cast<Read*>(context);
        lua_getref(state, call.Reference);
        const int table = lua_gettop(state);
        lua_pushnil(state);
        while (call.Out.size() < 256 && lua_next(state, table))
        {
            const int keyType = lua_type(state, -2);
            if (keyType == LUA_TSTRING)
            {
                std::size_t length = 0;
                const char* key = lua_tolstring(state, -2, &length);
                call.Owner.ReadDebugValue(state, state, {key, length}, call.Out);
            }
            else if (keyType == LUA_TNUMBER)
            {
                call.Owner.ReadDebugValue(state, state, "", call.Out);
                call.Out.back().Name = NumberText(lua_tonumber(state, -2));
            }
            lua_pop(state, 1);
        }
    }, &read);
    return PublishDebugVariables(status, previousRefs, variables, visit, userData);
}

bool Runtime::PublishDebugVariables(int status, std::size_t previousRefs, const std::vector<DebugVariable>& variables,
    DebugVariableVisitor visit, void* userData)
{
    if (status != LUA_OK)
    {
        ClearDebugValues(previousRefs);
        return false;
    }
    const CallbackScope callback;
    for (const auto& variable : variables)
        visit(userData, {variable.Name, variable.Value, variable.Type, variable.TableId});
    return true;
}

void Runtime::ClearDebugValues(std::size_t keep)
{
    while (m_DebugValueRefs.size() > keep)
    {
        lua_unref(m_Lua, m_DebugValueRefs.back());
        m_DebugValueRefs.pop_back();
    }
}

void Runtime::ReleaseDebugThread(DebugThread& thread)
{
    if (thread.Reference > LUA_REFNIL)
        lua_unref(m_Lua, thread.Reference);
    thread = {};
}

void Runtime::ClearDebugPause()
{
    ClearDebugValues();
    for (auto& thread : m_PausedThreads.Active())
        ReleaseDebugThread(thread);
    m_PausedThreads.Count = m_PausedThreads.InterruptCount = 0;
    m_PausedThreads.Overflowed = false;
    m_DebugPauseRequested = m_DebugStepArmed = m_DebugSkipBreakpoint = false;
    m_DebugOrigin = {};
    m_DebugLocation = {};
}

void Runtime::CloseDebugger()
{
    ClearDebugPause();
    m_DebugBreakpoints.clear();
    m_DebuggerAttached = false;
    m_DebugStopReason = DebugStopReason::Pause;
}
}

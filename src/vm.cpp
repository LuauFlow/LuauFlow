// Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
#include "luauflow/runtime.hpp"

#include "lua.h"
#include "lualib.h"
#include "luauflow_thirdparty_bridge.h"

#include <algorithm>
#include <cmath>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <limits>
#include <bit>
#include <new>

namespace lf
{
namespace
{
bool OwnsLiveFrameworkState(std::string_view path);
constexpr int BatchTag = LUA_LUTAG_LIMIT - 1;
constexpr unsigned DriverVersion = 704;

bool ReadUInt(lua_State* state, int index, double limit, double& value)
{
    if (lua_type(state, index) != LUA_TNUMBER)
        return false;
    value = lua_tonumber(state, index);
    return value >= 0 && value <= limit && std::floor(value) == value;
}

std::uint64_t ReadEntityId(lua_State* state, int index)
{
    if (lua_type(state, index) == LUA_TLIGHTUSERDATA)
        return Handle{reinterpret_cast<std::uintptr_t>(lua_tolightuserdatatagged(state, index, 0))}.GetEntityId();
    double id = 0;
    return ReadUInt(state, index, static_cast<double>(Handle::EntityIdMask), id)
        ? static_cast<std::uint64_t>(id) : 0;
}

const char* ErrorText(lua_State* state)
{
    return lua_gettop(state) > 0 && lua_type(state, -1) == LUA_TSTRING ?
        lua_tostring(state, -1) : "Luau operation failed";
}

constexpr char ModuleMemoryLimit[] = "LuauFlow VM memory limit exceeded loading a module";

// Only the predicate escapes the VM. Never expose table traversal order.
// Reader scratch can be modified by ordinary handlers. Discard inflated storage
// before clearing it a second time. rawiter visits the array and hash part without
// running user metamethods. The caller supplies the number of generated fields.
int ResetFlatPayload(lua_State* state)
{
    luaL_checktype(state, 1, LUA_TTABLE);
    const int fields = luaL_checkinteger(state, 2);
    if (fields < 0 || fields > 65535)
        luaL_error(state, "Invalid payload field count");
    const int limit = (std::max)(64, fields * 4);
    if (lua_getreadonly(state, 1) || lua_getmetatable(state, 1) ||
        lua_objlen(state, 1) > limit || lua_rawiter(state, 1, limit) >= 0)
        lua_createtable(state, 0, fields);
    else
    {
        lua_cleartable(state, 1);
        lua_pushvalue(state, 1);
    }
    return 1;
}

int IsDenseArray(lua_State* state)
{
    luaL_checktype(state, 1, LUA_TTABLE);
    const int length = lua_objlen(state, 1);
    int count = 0;
    lua_pushnil(state);
    while (lua_next(state, 1))
    {
        lua_pop(state, 1);
        const double key = lua_type(state, -1) == LUA_TNUMBER ? lua_tonumber(state, -1) : 0;
        if (key < 1 || key > length || std::trunc(key) != key)
        {
            lua_pop(state, 1);
            lua_pushboolean(state, 0);
            return 1;
        }
        ++count;
    }
    lua_pushboolean(state, count == length);
    return 1;
}

int DeterministicToString(lua_State* state)
{
    const auto type = lua_type(state, 1);
    if (type != LUA_TNIL && type != LUA_TBOOLEAN && type != LUA_TNUMBER && type != LUA_TSTRING)
        luaL_error(state, "Deterministic tostring accepts only scalar values");
    luaL_tolstring(state, 1, nullptr);
    return 1;
}

int DeterministicFormat(lua_State* state)
{
    std::size_t length = 0;
    const char* text = luaL_checklstring(state, 1, &length);
    const std::string_view format(text, length);
    const int arguments = lua_gettop(state);
    int argument = 1;
    for (auto i = format.find('%'); i != format.npos; i = format.find('%', i + 1))
    {
        ++i;
        if (i < length && format[i] == '%')
            continue;

        const auto flagStart = i;
        while (i < length && std::string_view("-+ #0").find(format[i]) != format.npos)
            ++i;
        const auto flags = format.substr(flagStart, i - flagStart);
        const auto widthStart = i;
        while (i < length && format[i] >= '0' && format[i] <= '9')
            ++i;
        const auto width = i - widthStart;
        const bool hasPrecision = i < length && format[i] == '.';
        std::size_t precision = 0;
        if (hasPrecision)
        {
            const auto precisionStart = ++i;
            while (i < length && format[i] >= '0' && format[i] <= '9')
                ++i;
            precision = i - precisionStart;
        }
        if (i == length || flags.size() > 5 || width > 2 || precision > 2)
            luaL_error(state, "invalid deterministic string.format conversion");

        const char conversion = format[i];
        std::string_view allowedFlags;
        switch (conversion)
        {
        case 's': case 'c': allowedFlags = "-"; break;
        case 'd': case 'i': allowedFlags = "-+ 0"; break;
        case 'u': allowedFlags = "-0"; break;
        case 'x': case 'X': allowedFlags = "-#0"; break;
        case 'q': break;
        default: luaL_error(state, "unsupported deterministic string.format conversion");
        }
        if (flags.find_first_not_of(allowedFlags) != format.npos || (conversion == 'c' && hasPrecision) ||
            (conversion == 'q' && (width != 0 || hasPrecision)))
            luaL_error(state, "invalid modifiers for deterministic string.format conversion");
        if (++argument > arguments)
            luaL_argerror(state, argument, "missing string.format argument");
        if (conversion == 's' || conversion == 'q')
            continue;

        // Upstream casts the number to an integer before formatting it.
        if (lua_type(state, argument) != LUA_TNUMBER)
            luaL_argerror(state, argument, "expected a number for deterministic string.format");
        const double value = lua_tonumber(state, argument);
        const double least = conversion == 'c' ? 0.0 : static_cast<double>(Fixed::MinRaw);
        const double greatest = conversion == 'c' ? 255.0 : static_cast<double>(Fixed::MaxRaw);
        if (!(value >= least && value <= greatest) || std::trunc(value) != value)
            luaL_argerror(state, argument, "expected an integer in range for deterministic string.format");
    }
    luaL_checkstack(state, 1, "string.format");
    lua_pushvalue(state, lua_upvalueindex(1));
    lua_insert(state, 1);
    lua_call(state, arguments, 1);
    return 1;
}

int DeterministicSetMetatable(lua_State* state)
{
    luaL_checktype(state, 1, LUA_TTABLE);
    const bool hasMetatable = lua_type(state, 2) == LUA_TTABLE;
    luaL_argexpected(state, hasMetatable || lua_isnil(state, 2), 2, "nil or table");
    if (luaL_getmetafield(state, 1, "__metatable"))
        luaL_error(state, "cannot change a protected metatable");
    lua_settop(state, 2);
    if (hasMetatable)
    {
        lua_pushliteral(state, "__mode");
        lua_rawget(state, 2);
        if (!lua_isnil(state, -1))
            luaL_argerror(state, 2, "__mode is forbidden in deterministic metatables");
        lua_pop(state, 1);
    }
    lua_pushvalue(state, 2);
    lua_setmetatable(state, 1);
    // The GC reads __mode during traversal, so an attached metatable must stay readonly.
    if (hasMetatable)
        lua_setreadonly(state, 2, true);
    lua_settop(state, 1);
    return 1;
}

void KeepFields(lua_State* state, int index, std::initializer_list<std::string_view> allowed)
{
    lua_pushnil(state);
    while (lua_next(state, index))
    {
        lua_pop(state, 1);
        const char* name = lua_type(state, -1) == LUA_TSTRING ? lua_tostring(state, -1) : nullptr;
        if (!name || std::find(allowed.begin(), allowed.end(), name) == allowed.end())
        {
            lua_pushvalue(state, -1);
            lua_pushnil(state);
            lua_rawset(state, index);
        }
    }
}

void KeepLibraryFields(lua_State* state, const char* library, std::initializer_list<std::string_view> allowed)
{
    lua_getglobal(state, library);
    KeepFields(state, lua_absindex(state, -1), allowed);
    lua_pop(state, 1);
}

void InstallDeterministicLibraries(lua_State* state)
{
    KeepFields(state, LUA_GLOBALSINDEX, {
        "_G", "_VERSION", "assert", "error", "getmetatable", "ipairs", "pcall", "rawequal",
        "rawget", "rawlen", "rawset", "select", "setmetatable", "tonumber", "tostring",
        "type", "typeof", "unpack", "xpcall", "bit32", "buffer", "coroutine", "debug",
        "math", "string", "table", "utf8"
    });
    KeepLibraryFields(state, "math", {
        "abs", "ceil", "clamp", "floor", "huge", "isfinite", "isinf", "isnan", "max", "min", "modf", "round", "sign"
    });
    KeepLibraryFields(state, "table", {
        "clear", "clone", "concat", "create", "find", "foreachi", "freeze", "getn", "insert",
        "isfrozen", "maxn", "move", "pack", "remove", "sort", "unpack"
    });
    KeepLibraryFields(state, "buffer", {
        "copy", "create", "fill", "fromstring", "len", "readbits", "readi8", "readi16", "readi32",
        "readstring", "readu8", "readu16", "readu32", "tostring", "writebits", "writei8", "writei16",
        "writei32", "writestring", "writeu8", "writeu16", "writeu32"
    });
    KeepLibraryFields(state, "string", {
        "byte", "char", "find", "format", "gmatch", "gsub", "len", "lower", "match", "rep",
        "reverse", "split", "sub", "upper"
    });
    KeepLibraryFields(state, "debug", {"traceback"});
    // Default reference formatting exposes a VM-local encoded pointer.
    lua_pushcfunction(state, DeterministicToString, "tostring");
    lua_setglobal(state, "tostring");
    lua_pushcfunction(state, DeterministicSetMetatable, "setmetatable");
    lua_setglobal(state, "setmetatable");
    lua_getglobal(state, "string");
    lua_getfield(state, -1, "format");
    lua_pushcclosure(state, DeterministicFormat, "format", 1);
    lua_setfield(state, -2, "format");
    lua_pop(state, 1);
}

std::int64_t ReadFixed(lua_State* state, int index)
{
    const auto raw = lua_tonumber(state, index);
    if (lua_type(state, index) != LUA_TNUMBER || !(raw >= Fixed::MinRaw && raw <= Fixed::MaxRaw) ||
        std::trunc(raw) != raw)
        luaL_argerror(state, index, "expected a fixed integer in [-2^53, 2^53]");
    return static_cast<std::int64_t>(raw);
}

template<bool (*Op)(std::int64_t, std::int64_t, std::int64_t&)>
int FixedBinary(lua_State* state)
{
    const auto a = ReadFixed(state, 1);
    const auto b = ReadFixed(state, 2);
    std::int64_t result = 0;
    if (!Op(a, b, result))
        luaL_error(state, "Fixed arithmetic overflow or division by zero");
    lua_pushnumber(state, static_cast<double>(result));
    return 1;
}

int FixedRoot(lua_State* state)
{
    std::int64_t result = 0;
    if (!det::FixedSqrt(ReadFixed(state, 1), result))
        luaL_error(state, "Fixed square root requires a nonnegative value");
    lua_pushnumber(state, static_cast<double>(result));
    return 1;
}

template<std::int64_t (*Op)(std::int64_t)>
int FixedTrig(lua_State* state)
{
    lua_pushnumber(state, static_cast<double>(Op(ReadFixed(state, 1))));
    return 1;
}

int FixedAngle(lua_State* state)
{
    const auto y = ReadFixed(state, 1);
    const auto x = ReadFixed(state, 2);
    lua_pushnumber(state, static_cast<double>(det::FixedAtan2(y, x)));
    return 1;
}

bool IsLocalFileWithin(const std::filesystem::path& root, const std::filesystem::path& file)
{
    auto part = file.begin();
    for (auto rootPart = root.begin(); rootPart != root.end(); ++rootPart, ++part)
        if (part == file.end() || *rootPart != *part)
            return false;
    return part != file.end();
}

std::FILE* OpenScript(const std::string& base, const std::string& relative, bool& missing)
{
    namespace fs = std::filesystem;
    std::error_code error;
    const auto root = fs::canonical(fs::path(std::u8string(base.begin(), base.end())), error);
    if (error)
        return nullptr;
    const auto file = fs::canonical(root / fs::path(relative), error);
    missing = error == std::errc::no_such_file_or_directory;
    if (error || !IsLocalFileWithin(root, file) || !fs::is_regular_file(file, error) || error)
        return nullptr;
#ifdef _WIN32
    std::FILE* stream = nullptr;
    return _wfopen_s(&stream, file.c_str(), L"rb") == 0 ? stream : nullptr;
#else
    return std::fopen(file.c_str(), "rb");
#endif
}
}

struct Runtime::ModuleLoad
{
    Runtime& Owner;
    Module& Script;
    std::uint8_t* Bytes = nullptr;
    std::size_t Size = 0;
    char* Compiled = nullptr;
    bool Native = false;

    using Bucket = double ModuleLoadTimings::*;
    Bucket Current = nullptr;
    Clock::time_point Last{};
    double SelfMs = 0;

    // All records live on LoadModule's stack outside the protected Luau calls.
    // A nested require suspends its parent until this record is finalized.
    void Switch(Bucket next, Clock::time_point now)
    {
        if (Current)
        {
            const double elapsed = std::chrono::duration<double, std::milli>(now - Last).count();
            Owner.m_LoadTimings->*Current += elapsed;
            SelfMs += elapsed;
        }
        Last = now;
        Current = next;
    }

    // A native call cannot be preempted. Check before starting the next one.
    bool BeginPart(Bucket next)
    {
        if (!Owner.m_LoadTimings)
            return true;
        const auto now = Clock::now();
        Switch(next, now);
        return !Owner.LoadExpired(now);
    }
};

struct Runtime::Reload
{
    NameTable Names;
    HotReloadResult& Result;
    std::map<std::string, Module, std::less<>> Modules;
    std::vector<std::string> LoadOrder;
    std::string Error;
    bool Failed = false;
};

void Runtime::FailLoadBudget(Resource limit, std::uint64_t value)
{
    if (m_Reload)
    {
        m_Reload->Failed = true;
        m_Reload->Error = "Script loading budget exceeded";
    }
    else if (m_State == RuntimeState::Booting)
    {
        m_FaultInfo.Usage = value;
        Fault("Script loading budget exceeded", FaultKind::ResourceLimit, limit);
    }
}

void Runtime::FailPolicyCallback(const char* message)
{
    if (m_Reload)
    {
        m_Reload->Failed = true;
        m_Reload->Error = message;
    }
    else
        Fault(message, FaultKind::Policy);
}

struct Runtime::ReloadCall
{
    Runtime& Owner;
    const char* Hook;
    bool Prepare = false;
};

Runtime& Runtime::FromVm(lua_State* state)
{
    return *static_cast<Runtime*>(lua_callbacks(state)->userdata);
}

void* Runtime::AllocTrampoline(void* context, void* ptr, std::size_t oldSize, std::size_t newSize)
{
    auto& runtime = *static_cast<Runtime*>(context);
    const CallbackScope callback;
    auto& stats = runtime.m_Stats;
    const auto& config = runtime.m_Config;
    const std::size_t previous = ptr ? oldSize : 0;
    const std::uint64_t base = stats.VMBytes - previous;
    if (newSize == 0)
    {
        if (runtime.m_TraceFrame) runtime.m_TraceFrame->FreedBytes += previous;
        if (config.Alloc)
            config.Alloc(config.UserData, ptr, previous, 0);
        else
            std::free(ptr);
        stats.VMBytes = base;
        runtime.Usage(Resource::VMBytes).Current = base;
        return nullptr;
    }
    const auto limit = std::uint64_t{config.MaxVMMemoryMB} * 1024 * 1024;
    if (newSize > limit || base > limit - newSize)
    {
        runtime.m_RejectedVmBytes = newSize > UINT64_MAX - base ? UINT64_MAX : base + newSize;
        auto& memory = runtime.Usage(Resource::VMBytes);
        if (!memory.Rejections++) memory.FirstFrame = runtime.m_FrameIndex;
        ++stats.AllocationFailures;
        return nullptr;
    }
    void* result = config.Alloc ? config.Alloc(config.UserData, ptr, previous, newSize) : std::realloc(ptr, newSize);
    if (!result)
    {
        runtime.m_RejectedVmBytes = 0;
        ++stats.AllocationFailures;
        return nullptr;
    }
    if (runtime.m_TraceFrame)
    {
        if (newSize > previous) runtime.m_TraceFrame->AllocatedBytes += newSize - previous;
        else runtime.m_TraceFrame->FreedBytes += previous - newSize;
    }
    stats.VMBytes = base + newSize;
    runtime.Account(Resource::VMBytes, stats.VMBytes, 0);
    if (newSize > previous)
        stats.AllocatedBytes += newSize - previous;
    if (stats.VMBytes > stats.PeakVMBytes)
        stats.PeakVMBytes = stats.VMBytes;
    return result;
}

void Runtime::Panic(lua_State* state, int)
{
    FromVm(state).Log(LogLevel::Fatal, ErrorText(state));
}

void Runtime::BeginWatchdog(WatchdogPhase phase)
{
    if (phase == WatchdogPhase::Boot || phase == WatchdogPhase::HotReload)
    {
        Usage(Resource::Safepoints).Current = 0;
        m_ExecutionExceeded = false;
    }
    m_Watchdog = {};
    auto& timer = m_Watchdog;
    timer.Phase = phase;
    switch (phase)
    {
    case WatchdogPhase::Boot:
        m_LoadTimings = &m_BootTimings;
        timer.BudgetMs = m_Config.BootWatchdogMs;
        break;
    case WatchdogPhase::HotReload:
        m_LoadTimings = &m_HotReloadTimings;
        timer.BudgetMs = m_Config.HotReloadWatchdogMs;
        break;
    case WatchdogPhase::FirstStep:
        timer.BudgetMs = m_Config.FirstStepWatchdogMs.value_or(m_Config.WatchdogMs);
        break;
    case WatchdogPhase::Step:
        timer.UntilClock = m_Config.PerformanceConfig.WatchdogClockInterval;
        timer.BudgetMs = m_Config.WatchdogMs;
        break;
    case WatchdogPhase::None:
        return;
    }
    if (m_Config.DeterministicExecution || !m_Config.WatchdogMs)
        timer.BudgetMs = 0;
    if (m_LoadTimings)
        m_LoadTimings->BudgetMs = timer.BudgetMs;
    if (m_LoadTimings || timer.BudgetMs)
    {
        timer.Started = Clock::now();
        timer.Deadline = timer.Started + std::chrono::milliseconds(timer.BudgetMs);
    }
}

bool Runtime::LoadExpired(Clock::time_point now)
{
    if (!m_Watchdog.BudgetMs || now < m_Watchdog.Deadline)
        return false;
    if (!m_LoadTimings->TimedOut)
    {
        m_LoadTimings->TimedOut = true;
        if (m_TimedLoad)
            m_LoadTimings->TimeoutModule = m_TimedLoad->Script.Path;
    }
    return true;
}

bool Runtime::EndLoadWatchdog()
{
    const auto now = Clock::now();
    m_LoadTimings->ElapsedMs = std::chrono::duration<double, std::milli>(now - m_Watchdog.Started).count();
    LoadExpired(now); // The last native call may have returned without another VM safepoint.
    const bool ok = !m_LoadTimings->TimedOut && !m_ExecutionExceeded;
    m_LoadTimings = nullptr;
    m_Watchdog = {};
    return ok;
}

std::string Runtime::LoadDiagnostic(const ModuleLoadTimings& timings) const
{
    const auto& t = timings;
    char fields[512];
    std::snprintf(fields, sizeof(fields),
        "%s Phase=%s Budget=%ums Elapsed=%.3fms Modules=%u Read=%.3fms Compile=%.3fms "
        "Load=%.3fms Codegen=%.3fms Execute=%.3fms SlowestModuleMs=%.3f",
        t.TimedOut ? "LuauFlow Watchdog exceeded the execution budget" : "LuauFlow module loading failed",
        &t == &m_BootTimings ? "Boot" : "HotReload", t.BudgetMs, t.ElapsedMs, t.ModuleCount,
        t.ReadMs, t.CompileMs, t.LoadMs, t.CodegenMs, t.ExecuteMs, t.SlowestModuleMs);
    return std::string(fields) + " Entry=" + m_EntryModule + " CurrentModule=" +
        (t.TimeoutModule.empty() ? "<none>" : t.TimeoutModule) + " SlowestModule=" +
        (t.SlowestModule.empty() ? "<none>" : t.SlowestModule);
}

void Runtime::FinishTracePart(std::uint64_t RuntimeFrameTrace::* field)
{
    const auto now = Clock::now();
    m_TraceFrame->*field += static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(now - m_TraceTime).count());
    m_TraceTime = now;
}

int Runtime::TraceMarker(lua_State* state)
{
    auto& rt = FromVm(state);
    double index = 0;
    if (!rt.m_TraceFrame || !ReadUInt(state, 1, 7, index))
        return 0;
    const auto slot = static_cast<std::size_t>(index);
    rt.m_TraceFrame->ScriptMask |= 1u << slot;
    const auto now = Clock::now();
    if (lua_toboolean(state, 2))
        rt.m_ScriptTimes[slot] = now;
    else
        rt.m_TraceFrame->Script[slot] += static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(now - rt.m_ScriptTimes[slot]).count());
    return 0;
}

void Runtime::Interrupt(lua_State* state, int gc)
{
    auto& runtime = FromVm(state);
    if (auto* frame = runtime.m_TraceFrame)
    {
        ++frame->Interrupts;
        if (gc < 0)
            ++frame->Safepoints;
        else
        {
            // Luau 0.750 pairs GC_INTERRUPT(0) with GC_INTERRUPT(lastgcstate).
            const auto now = Clock::now();
            if (!runtime.m_InsideGC)
                runtime.m_TraceGC = now;
            else if (gc < 5)
            {
                const auto ns = static_cast<std::uint64_t>(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(now - runtime.m_TraceGC).count());
                const auto phase = static_cast<std::size_t>(gc);
                (runtime.m_ExplicitGC ? frame->GCPhase : frame->AssistPhase)[phase] += ns;
                ++frame->GCSteps;
                if (!runtime.m_ExplicitGC) ++frame->Assists;
                if (lua_gc(state, LUA_GCISPAUSED, 0)) ++frame->Cycles;
            }
            runtime.m_InsideGC = !runtime.m_InsideGC;
        }
    }
    if (gc >= 0)
        return;
    if (runtime.m_InNumericEval && state == runtime.m_FormulaThread)
    {
        if (runtime.m_NumericSafepointsRemaining == 0)
        {
            runtime.m_NumericBudgetExceeded = true;
            luaL_error(state, "LuauFlow numeric formula safepoint budget exceeded");
        }
        --runtime.m_NumericSafepointsRemaining;
        return;
    }
    if (runtime.m_Config.DeterministicExecution)
    {
        // Luau invokes this at interpreter safepoints. GC interrupts carry a nonnegative state.
        const auto limit = runtime.m_Config.MaxDeterministicInstructions;
        runtime.Account(Resource::Safepoints, runtime.m_DeterministicInterrupts + 1, limit);
        if (runtime.m_DeterministicInterrupts == limit)
        {
            runtime.m_DeterministicBudgetExceeded = true;
            luaL_error(state, "LuauFlow deterministic instruction budget exceeded");
        }
        ++runtime.m_DeterministicInterrupts;
        return;
    }
    const auto budget = runtime.m_Policy.Limits.MaxExecutionSafepoints;
    if (budget && (runtime.m_Phase == FramePhase::Preparing || runtime.m_LoadTimings) &&
        !runtime.Account(Resource::Safepoints, runtime.Usage(Resource::Safepoints).Current + 1, budget))
    {
        runtime.m_ExecutionExceeded = true;
        luaL_error(state, "Execution safepoint budget exceeded");
    }
    auto& timer = runtime.m_Watchdog;
    if (!timer.BudgetMs || timer.Paused)
        return;

    // Resource, deterministic and formula budgets above always run at every safepoint.
    const auto interval = runtime.m_Config.PerformanceConfig.WatchdogClockInterval;
    if (interval > 1 && timer.Phase == WatchdogPhase::Step && timer.UntilClock != 0)
    {
        if (--timer.UntilClock != 0) return;
        timer.UntilClock = interval;
    }
    if (runtime.m_TraceFrame) ++runtime.m_TraceFrame->ClockReads;
    const auto now = Clock::now();
    if (now >= timer.Deadline || timer.TimedOutThread == state)
    {
        // A pcall can catch the first timeout. Sampling again could otherwise
        // keep landing inside the same protected loop forever, even on Step.
        timer.UntilClock = 0;
        if (runtime.m_LoadTimings)
        {
            runtime.LoadExpired(now);
            luaL_error(state, "LuauFlow Watchdog exceeded the execution budget");
        }
        if (!timer.RecoveryUsed && state != runtime.m_StepThread)
        {
            // One bounded window for the scheduler to isolate a failing child.
            timer.TimedOutThread = state;
            timer.RecoveryUsed = true;
            timer.Deadline = now + std::chrono::milliseconds(timer.BudgetMs);
        }
        char diagnostic[128];
        std::snprintf(diagnostic, sizeof(diagnostic), "LuauFlow Watchdog exceeded the execution budget Phase=%s Budget=%ums",
            timer.Phase == WatchdogPhase::FirstStep ? "FirstStep" : "Step", timer.BudgetMs);
        luaL_error(state, "%s", diagnostic);
    }
}

int Runtime::ProtectedCall(lua_State* state, void (*fn)(lua_State*, void*), void* context,
    std::string* error, bool logError)
{
    if (!lua_checkstack(state, 2))
    {
        if (error && error->empty())
            *error = "Could not reserve stack space for protected Luau call";
        if (logError)
            Log(LogLevel::Error, "Could not reserve stack space for protected Luau call");
        RecordVmLimit();
        return LUA_ERRMEM;
    }
    const int top = lua_gettop(state);
    LuauProtectedOperation operation{fn, context};
    lua_getref(state, m_TrampolineRef);
    lua_pushlightuserdata(state, &operation);
    const int status = lua_pcall(state, 1, 0, 0);
    // A script may catch require() failures and continue. Propagate a nested
    // budget rejection only while the same error leaves the importing module.
    if (fn == ExecuteModule && m_LastLimit == Resource::VMBytes && status != LUA_ERRMEM &&
        (status == LUA_OK || std::string_view(ErrorText(state)) != ModuleMemoryLimit))
    {
        m_LastLimit = Resource::None;
        m_LastLimitValue = 0;
    }
    if (status != LUA_OK)
    {
        if (status == LUA_ERRMEM)
            RecordVmLimit();
        if (error && error->empty())
            *error = ErrorText(state);
        if (logError)
            Log(LogLevel::Error, ErrorText(state));
    }
    lua_settop(state, top);
    return status;
}

bool Runtime::BootVm()
{
    m_Lua = lua_newstate(AllocTrampoline, this);
    if (!m_Lua)
    {
        RecordVmLimit();
        Log(LogLevel::Error, "Luau VM allocation failed");
        return false;
    }
    auto* callbacks = lua_callbacks(m_Lua);
    callbacks->userdata = this;
    callbacks->panic = Panic;
    // WP-4 installs the same reusable trampoline also used by RawBuffer growth.
    m_TrampolineRef = CreateLuauProtectedTrampoline(m_Lua);
    if (m_TrampolineRef <= LUA_REFNIL)
    {
        RecordVmLimit();
        Log(LogLevel::Error, "Luau protected trampoline allocation failed");
        return false;
    }
    if (ProtectedCall(m_Lua, SetupVm, this) != LUA_OK)
        return false;
    if (m_Config.EnableNumericEval && !BootNumericFormulas())
        return false;
    if (m_Inbound->FrontStorage().BindLuauBuffer(m_Lua, m_TrampolineRef) != BufferStatus::Ok ||
        m_Outbound->Storage().BindLuauBuffer(m_Lua, m_TrampolineRef) != BufferStatus::Ok)
    {
        RecordVmLimit();
        Log(LogLevel::Error, "Luau frame buffer allocation failed");
        return false;
    }
    BeginWatchdog(WatchdogPhase::Boot);
    const bool ready = ProtectedCall(m_Lua, LoadEntry, this) == LUA_OK &&
        ProtectedCall(m_Lua, CreateStepThread, this) == LUA_OK;
    const bool withinBudget = EndLoadWatchdog();
    // Compiler, VFS and VM errors already have error-level diagnostics. A
    // deadline crossed in native code may only be reported by this check.
    if (!ready || !withinBudget || m_DeterministicBudgetExceeded)
        Log(withinBudget ? LogLevel::Info : LogLevel::Error, LoadDiagnostic(m_BootTimings).c_str());
    if (m_ExecutionExceeded)
        Fault("Execution safepoint budget exceeded during Boot", FaultKind::ResourceLimit, Resource::Safepoints);
    if (m_DeterministicBudgetExceeded)
        Log(LogLevel::Error, "LuauFlow deterministic instruction budget exceeded during Boot");
    return ready && withinBudget && !m_DeterministicBudgetExceeded;
}

void Runtime::SetupVm(lua_State* state, void* context)
{
    auto& runtime = *static_cast<Runtime*>(context);
    luaL_openlibs(state);
    if (runtime.m_Config.DeterministicExecution)
        InstallDeterministicLibraries(state);
    InstallBindings(state, runtime);
    luaL_sandbox(state);
    lua_pushvalue(state, LUA_GLOBALSINDEX);
    runtime.m_GlobalsRef = lua_ref(state, -1);
    lua_pop(state, 1);
    if (!runtime.m_Config.DeterministicExecution && runtime.m_Config.EnableNativeCodegen && luauflow_codegen_supported())
    {
        runtime.m_Codegen = luauflow_codegen_create_safe(state) == LUAUFLOW_THIRDPARTY_OK;
        if (!runtime.m_Codegen)
            runtime.Log(LogLevel::Warning, "Luau CodeGen initialization failed");
    }
    if (runtime.m_Config.DeterministicExecution)
    {
        if (runtime.m_Config.MaxDeterministicInstructions != 0)
            lua_callbacks(state)->interrupt = Interrupt;
    }
    else if (runtime.m_Config.Trace || runtime.m_Config.WatchdogMs > 0 || runtime.m_Config.EnableNumericEval || runtime.m_Policy.Limits.MaxExecutionSafepoints)
    {
        auto* callbacks = lua_callbacks(state);
        callbacks->interrupt = Interrupt;
        callbacks->userthread = [](lua_State* parent, lua_State* child) {
            // GC can recycle the child's address before the StepThread yields.
            if (!parent && FromVm(child).m_Watchdog.TimedOutThread == child)
                FromVm(child).m_Watchdog.TimedOutThread = nullptr;
        };
    }
}

void Runtime::CloseVm()
{
    CloseDebugger();
    if (m_Lua)
        lua_close(m_Lua);
    m_Lua = nullptr;
    m_StepThread = nullptr;
    m_FormulaThread = nullptr;
    for (auto& formula : m_NumericFormulaModules)
        formula.Reference = LUA_NOREF;
    m_TrampolineRef = m_GlobalsRef = m_EntryRef = m_StepThreadRef = LUA_NOREF;
    m_Modules.clear();
    m_Codegen = false;
    m_Watchdog = {};
    m_LoadTimings = nullptr;
    m_TimedLoad = nullptr;
    m_DebugOutputEnabled = false;
}

std::string Runtime::NormalizeModule(std::string_view request, std::string_view importer) const
{
    if (request.empty() || request.find_first_not_of(
            "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-.@/") != std::string_view::npos)
        return {};
    std::string path;
    if (request.starts_with('@'))
        path = request;
    else if (!importer.empty() && (request.starts_with("./") || request.starts_with("../")))
    {
        path = importer.substr(0, importer.rfind('/') + 1);
        path += request;
    }
    else
        return {};

    const auto start = path.find('/');
    if (start == std::string::npos || !m_Roots.contains(std::string_view(path).substr(1, start - 1)))
        return {};
    std::string canonical = path.substr(0, start);
    const auto rootLength = canonical.size();
    std::string_view remaining(path.data() + start + 1, path.size() - start - 1);
    while (!remaining.empty())
    {
        const auto slash = remaining.find('/');
        const auto part = remaining.substr(0, slash);
        if (part == "..")
        {
            if (canonical.size() == rootLength)
                return {};
            canonical.resize(canonical.rfind('/'));
        }
        else if (part != ".")
        {
            if (part.empty() || part.back() == '.' || part.find('@') != std::string_view::npos)
                return {};
            canonical += '/';
            canonical += part;
        }
        if (slash == std::string_view::npos)
            break;
        remaining.remove_prefix(slash + 1);
        if (remaining.empty())
            return {};
    }
    if (canonical.ends_with(".luauc"))
        canonical.resize(canonical.size() - 6);
    else if (canonical.ends_with(".luau"))
        canonical.resize(canonical.size() - 5);
    if (canonical.size() <= rootLength + 1 || canonical.back() == '/' || canonical.back() == '.')
        return {};
    return canonical;
}

Runtime::Module* Runtime::FindModule(lua_State* caller, std::string_view request, std::string_view importer, bool entry)
{
    const auto canonical = NormalizeModule(request, importer);
    if (canonical.empty() || IsNumericFormula(canonical) || !PermitModule(canonical, importer, entry))
        return nullptr;
    const auto live = m_Modules.find(canonical);
    if (m_Reload)
    {
        if (live == m_Modules.end() && OwnsLiveFrameworkState(canonical))
        {
            m_Reload->Failed = true;
            if (m_Reload->Error.empty())
                m_Reload->Error = canonical + ": restart PIE to initialize this framework module";
            return nullptr;
        }
        auto candidate = m_Reload->Modules.find(canonical);
        if (candidate != m_Reload->Modules.end() || live == m_Modules.end())
        {
            if (candidate == m_Reload->Modules.end())
                candidate = m_Reload->Modules.try_emplace(canonical, Module{canonical}).first;
            auto& module = candidate->second;
            if (!module.Rejected && !LoadModule(caller, module))
            {
                m_Reload->Failed = true;
                return nullptr;
            }
            if (!module.Rejected)
                return &module;
        }
        return live != m_Modules.end() ? &live->second : nullptr;
    }

    const auto [position, inserted] = m_Modules.try_emplace(canonical, Module{canonical});
    if (LoadModule(caller, position->second))
        return &position->second;
    if (inserted)
    {
        m_Modules.erase(position);
        Usage(Resource::LoadedModules).Current = m_Modules.size() + (m_Config.EnableNumericEval ? m_NumericFormulaModules.size() : 0);
    }
    return nullptr;
}

Runtime::FileStatus Runtime::ReadScriptFile(
    const std::string& virtualPath, bool& bytecode, std::uint8_t*& bytes, std::size_t& size, std::size_t maxBytes)
{
    const auto moduleLimit = m_Policy.Limits.MaxModuleBytes;
    const bool isModule = virtualPath.ends_with(".luau") || virtualPath.ends_with(".luauc");
    const auto fits = [&](std::size_t bytesRead) {
        return (!isModule || Account(Resource::ModuleBytes, bytesRead, moduleLimit)) && bytesRead <= maxBytes;
    };
    if (m_Config.ReadScript || m_Config.ReadScriptEx)
    {
        std::uint8_t* data = nullptr;
        VfsFreeFn release = nullptr;
        const CallbackScope callback;
        const auto result = m_Config.ReadScriptEx ?
            m_Config.ReadScriptEx(m_Config.UserData, virtualPath.c_str(), &data, &size, &bytecode, &release) :
            (m_Config.ReadScript(m_Config.UserData, virtualPath.c_str(), &data, &size, &bytecode, &release) ?
                ScriptReadResult::Found : ScriptReadResult::Missing);
        // A VFS can reuse its storage on the next call, including a nested require.
        if (result == ScriptReadResult::Found && fits(size) && (data || size == 0))
        {
            bytes = static_cast<std::uint8_t*>(std::malloc(size ? size : 1));
            if (bytes && size != 0)
                std::memcpy(bytes, data, size);
        }
        if (data && release)
            release(m_Config.UserData, data);
        return result == ScriptReadResult::Missing ? FileStatus::Missing : bytes ? FileStatus::Found : FileStatus::Failed;
    }

    const auto slash = virtualPath.find('/');
    const auto& root = m_Roots.find(virtualPath.substr(1, slash - 1))->second;
    bool missing = false;
    std::FILE* file = OpenScript(root, virtualPath.substr(slash + 1), missing);
    if (!file)
        return missing || m_Policy.Load == ScriptLoadPolicy::Legacy ? FileStatus::Missing : FileStatus::Failed;
    const auto length = std::fseek(file, 0, SEEK_END) == 0 ? std::ftell(file) : -1L;
    if (length >= 0 && fits(static_cast<std::size_t>(length)) && std::fseek(file, 0, SEEK_SET) == 0)
    {
        size = static_cast<std::size_t>(length);
        bytes = static_cast<std::uint8_t*>(std::malloc(size ? size : 1));
        if (bytes && std::fread(bytes, 1, size, file) != size)
        {
            std::free(bytes);
            bytes = nullptr;
        }
    }
    std::fclose(file);
    return bytes ? FileStatus::Found : FileStatus::Failed;
}

bool Runtime::LoadDeterministicManifest()
{
    if (m_ManifestInjected)
        return true;
    bool bytecode = false;
    std::uint8_t* bytes = nullptr;
    std::size_t size = 0;
    auto status = ReadScriptFile("@luauflow-gen/deterministic_verified.manifest", bytecode, bytes, size);
    if (status == FileStatus::Missing)
        status = ReadScriptFile("@luauflow-gen/det_verified.manifest", bytecode, bytes, size);
    std::string error;
    const auto text = bytes ? std::string_view(reinterpret_cast<const char*>(bytes), size) : std::string_view{};
    const bool valid = status != FileStatus::Failed && (status == FileStatus::Missing || !bytecode) &&
        m_DeterministicManifest.Parse(text, error);
    std::free(bytes);
    if (!error.empty())
        Log(LogLevel::Error, error.c_str());
    return valid;
}

bool Runtime::ReadModule(ModuleLoad& load)
{
    bool bytecode = !m_Reload && m_Policy.Load != ScriptLoadPolicy::SourceOnly;
    auto virtualPath = load.Script.Path + (bytecode ? ".luauc" : ".luau");
    auto read = ReadScriptFile(virtualPath, bytecode, load.Bytes, load.Size);
    if (m_LoadTimings && LoadExpired(Clock::now()))
        return false;
    if (read == FileStatus::Missing && virtualPath.ends_with(".luauc") && !m_Reload && !m_Config.BytecodeOnly)
    {
        bytecode = false;
        virtualPath = load.Script.Path + ".luau";
        read = ReadScriptFile(virtualPath, bytecode, load.Bytes, load.Size);
        if (m_LoadTimings && LoadExpired(Clock::now()))
            return false;
    }
    if (read != FileStatus::Found || (m_Reload && bytecode))
    {
        if (m_Reload && m_Reload->Error.empty())
            m_Reload->Error = virtualPath + ": unable to read reload source";
        return false;
    }

    const bool deterministic = m_Config.DeterministicExecution;
    std::string error;
    if ((deterministic || m_Config.BytecodeOnly || m_Policy.Load != ScriptLoadPolicy::Legacy) && bytecode != virtualPath.ends_with(".luauc"))
    {
        error = virtualPath + ": VFS bytecode flag does not match the file extension";
        Log(LogLevel::Error, error.c_str());
        return false;
    }
    if (!PermitScript(virtualPath, load.Bytes, load.Size, bytecode))
    {
        if (m_Reload) m_Reload->Error = virtualPath + ": rejected by script validator";
        return false;
    }
    if (bytecode)
    {
        if (deterministic && m_ValidateDeterministicScript)
        {
            error = virtualPath + ": deterministic bytecode cannot run the registered script validator without source";
            Log(LogLevel::Error, error.c_str());
            return false;
        }
        load.Native = true;
        if (!deterministic || m_DeterministicManifest.Verify(virtualPath, {load.Bytes, load.Size}, error))
            return true;
        Log(LogLevel::Error, error.c_str());
        return false;
    }

    const std::string_view source(reinterpret_cast<const char*>(load.Bytes), load.Size);
    if (deterministic)
    {
        if (!det::ValidateSource(virtualPath, source, error))
        {
            Log(LogLevel::Error, error.c_str());
            return false;
        }
        if (m_ValidateDeterministicScript &&
            !m_ValidateDeterministicScript(m_ScriptValidatorData, virtualPath.c_str(), source.data(), source.size()))
        {
            error = virtualPath + ": script failed deterministic AST validation by the registered validator";
            Log(LogLevel::Error, error.c_str());
            return false;
        }
    }
    load.Native = !deterministic &&
        (source.starts_with("--!native") || source.find("\n--!native") != std::string_view::npos);
    if (!load.BeginPart(&ModuleLoadTimings::CompileMs))
        return false;
    const auto status = deterministic
        ? luauflow_compile_deterministic_safe(source.data(), source.size(), &load.Compiled, &load.Size)
        : [&] {
            const LuauFlowCompileOptions debugOptions{1, 2, 0, 0};
            return luauflow_compile_safe(source.data(), source.size(), m_Config.EnableDebugger ? &debugOptions : nullptr,
                &load.Compiled, &load.Size);
        }();
    if (status == LUAUFLOW_THIRDPARTY_OK)
        return true;
    error = load.Compiled ? virtualPath + std::string(load.Compiled, load.Size)
                          : virtualPath + ": compiler failed to produce bytecode";
    Log(LogLevel::Error, error.c_str());
    if (m_Reload && m_Reload->Error.empty())
        m_Reload->Error = std::move(error);
    return false;
}

bool Runtime::LoadModule(lua_State* caller, Module& module)
{
    if (module.Loading)
    {
        if (m_Reload && m_Reload->Error.empty())
            m_Reload->Error = module.Path + ": circular script require";
        Log(LogLevel::Error, "Circular script require");
        return false;
    }
    if (module.Reference > LUA_REFNIL)
        return true;
    // Each module runs on a new VM thread, so Luau's per-thread C call limit
    // does not cover recursion across modules.
    std::size_t modules = m_Modules.size() + (m_Config.EnableNumericEval ? m_NumericFormulaModules.size() : 0);
    if (m_Reload)
    {
        for (const auto& item : m_Reload->Modules)
            modules += !m_Modules.contains(item.first);
    }
    if (!Account(Resource::LoadedModules, modules, m_Policy.Limits.MaxLoadedModules) ||
        !Account(Resource::RequireDepth, m_ModuleLoadDepth + 1, m_Policy.Limits.MaxRequireDepth))
        return false;
    if (m_ModuleLoadDepth >= 64)
    {
        if (m_Reload && m_Reload->Error.empty())
            m_Reload->Error = module.Path + ": maximum script require depth exceeded";
        Log(LogLevel::Error, "Maximum script require depth exceeded");
        return false;
    }
    ModuleLoad load{*this, module};
    auto* parent = m_TimedLoad;
    const auto suspended = parent ? parent->Current : nullptr;
    if (m_LoadTimings)
    {
        const auto now = Clock::now();
        if (parent)
            parent->Switch(nullptr, now);
        m_TimedLoad = &load;
        ++m_LoadTimings->ModuleCount;
        load.Switch(&ModuleLoadTimings::ReadMs, now);
    }
    bool loaded = false;
    if (ReadModule(load) && load.BeginPart(&ModuleLoadTimings::LoadMs))
    {
        module.Loading = true;
        ++m_ModuleLoadDepth;
        Module* previous = m_ExecutingModule;
        m_ExecutingModule = &module;
        loaded = ProtectedCall(caller, CreateModuleThread, &load, m_Reload ? &m_Reload->Error : nullptr) == LUA_OK;
        m_ExecutingModule = previous;
        --m_ModuleLoadDepth;
        module.Loading = false;
    }
    else
        Log(LogLevel::Error, module.Path.c_str());
    luauflow_free_buffer(load.Compiled);
    std::free(load.Bytes);
    if (m_LoadTimings)
    {
        const auto now = Clock::now();
        load.Switch(nullptr, now);
        if (LoadExpired(now))
            loaded = false;
        if (load.SelfMs > m_LoadTimings->SlowestModuleMs || m_LoadTimings->SlowestModule.empty())
        {
            m_LoadTimings->SlowestModule = module.Path;
            m_LoadTimings->SlowestModuleMs = load.SelfMs;
        }
        m_TimedLoad = parent;
        if (parent)
            parent->Switch(suspended, now);
    }
    if (!loaded)
        ReleaseModuleReferences(module);
    if (m_Reload && loaded && !module.Rejected)
        m_Reload->LoadOrder.push_back(module.Path);
    Usage(Resource::RequireDepth).Current = m_ModuleLoadDepth;
    return loaded;
}

void Runtime::CreateModuleThread(lua_State* state, void* context)
{
    auto& load = *static_cast<ModuleLoad*>(context);
    lua_State* thread = lua_newthread(state);
    if (load.Owner.ProtectedCall(thread, ExecuteModule, context, load.Owner.m_Reload ? &load.Owner.m_Reload->Error : nullptr) != LUA_OK)
        luaL_error(state, "Module failed: %s", load.Script.Path.c_str());
    lua_pop(state, 1);
}

void Runtime::ExecuteModule(lua_State* state, void* context)
{
    auto& load = *static_cast<ModuleLoad*>(context);
    lua_getref(state, load.Owner.m_GlobalsRef);
    lua_replace(state, LUA_GLOBALSINDEX);
    luaL_sandboxthread(state);
    lua_pushlstring(state, load.Script.Path.data(), load.Script.Path.size());
    lua_pushcclosure(state, Require, "require", 1);
    lua_setglobal(state, "require");
    lua_setreadonly(state, LUA_GLOBALSINDEX, true);

    const char* bytes = load.Compiled ? load.Compiled : reinterpret_cast<const char*>(load.Bytes);
    // luau_load converts LUA_ERRMEM into a generic loader error on the Lua stack.
    const auto rejected = load.Owner.Usage(Resource::VMBytes).Rejections;
    if (luau_load(state, load.Script.Path.c_str(), bytes, load.Size, 0) != LUA_OK)
    {
        if (rejected != load.Owner.Usage(Resource::VMBytes).Rejections)
        {
            load.Owner.RecordVmLimit();
            lua_pushstring(state, ModuleMemoryLimit);
        }
        lua_error(state);
    }
    if (load.Owner.m_Config.EnableDebugger && !load.Owner.m_Config.DeterministicExecution)
    {
        load.Script.DebugClosure = lua_ref(state, -1);
        if (load.Owner.m_DebuggerAttached && !load.Owner.m_Reload)
            load.Owner.ApplyDebugBreakpoints(state, load.Script, -1, true);
    }
    if (load.Native && load.Owner.m_Codegen && !load.Owner.m_DebuggerAttached)
    {
        if (!load.BeginPart(&ModuleLoadTimings::CodegenMs))
            luaL_error(state, "LuauFlow Watchdog exceeded the execution budget");
        if (luauflow_codegen_compile_safe(state, -1) != LUAUFLOW_THIRDPARTY_OK)
            load.Owner.Log(LogLevel::Warning, "Luau CodeGen compilation failed");
    }
    if (!load.BeginPart(&ModuleLoadTimings::ExecuteMs))
        luaL_error(state, "LuauFlow Watchdog exceeded the execution budget");
    lua_call(state, 0, 1);
    if (!load.BeginPart(&ModuleLoadTimings::LoadMs))
        luaL_error(state, "LuauFlow Watchdog exceeded the execution budget");
    if (lua_isnil(state, -1))
        luaL_error(state, "Module must return a non-nil value");
    // The framework driver and its wire reader share a private calling convention.
    // Custom entry points that never load this module retain the original C ABI.
    if (load.Script.Path == "@luauflow/inbound")
    {
        if (!lua_istable(state, -1)) luaL_error(state, "Invalid LuauFlow inbound module");
        lua_rawgetfield(state, -1, "driverVersion");
        double version = 0;
        if (!ReadUInt(state, -1, UINT32_MAX, version) || version != DriverVersion)
            luaL_error(state, "LuauFlow framework driver mismatch. Synchronize scripts and native library together.");
        lua_pop(state, 1);
    }
    if (load.Owner.m_Reload && load.Script.Path.ends_with(".buffer.gen"))
    {
        auto& schema = load.Owner.m_Schema;
        bool valid = false;
        if (lua_istable(state, -1))
        {
            lua_rawgetfield(state, -1, "Module");
            const char* name = lua_type(state, -1) == LUA_TSTRING ? lua_tostring(state, -1) : nullptr;
            lua_rawgetfield(state, -2, "SchemaHashLo");
            lua_rawgetfield(state, -3, "SchemaHashHi");
            double lo = 0, hi = 0;
            if (name && ReadUInt(state, -2, UINT32_MAX, lo) && ReadUInt(state, -1, UINT32_MAX, hi))
            {
                const auto hash = (static_cast<std::uint64_t>(hi) << 32) | static_cast<std::uint64_t>(lo);
                for (std::size_t i = 0; i < schema.GetModuleCount(); ++i)
                {
                    const auto entry = schema.GetModule(i);
                    valid |= entry.Name == name && entry.Hash == hash;
                }
            }
            int previousRef = LUA_NOREF;
            if (const auto previous = load.Owner.m_Modules.find(load.Script.Path); previous != load.Owner.m_Modules.end())
                previousRef = previous->second.Reference;
            if (valid && previousRef > LUA_REFNIL)
            {
                lua_getref(state, previousRef);
                if (lua_istable(state, -1))
                {
                    lua_rawgetfield(state, -1, "Module");
                    valid = lua_rawequal(state, -1, -5) != 0;
                    lua_pop(state, 1);
                }
                lua_pop(state, 1);
            }
            lua_pop(state, 3);
        }
        if (!valid)
        {
            load.Script.Rejected = true;
            auto& diagnostic = load.Owner.m_Reload->Result.Diagnostics.emplace_back(
                load.Script.Path + ": SchemaHash mismatch with the enabled C++ schema; previous module retained");
            load.Owner.Log(LogLevel::Warning, diagnostic.c_str());
            return;
        }
    }
    load.Script.Reference = lua_ref(state, -1);
    lua_pop(state, 1);
}

int Runtime::Require(lua_State* state)
{
    std::size_t length = 0;
    const char* request = luaL_checklstring(state, 1, &length);
    std::size_t importerLength = 0;
    const char* importer = lua_tolstring(state, lua_upvalueindex(1), &importerLength);
    auto& runtime = FromVm(state);
    if (!importer && (runtime.m_Policy.CheckModule || runtime.m_Policy.RestrictModules))
        luaL_error(state, "require must be called with a module origin");
    const auto rejected = runtime.Usage(Resource::VMBytes).Rejections;
    auto* module = runtime.FindModule(state, {request, length},
        importer ? std::string_view(importer, importerLength) : std::string_view{});
    if (!module && rejected != runtime.Usage(Resource::VMBytes).Rejections && runtime.m_LastLimit == Resource::VMBytes)
    {
        lua_pushstring(state, ModuleMemoryLimit);
        lua_error(state);
    }
    if (!module)
        luaL_error(state, "Unable to require module '%s'", request);
    if (runtime.m_ExecutingModule &&
        (runtime.m_Reload || (importer && runtime.m_ExecutingModule->Path == importer)))
    {
        // A candidate can require through a function from a live module. The
        // candidate's result still depends on the resolved module.
        runtime.m_ExecutingModule->Dependencies.insert(module->Path);
    }
    else if (importer && !runtime.m_Reload)
    {
        const auto source = runtime.m_Modules.find(importer);
        if (source != runtime.m_Modules.end())
            source->second.Dependencies.insert(module->Path);
    }
    lua_getref(state, module->Reference);
    return 1;
}

void Runtime::VerifyModuleHashes(lua_State* state, int index)
{
    if (!lua_istable(state, index))
        luaL_error(state, "Entry module must return a schemaHashes table");
    const int hashes = lua_absindex(state, index);
    for (std::size_t i = 0; i < m_Schema.GetModuleCount(); ++i)
    {
        const auto module = m_Schema.GetModule(i);
        lua_pushlstring(state, module.Name.data(), module.Name.size());
        lua_rawget(state, hashes);
        if (!lua_istable(state, -1))
            luaL_error(state, "Missing SchemaHash for %s", module.Name.data());
        lua_pushliteral(state, "SchemaHashLo");
        lua_rawget(state, -2);
        lua_pushliteral(state, "SchemaHashHi");
        lua_rawget(state, -3);
        double lo = 0, hi = 0;
        if (!ReadUInt(state, -2, UINT32_MAX, lo) || !ReadUInt(state, -1, UINT32_MAX, hi))
            luaL_error(state, "Malformed SchemaHash for %s", module.Name.data());
        const auto actual = (static_cast<std::uint64_t>(hi) << 32) | static_cast<std::uint64_t>(lo);
        if (actual != module.Hash)
        {
            char diagnostic[192];
            std::snprintf(diagnostic, sizeof(diagnostic), "SchemaHash mismatch for %s, expected %016llX, got %016llX",
                module.Name.data(), static_cast<unsigned long long>(module.Hash), static_cast<unsigned long long>(actual));
            luaL_error(state, "%s", diagnostic);
        }
        lua_pop(state, 3);
    }
    std::size_t count = 0;
    lua_pushnil(state);
    while (lua_next(state, hashes))
    {
        ++count;
        lua_pop(state, 1);
    }
    if (count != m_Schema.GetModuleCount())
        luaL_error(state, "Entry returned SchemaHashes for modules not enabled in this Runtime");
}

namespace
{
// These modules own live registries, hooks, queues or the running step loop.
// Hold their identity across project and stateless-library reloads.
bool OwnsLiveFrameworkState(std::string_view path)
{
    constexpr std::string_view modules[] = {
        "@luauflow/boot", "@luauflow/step", "@luauflow/core", "@luauflow/entity", "@luauflow/hfsm",
        "@luauflow/actions", "@luauflow/scheduler", "@luauflow/clock", "@luauflow/debug", "@luauflow/host", "@luauflow/inbound",
        "@luauflow/presentation", "@luauflow/payload_snapshot", "@luauflow/mapping", "@luauflow/schema", "@luauflow/timer", "@luauflow/wire"
    };
    return std::ranges::find(modules, path) != std::end(modules);
}
}

void Runtime::CallReloadHook(lua_State* state, void* context)
{
    auto& call = *static_cast<ReloadCall*>(context);
    auto& reload = *call.Owner.m_Reload;
    auto framework = call.Owner.m_Modules.find("@luauflow/step");
    if (framework == call.Owner.m_Modules.end())
        framework = call.Owner.m_Modules.find("@luauflow/hfsm");
    if (framework == call.Owner.m_Modules.end())
        return;
    lua_getref(state, framework->second.Reference);
    lua_rawgetfield(state, -1, call.Hook);
    if (!call.Prepare)
    {
        lua_call(state, 0, 0);
        return;
    }
    lua_newtable(state);
    lua_newtable(state);
    lua_newtable(state);
    int protocolCount = 0;
    for (std::size_t i = 0; i < reload.LoadOrder.size(); ++i)
    {
        const auto& path = reload.LoadOrder[i];
        lua_pushlstring(state, path.data(), path.size());
        lua_pushboolean(state, true);
        lua_rawset(state, -5);
        const int newRef = reload.Modules.find(path)->second.Reference;
        if (path.ends_with(".buffer.gen"))
        {
            lua_getref(state, newRef);
            lua_rawseti(state, -2, ++protocolCount);
        }
        int oldRef = LUA_NOREF;
        if (const auto old = call.Owner.m_Modules.find(path); old != call.Owner.m_Modules.end())
            oldRef = old->second.Reference;
        if (oldRef > LUA_REFNIL)
        {
            lua_getref(state, oldRef);
            if (lua_istable(state, -1))
            {
                lua_getref(state, newRef);
                lua_rawset(state, -4);
            }
            else
                lua_pop(state, 1);
        }
    }
    lua_call(state, 3, 1);
    reload.Result.MigratedEntities = static_cast<std::size_t>(lua_tonumber(state, -1));
}

HotReloadStatus Runtime::HotReload(std::span<const std::string_view> changedModules, HotReloadResult& result)
{
    result = {};
    const auto started = Clock::now();
    const auto finish = [&](HotReloadStatus status) {
        result.ElapsedMs = std::chrono::duration<double, std::milli>(Clock::now() - started).count();
        return result.Status = status;
    };
    if (!IsOwner() || m_InNumericEval || m_State != RuntimeState::Running || m_Phase != FramePhase::Idle || m_Reload)
        return finish(HotReloadStatus::InvalidState);
    if (m_Config.DeterministicExecution)
    {
        result.Diagnostics.emplace_back("Hot reload is disabled in deterministic execution");
        return finish(HotReloadStatus::DisabledInDeterministic);
    }

    if (m_Config.BytecodeOnly)
        return finish(HotReloadStatus::RestartRequired);
    const CallbackScope reloadScope;
    m_HotReloadTimings = {};
    std::set<std::string, std::less<>> changed;
    for (const auto request : changedModules)
    {
        auto path = NormalizeModule(request, {});
        if (path.empty())
        {
            result.Diagnostics.emplace_back(std::string(request) + ": invalid script path");
            return finish(HotReloadStatus::Failed);
        }
        if (IsNumericFormula(path))
        {
            result.Diagnostics.emplace_back(path + ": restart PIE to reload this numeric formula");
            return finish(HotReloadStatus::RestartRequired);
        }
        if (OwnsLiveFrameworkState(path))
        {
            result.Diagnostics.emplace_back(path + ": restart PIE to reload this live framework module");
            return finish(HotReloadStatus::RestartRequired);
        }
        if (m_Modules.contains(path))
            changed.insert(std::move(path));
    }
    if (changed.empty())
        return finish(HotReloadStatus::Ok);

    Reload reload{m_Names->CreateCandidate(), result, {}, {}, {}};
    m_LastLimit = Resource::None;
    m_LastLimitValue = 0;
    m_RejectedVmBytes = 0;
    m_Reload = &reload;
    m_Phase = FramePhase::Ending;
    BeginWatchdog(WatchdogPhase::HotReload);
    ReloadCall hook{*this, "beginReload"};
    const auto invoke = [&] { return ProtectedCall(m_Lua, CallReloadHook, &hook, &reload.Error) == LUA_OK; };
    reload.Failed = !invoke();

    // Check changed generated modules before following their incoming edges. A
    // rejected schema leaves its importers and the old protocol active.
    for (auto it = changed.begin(); it != changed.end() && !reload.Failed;)
    {
        if (!it->ends_with(".buffer.gen"))
        {
            ++it;
            continue;
        }
        auto& candidate = reload.Modules.try_emplace(*it, Module{*it}).first->second;
        reload.Failed = !PermitModule(candidate.Path, {}) || !LoadModule(m_Lua, candidate) || reload.Failed;
        it = candidate.Rejected ? changed.erase(it) : std::next(it);
    }

    // A module's candidate require visits candidate dependencies first, using
    // the new source's edges. Old edges only select the reverse closure.
    bool expanded = true;
    while (expanded && !reload.Failed)
    {
        expanded = false;
        for (const auto& [path, module] : m_Modules)
            if (!OwnsLiveFrameworkState(path) && !changed.contains(path) &&
                std::ranges::any_of(module.Dependencies, [&](const auto& dep) { return changed.contains(dep); }))
                expanded |= changed.insert(path).second;
    }
    for (const auto& path : changed)
        reload.Modules.try_emplace(path, Module{path});
    const auto entry = NormalizeModule(m_EntryModule, {});
    for (const auto& path : changed)
        if (!reload.Failed)
            reload.Failed = FindModule(m_Lua, path, {}, path == entry) == nullptr || reload.Failed;

    // Check the reverse closure too. Only the live thread can own the active loop.
    struct EntryCheck { Runtime& Owner; const Module* Candidate; bool Changed; };
    bool restart = false;
    if (const auto candidate = reload.Modules.find(entry); !reload.Failed && candidate != reload.Modules.end())
    {
        EntryCheck validation{*this, &candidate->second, false};
        reload.Failed = ProtectedCall(m_Lua, [](lua_State* state, void* context) {
            auto& args = *static_cast<EntryCheck*>(context);
            args.Owner.PushValidatedStepLoop(state, *args.Candidate);
            lua_getref(state, args.Owner.m_EntryRef);
            args.Changed = !lua_rawequal(state, -1, -2);
            lua_pop(state, 2);
        }, &validation, &reload.Error) != LUA_OK;
        if (!reload.Failed && validation.Changed)
        {
            restart = reload.Failed = true;
            reload.Error = entry + ": changing stepLoop requires a restart";
        }
    }

    if (!reload.Failed && !reload.LoadOrder.empty())
    {
        hook.Hook = "prepareReload";
        hook.Prepare = true;
        reload.Failed = !invoke();
        hook.Prepare = false;
    }
    // Never interrupt the commit/abort hooks after the transaction decision.
    if (!EndLoadWatchdog())
        reload.Failed = true;
    const bool committing = !reload.Failed && !reload.LoadOrder.empty();
    hook.Hook = committing ? "commitReload" : "abortReload";
    if (!invoke())
    {
        reload.Failed = true;
        if (committing)
        {
            hook.Hook = "abortReload";
            invoke();
        }
    }

    if (!reload.Failed && !reload.LoadOrder.empty())
    {
        m_Names->CommitCandidate(std::move(reload.Names));
        for (const auto& path : reload.LoadOrder)
        {
            auto& candidate = reload.Modules.find(path)->second;
            auto live = m_Modules.find(path);
            if (live != m_Modules.end())
            {
                if (!live->second.DebugLines.empty())
                {
                    struct Apply { Runtime& Owner; Module& Script; } apply{*this, live->second};
                    ProtectedCall(m_Lua, [](lua_State* state, void* context) {
                        auto& call = *static_cast<Apply*>(context);
                        lua_getref(state, call.Script.DebugClosure);
                        call.Owner.ApplyDebugBreakpoints(state, call.Script, -1, false);
                    }, &apply);
                }
                ReleaseModuleReferences(live->second);
                live->second = std::move(candidate);
                candidate.Reference = candidate.DebugClosure = LUA_NOREF;
            }
            else
                m_Modules.insert(reload.Modules.extract(path));
            if (m_DebuggerAttached)
            {
                struct Apply { Runtime& Owner; Module& Script; } apply{*this, m_Modules.find(path)->second};
                ProtectedCall(m_Lua, [](lua_State* state, void* context) {
                    auto& call = *static_cast<Apply*>(context);
                    lua_getref(state, call.Script.DebugClosure);
                    call.Owner.ApplyDebugBreakpoints(state, call.Script, -1, true);
                }, &apply);
            }
        }
        result.ReloadedModules = std::move(reload.LoadOrder);
    }
    for (auto& [path, candidate] : reload.Modules)
        ReleaseModuleReferences(candidate);
    m_Reload = nullptr;
    ResetGCBaseline();
    m_Phase = FramePhase::Idle;
    if (reload.Failed)
    {
        if (m_LastLimit != Resource::None)
        {
            const auto resource = m_LastLimit == Resource::VMBytes ? "VMBytes" :
                std::to_string(static_cast<unsigned>(m_LastLimit));
            result.Diagnostics.push_back("Candidate resource " + resource + " requested " + std::to_string(m_LastLimitValue));
        }
        result.MigratedEntities = 0;
        result.Diagnostics.push_back(LoadDiagnostic(m_HotReloadTimings));
        if (!reload.Error.empty())
            result.Diagnostics.push_back(std::move(reload.Error));
    }
    Usage(Resource::LoadedModules).Current = m_Modules.size() + (m_Config.EnableNumericEval ? m_NumericFormulaModules.size() : 0);
    Usage(Resource::Names).Current = m_Names->Count();
    m_LastLimit = Resource::None;
    m_LastLimitValue = 0;
    m_RejectedVmBytes = 0;
    if (restart) return finish(HotReloadStatus::RestartRequired);
    return finish(reload.Failed ? HotReloadStatus::Failed : HotReloadStatus::Ok);
}

std::vector<std::string> Runtime::GetLoadedProjectModules() const
{
    std::vector<std::string> paths;
    if (IsOwner())
        for (const auto& [path, module] : m_Modules)
            if (!path.starts_with("@luauflow/") && !path.starts_with("@luauflow-gen/"))
                paths.push_back(path);
    return paths;
}

bool Runtime::SetDebugOutputEnabled(bool enabled)
{
    if (!IsOwner() || m_InNumericEval || m_State != RuntimeState::Running || m_Phase != FramePhase::Idle)
        return false;
    if (enabled && m_Config.DeterministicExecution)
        return false;
    if (enabled == m_DebugOutputEnabled)
        return true;
    const auto facade = m_Modules.find("@luauflow/core");
    if (facade == m_Modules.end())
        return false;
    struct Update { int Reference; bool Enabled; } update{facade->second.Reference, enabled};
    if (ProtectedCall(m_Lua, [](lua_State* state, void* context) {
            const auto& value = *static_cast<const Update*>(context);
            lua_getref(state, value.Reference);
            lua_pushboolean(state, value.Enabled);
            lua_rawsetfield(state, -2, "DEBUG");
        }, &update) != LUA_OK)
        return false;
    m_DebugOutputEnabled = enabled;
    return true;
}

struct Runtime::DebugSnapshotCall
{
    int EntityModule;
    std::span<const std::uint64_t> Entities;
    std::vector<EntityDebugSnapshot>& Snapshots;
};

bool Runtime::GetEntityDebugSnapshots(std::span<const std::uint64_t> entities, std::vector<EntityDebugSnapshot>& snapshots)
{
    snapshots.clear();
    if (!IsOwner() || m_InNumericEval || m_State != RuntimeState::Running ||
        (m_Phase != FramePhase::Idle && m_Phase != FramePhase::Ready && m_Phase != FramePhase::Dispatching))
        return false;
    const auto entity = m_Modules.find("@luauflow/entity");
    if (entity == m_Modules.end() || entities.empty())
        return true;
    DebugSnapshotCall call{entity->second.Reference, entities, snapshots};
    const bool ok = ProtectedCall(m_Lua, ReadDebugSnapshots, &call) == LUA_OK;
    if (!ok)
        snapshots.clear();
    return ok;
}

void Runtime::ReadDebugSnapshots(lua_State* state, void* context)
{
    auto& call = *static_cast<DebugSnapshotCall*>(context);
    lua_getref(state, call.EntityModule);
    lua_rawgetfield(state, -1, "debugSnapshot");
    for (std::size_t i = 0; i < call.Entities.size(); ++i)
    {
        const auto id = call.Entities[i];
        lua_pushvalue(state, -1);
        lua_pushnumber(state, static_cast<double>(id));
        lua_call(state, 1, 6);
        const auto epoch = static_cast<std::uint16_t>(lua_tonumber(state, -4));
        if (epoch != 0)
        {
            auto& snapshot = call.Snapshots.emplace_back();
            snapshot.EntityId = id;
            snapshot.ActivePath = static_cast<NameId>(lua_tonumber(state, -6));
            snapshot.ActionToken = static_cast<std::uint32_t>(lua_tonumber(state, -5));
            snapshot.HostEpoch = epoch;
            snapshot.Faulted = lua_toboolean(state, -3) != 0;
            if (lua_type(state, -2) == LUA_TSTRING)
                snapshot.Error = lua_tostring(state, -2);
            if (lua_istable(state, -1))
            {
                auto& synced = snapshot.Presentation.emplace();
                const auto read = [state](const char* field) {
                    lua_rawgetfield(state, -1, field);
                    double value = 0;
                    const bool valid = ReadUInt(state, -1, 281474976710655.0, value);
                    lua_pop(state, 1);
                    return valid ? static_cast<std::uint64_t>(value) : 0;
                };
                synced.StateFlags = static_cast<std::uint32_t>(read("flags"));
                synced.Stance = static_cast<std::uint8_t>(read("stance"));
                synced.ActionId = static_cast<std::uint8_t>(read("actionId"));
                synced.ActionCounter = static_cast<std::uint8_t>(read("counter"));
                synced.LookAt.Raw = read("lookAt");
            }
        }
        lua_pop(state, 6);
    }
}

bool Runtime::ReadDebugPosition(std::string_view query, std::uint64_t entityId, Vec3f& outPosition)
{
    if (!GetOutboundView().Data || m_InNumericEval || m_Config.DeterministicExecution ||
        m_Handles.ResolveById(entityId).Handle.IsZero())
        return false;
    const auto entry = std::ranges::find_if(m_Queries, [&](const auto& native) {
        return query == native.Name && std::string_view(native.Signature) == "(handle: number) -> vector?";
    });
    if (entry == m_Queries.end())
        return false;
    struct Query { Runtime& Owner; const NativeFnMeta& Entry; std::uint64_t Id; Vec3f& Position; bool Found = false; };
    Query read{*this, *entry, entityId, outPosition};
    return ProtectedCall(m_Lua, [](lua_State* state, void* context) {
        auto& call = *static_cast<Query*>(context);
        lua_pushnumber(state, static_cast<double>(call.Id));
        lua_replace(state, 1);
        if (call.Entry.Function(state, call.Owner, call.Entry.UserData) == 1 && lua_type(state, -1) == LUA_TVECTOR)
        {
            const auto* xyz = lua_tovector(state, -1);
            call.Position = {xyz[0], xyz[1], xyz[2]};
            call.Found = true;
        }
    }, &read) == LUA_OK && read.Found;
}

std::uint64_t Runtime::GetDebugGhostDrops()
{
    if (!GetOutboundView().Data || m_InNumericEval)
        return 0;
    const auto debug = m_Modules.find("@luauflow/debug");
    if (debug == m_Modules.end())
        return m_Stats.GhostDrops;
    struct Read { int Reference; double Count = 0; } read{debug->second.Reference};
    ProtectedCall(m_Lua, [](lua_State* state, void* context) {
        auto& call = *static_cast<Read*>(context);
        lua_getref(state, call.Reference);
        lua_rawgetfield(state, -1, "ghostEventsDropped");
        if (!ReadUInt(state, -1, 9007199254740992.0, call.Count))
            call.Count = 0;
    }, &read);
    return m_Stats.GhostDrops + static_cast<std::uint64_t>(read.Count);
}

void Runtime::LoadEntry(lua_State* state, void* context)
{
    auto& runtime = *static_cast<Runtime*>(context);
    auto* module = runtime.FindModule(state, runtime.m_EntryModule, {}, true);
    if (!module)
        luaL_error(state, "Cannot load entry module %s", runtime.m_EntryModule.c_str());
    runtime.PushValidatedStepLoop(state, *module);
    runtime.m_EntryRef = lua_ref(state, -1);
    lua_pop(state, 1);
}

void Runtime::PushValidatedStepLoop(lua_State* state, const Module& module)
{
    lua_getref(state, module.Reference);
    if (!lua_istable(state, -1))
        luaL_error(state, "Entry must return a table with stepLoop and schemaHashes");
    lua_pushliteral(state, "schemaHashes");
    lua_rawget(state, -2);
    VerifyModuleHashes(state, -1);
    lua_pop(state, 1);
    lua_pushliteral(state, "stepLoop");
    lua_rawget(state, -2);
    if (!lua_isfunction(state, -1))
        luaL_error(state, "Entry module must return a stepLoop function");
    lua_remove(state, -2);
}

void Runtime::CreateStepThread(lua_State* state, void* context)
{
    auto& runtime = *static_cast<Runtime*>(context);
    lua_State* thread = lua_newthread(state);
    runtime.m_StepThreadRef = lua_ref(state, -1);
    lua_pop(state, 1);
    if (runtime.ProtectedCall(thread, [](lua_State* step, void*) { luaL_sandboxthread(step); }, nullptr) != LUA_OK)
        luaL_error(state, "Could not sandbox StepThread");
    lua_getref(thread, runtime.m_EntryRef);
    const int status = lua_resume(thread, nullptr, 0);
    if (status != LUA_YIELD)
    {
        if (status == LUA_ERRMEM)
            runtime.RecordVmLimit();
        runtime.Log(LogLevel::Error, ErrorText(thread));
        luaL_error(state, "StepThread did not yield at the prewarm boundary");
    }
    lua_settop(thread, 0);
    runtime.m_StepThread = thread;
    // The registry keeps the boot function alive for identity checks until lua_close.
}

struct Runtime::BuiltinBinding
{
    BuiltinFnType Type;
    lua_CFunction Function;
};

std::span<const Runtime::BuiltinBinding> Runtime::BuiltinBindings()
{
    using Group = BuiltinFnGroup;
    static constexpr BuiltinBinding bindings[] = {
        {{Group::Global, "actionId", "(nameId: number) -> number", true}, ActionId},
        {{Group::Native, "growOutbound", "(cursor: number, required: number) -> (buffer?, number)"}, GrowOutbound},
        {{Group::Native, "internName", "(name: string) -> number"}, InternNameNative},
        {{Group::Native, "isDenseArray", "(value: any) -> boolean"}, IsDenseArray},
        {{Group::Native, "moduleScope", "() -> (string?, boolean)"}, ModuleScope},
        {{Group::Native, "resolveHandleInfo", "(id: number) -> (any, number)"}, ResolveHandleInfo},
        {{Group::Native, "now", "() -> number", true}, Now},
        {{Group::Native, "actionId", "(nameId: number) -> number", true}, ActionId},
        {{Group::Deterministic, "fx_add", "(a: number, b: number) -> number"}, FixedBinary<det::FixedAdd>},
        {{Group::Deterministic, "fx_sub", "(a: number, b: number) -> number"}, FixedBinary<det::FixedSub>},
        {{Group::Deterministic, "fx_mul", "(a: number, b: number) -> number"}, FixedBinary<det::FixedMul>},
        {{Group::Deterministic, "fx_div", "(a: number, b: number) -> number"}, FixedBinary<det::FixedDiv>},
        {{Group::Deterministic, "fx_sqrt", "(value: number) -> number"}, FixedRoot},
        {{Group::Deterministic, "fx_sin", "(value: number) -> number"}, FixedTrig<det::FixedSin>},
        {{Group::Deterministic, "fx_cos", "(value: number) -> number"}, FixedTrig<det::FixedCos>},
        {{Group::Deterministic, "fx_atan2", "(y: number, x: number) -> number"}, FixedAngle},
        {{Group::Deterministic, "rand", "(entityHandle: any?) -> number"}, DetRand},
        {{Group::Deterministic, "randRange", "(first: number, last: number, entityHandle: any?) -> number"}, DetRandRange},
        {{Group::Deterministic, "frame", "() -> number"}, DetFrame},
        {{Group::Deterministic, "dt", "() -> number"}, DetDt},
    };
    return bindings;
}

std::vector<BuiltinFnType> Runtime::GetBuiltinFnTypes()
{
    std::vector<BuiltinFnType> types;
    types.reserve(BuiltinBindings().size());
    for (const auto& binding : BuiltinBindings())
        types.push_back(binding.Type);
    return types;
}

void Runtime::InstallBindings(lua_State* state, Runtime& runtime)
{
    lua_pushnil(state);
    lua_pushcclosure(state, Require, "require", 1);
    lua_setglobal(state, "require");

    const auto install = [state, &runtime](BuiltinFnGroup group) {
        for (const auto& binding : BuiltinBindings())
            if (binding.Type.Group == group && (!binding.Type.RequiresActionCatalog || runtime.m_Config.ActionCatalog))
            {
                lua_pushcfunction(state, binding.Function, binding.Type.Name);
                lua_setfield(state, -2, binding.Type.Name);
            }
    };
    lua_newtable(state);
    install(BuiltinFnGroup::Global);
    lua_newtable(state);
    install(BuiltinFnGroup::Native);
    lua_pushinteger(state, DriverVersion);
    lua_setfield(state, -2, "driverVersion");
    if (!runtime.m_Config.DeterministicExecution)
    {
        lua_pushcfunction(state, ResetFlatPayload, "resetFlatPayload");
        lua_setfield(state, -2, "resetFlatPayload");
        lua_pushcfunction(state, PreflightInbound, "preflightInbound");
        lua_setfield(state, -2, "preflightInbound");
        lua_pushcfunction(state, BindMappingDriver, "bindMappingDriver");
        lua_setfield(state, -2, "bindMappingDriver");
        lua_pushcfunction(state, BindBatchDriver, "bindBatchDriver");
        lua_setfield(state, -2, "bindBatchDriver");
    }
    if (runtime.m_Config.Trace && !runtime.m_Config.DeterministicExecution)
    {
        lua_pushcfunction(state, TraceMarker, "traceMarker");
        lua_setfield(state, -2, "traceMarker");
    }
    lua_setreadonly(state, -1, true);
    lua_setfield(state, -2, "native");

    lua_newtable(state);
    for (auto& query : runtime.m_Queries)
        if ((!runtime.m_Config.DeterministicExecution || query.Deterministic) &&
            (!runtime.m_Policy.RestrictQueries || std::binary_search(runtime.m_AllowedQueries.begin(),
                runtime.m_AllowedQueries.end(), query.Name)))
        {
            lua_pushlightuserdata(state, &query);
            lua_pushcclosure(state, InvokeQuery, query.Name, 1);
            lua_setfield(state, -2, query.Name);
        }
    lua_setreadonly(state, -1, true);
    lua_setfield(state, -2, "query");
    if (runtime.m_Config.DeterministicExecution)
    {
        lua_createtable(state, 0, 12);
        install(BuiltinFnGroup::Deterministic);
        lua_setreadonly(state, -1, true);
        lua_setfield(state, -2, "det");
    }

    lua_newtable(state);
    for (std::size_t i = 0; i < runtime.m_Schema.GetModuleCount(); ++i)
    {
        const auto module = runtime.m_Schema.GetModule(i);
        lua_pushlstring(state, module.Name.data(), module.Name.size());
        lua_rawseti(state, -2, static_cast<int>(i + 1));
    }
    lua_setreadonly(state, -1, true);
    lua_setfield(state, -2, "enabledModules");
    lua_setreadonly(state, -1, true);
    lua_setglobal(state, "LF");
}

int Runtime::InvokeQuery(lua_State* state)
{
    if (FromVm(state).m_Reload)
        luaL_error(state, "Host queries are unavailable during hot reload initialization");
    const auto* query = static_cast<const NativeFnMeta*>(lua_touserdata(state, lua_upvalueindex(1)));
    auto& runtime = FromVm(state);
    if (runtime.m_Phase == FramePhase::Preparing &&
        !runtime.Account(Resource::Queries, runtime.Usage(Resource::Queries).Current + 1,
            runtime.m_Policy.Limits.MaxQueriesPerStep))
        luaL_error(state, "Query budget exceeded");
    return query->Function(state, runtime, query->UserData);
}

int Runtime::PreflightInbound(lua_State* state)
{
    auto& rt = FromVm(state);
    if (state != rt.m_StepThread || rt.m_Phase != FramePhase::Preparing || !rt.m_Inbound)
        return 0;
    const auto frame = rt.m_Inbound->Front();
    std::size_t capacity = 0;
    const auto* data = lua_tobuffer(state, 1, &capacity);
    // A mock or a copied frame must always go through the full Luau validator.
    if (!data || data != frame.Data)
        return 0;
    rt.m_InboundChecked = false;
    if (capacity < frame.Size || frame.Size < sizeof(FrameHeader))
        luaL_error(state, "Truncated inbound frame");
    const auto header = ReadUnaligned<FrameHeader>(frame.Data);
    const auto hash = rt.m_Schema.GetCombinedHash();
    if (header.Magic != FrameHeader::ExpectedMagic || header.WireVersion != FrameHeader::ExpectedWireVersion ||
        (header.Flags & FrameHeader::DirectionFlag) != 0 || header.Reserved ||
        header.SchemaHashLo != static_cast<std::uint32_t>(hash) || header.SchemaHashHi != (hash >> 32) ||
        header.FrameIndex != rt.m_FrameIndex || header.PayloadBytes != frame.Size - sizeof(FrameHeader) ||
        header.MessageCount > header.PayloadBytes / sizeof(MessageHeader))
        luaL_error(state, "Invalid inbound frame");
    std::size_t offset = sizeof(FrameHeader);
    const MessageMeta* meta = nullptr;
    for (std::uint32_t i = 0; i < header.MessageCount; ++i)
    {
        if (frame.Size - offset < sizeof(MessageHeader))
            luaL_error(state, "Truncated inbound message");
        const auto message = ReadUnaligned<MessageHeader>(frame.Data + offset);
        offset += sizeof(MessageHeader);
        if (!meta || meta->MessageId != message.MessageId)
            meta = rt.m_Schema.FindMessageMeta(message.MessageId);
        if (message.PayloadSize > frame.Size - offset || !meta || meta->Dir != BufferDir::Inbound ||
            !meta->AcceptsPayload(frame.Data + offset, message.PayloadSize))
            luaL_error(state, "Invalid inbound payload");
        offset += message.PayloadSize;
    }
    if (offset != frame.Size)
        luaL_error(state, "Trailing inbound frame bytes");
    rt.m_InboundChecked = true;
    lua_pushboolean(state, true);
    return 1;
}

namespace
{
constexpr int MappingTag = LUA_UTAG_LIMIT - 1;

struct MapProgram
{
    const MessageMeta* Input;
    const MessageMeta* Output;
    std::uint64_t RuntimeId;
};

enum class RowOp : std::uint8_t { Copy, Handle, Boolean, Add, Constant };

struct RowField
{
    std::uint16_t Read = 0, Write = 0, Width = 0;
    RowOp Op = RowOp::Copy;
    std::uint64_t Value = 0;
};

static_assert(std::is_trivially_destructible_v<RowField> && alignof(MapProgram) >= alignof(RowField));

bool MatchField(lua_State* state, const char* key, std::string_view expected)
{
    lua_rawgetfield(state, -1, key);
    std::size_t length = 0;
    const auto* text = lua_type(state, -1) == LUA_TSTRING ? lua_tolstring(state, -1, &length) : nullptr;
    const bool equal = text && std::string_view(text, length) == expected;
    lua_pop(state, 1);
    return equal;
}

bool EncodeConstant(lua_State* state, const MapField& field, std::uint64_t& value)
{
    const auto kind = field.Kind;
    if (kind == "bool")
    {
        if (!lua_isboolean(state, -1)) return false;
        value = lua_toboolean(state, -1) != 0;
        return true;
    }
    if (lua_type(state, -1) != LUA_TNUMBER) return false;
    const auto number = lua_tonumber(state, -1);
    if (!std::isfinite(number)) return false;
    if (kind == "f64")
    {
        value = std::bit_cast<std::uint64_t>(number);
        return true;
    }
    if (kind == "f32")
    {
        if (std::abs(number) > (std::numeric_limits<float>::max)()) return false;
        value = std::bit_cast<std::uint32_t>(static_cast<float>(number));
        return true;
    }
    if (std::trunc(number) != number) return false;
    if (kind == "fixed")
    {
        if (std::abs(number) > 9007199254740992.0) return false;
    }
    else if (kind == "handle")
    {
        if (number < (field.Required ? 1 : 0) || number > static_cast<double>(Handle::EntityIdMask)) return false;
    }
    else
    {
        const auto range = std::uint64_t{1} << (field.Width * 8);
        const auto half = static_cast<double>(range / 2);
        if (kind.starts_with('i') ? number < -half || number >= half : number < 0 || number >= static_cast<double>(range))
            return false;
    }
    value = static_cast<std::uint64_t>(static_cast<std::int64_t>(number));
    return true;
}

bool WriteMappedRow(const RowField* ops, std::size_t count, const std::uint8_t* src, std::uint8_t* dst)
{
    for (std::size_t i = 0; i < count; ++i)
    {
        const auto& op = ops[i];
        auto* field = dst + op.Write;
        const auto* in = src + op.Read;
        if (op.Op == RowOp::Handle)
        {
            const auto id = WireLoad<Handle>(in).GetEntityId();
            std::memcpy(field, &id, 8);
        }
        else if (op.Op == RowOp::Boolean)
            *field = *in != 0 ? 1 : 0;
        else if (op.Op == RowOp::Add)
        {
            const auto n = WireLoad<std::int32_t>(in) + std::bit_cast<std::int64_t>(op.Value);
            if (n < INT32_MIN || n > INT32_MAX) return false;
            const auto v = static_cast<std::int32_t>(n);
            std::memcpy(field, &v, 4);
        }
        else
        {
            if (op.Op == RowOp::Constant) in = reinterpret_cast<const std::uint8_t*>(&op.Value);
            switch (op.Width)
            {
            case 1: *field = *in; break;
            case 2: std::memcpy(field, in, 2); break;
            case 4: std::memcpy(field, in, 4); break;
            case 8: std::memcpy(field, in, 8); break;
            default: return false;
            }
        }
    }
    return true;
}
}

int Runtime::BindMappingDriver(lua_State* state)
{
    const auto& rt = FromVm(state);
    if (!rt.m_ExecutingModule || rt.m_ExecutingModule->Path != "@luauflow/inbound" ||
        rt.m_State != RuntimeState::Booting || !lua_istable(state, 1))
        return 0;
    lua_pushcfunction(state, CompileMapping, "compileMapping");
    lua_pushvalue(state, 1);
    lua_pushcclosure(state, RunMapping, "runMapping", 1);
    return 2;
}

int Runtime::CompileMapping(lua_State* state)
{
    const auto& rt = FromVm(state);
    double from = 0, to = 0;
    if (!ReadUInt(state, 1, UINT16_MAX, from) || !ReadUInt(state, 2, UINT16_MAX, to) || !lua_istable(state, 3))
        luaL_error(state, "Invalid mapping declaration");
    const auto* input = rt.m_Schema.FindMessageMeta(static_cast<std::uint16_t>(from));
    const auto* output = rt.m_Schema.FindMessageMeta(static_cast<std::uint16_t>(to));
    if (!input || !output || input->MapFields.empty() || output->MapFields.empty() ||
        input->Dir != BufferDir::Inbound || output->Dir != BufferDir::Outbound ||
        input->HasAsyncToken || output->HasAsyncToken ||
        static_cast<std::size_t>(lua_objlen(state, 3)) != output->MapFields.size())
        luaL_error(state, "Incompatible native mapping metadata");

    // GC owns each program. Rejected reloads release candidates without touching active plans.
    auto* memory = lua_newuserdatatagged(state, sizeof(MapProgram) + output->MapFields.size() * sizeof(RowField), MappingTag);
    auto* program = new (memory) MapProgram{input, output, rt.m_RuntimeId};
    auto* ops = reinterpret_cast<RowField*>(program + 1);
    for (std::size_t i = 0; i < output->MapFields.size(); ++i)
    {
        lua_rawgeti(state, 3, static_cast<int>(i + 1));
        if (!lua_istable(state, -1)) luaL_error(state, "Missing mapping operation");
        auto& op = *new (ops + i) RowField{};
        const auto& dst = output->MapFields[i];
        if (!MatchField(state, "target", dst.Name) || !MatchField(state, "kind", dst.Kind))
            luaL_error(state, "Mismatched native mapping destination");
        op.Write = dst.Offset;
        op.Width = dst.Width;
        lua_rawgetfield(state, -1, "index");
        double index = 0;
        if (!ReadUInt(state, -1, static_cast<double>(input->MapFields.size()), index))
            luaL_error(state, "Invalid mapping input index");
        lua_pop(state, 1);
        if (index == 0)
        {
            op.Op = RowOp::Constant;
            lua_rawgetfield(state, -1, "constant");
            if (!EncodeConstant(state, dst, op.Value)) luaL_error(state, "Invalid mapping constant");
        }
        else
        {
            const auto& src = input->MapFields[static_cast<std::size_t>(index) - 1];
            if (!MatchField(state, "source", src.Name) || src.Kind != dst.Kind || src.Width != dst.Width || (dst.Required && !src.Required))
                luaL_error(state, "Incompatible mapping input");
            op.Read = src.Offset;
            if (src.Kind == "handle") op.Op = RowOp::Handle;
            if (src.Kind == "bool") op.Op = RowOp::Boolean;
            lua_rawgetfield(state, -1, "delta");
            if (!lua_isnil(state, -1))
            {
                const auto delta = lua_tonumber(state, -1);
                if (src.Kind != "i32" || lua_type(state, -1) != LUA_TNUMBER || std::abs(delta) > 2147483648.0 ||
                    std::trunc(delta) != delta)
                    luaL_error(state, "Invalid mapping arithmetic");
                op.Op = RowOp::Add;
                op.Value = static_cast<std::uint64_t>(static_cast<std::int64_t>(delta));
            }
        }
        lua_pop(state, 2);
    }
    return 1;
}

int Runtime::RunMapping(lua_State* state)
{
    auto& rt = FromVm(state);
    auto* program = static_cast<const MapProgram*>(lua_touserdatatagged(state, 1, MappingTag));
    if (!program || program->RuntimeId != rt.m_RuntimeId || !rt.m_InboundChecked ||
        state != rt.m_StepThread || rt.m_Phase != FramePhase::Preparing ||
        rt.m_State != RuntimeState::Running || rt.m_Batch.View || rt.m_DebuggerAttached)
        return 0;

    const auto frame = rt.m_Inbound->Front();
    const auto& in = *program->Input;
    const auto& out = *program->Output;
    const std::size_t readStride = sizeof(MessageHeader) + in.PrefixSize;
    const std::size_t writeStride = sizeof(MessageHeader) + out.PrefixSize;
    std::size_t size = 0;
    double first = 0, remaining = 0, epoch = 0;
    if (lua_tobuffer(state, 2, &size) != frame.Data || size < frame.Size ||
        !ReadUInt(state, 3, UINT32_MAX, first) || first < sizeof(FrameHeader) ||
        first + static_cast<double>(readStride) > frame.Size ||
        !ReadUInt(state, 4, UINT32_MAX, remaining) || remaining == 0 ||
        !ReadUInt(state, 6, UINT16_MAX, epoch))
        return 0;
    const auto start = static_cast<std::size_t>(first);
    const auto head = WireLoad<MessageHeader>(frame.Data + start);
    const auto target = head.GetTarget().GetEntityId();
    if (head.MessageId != in.MessageId || head.PayloadSize != in.PrefixSize || target != ReadEntityId(state, 5))
        return 0;
    const auto subject = rt.m_Handles.ResolveById(target);
    if (subject.Handle.IsZero() || subject.HostEpoch != epoch ||
        (head.GetTarget().Raw > Handle::EntityIdMask && head.GetTarget() != subject.Handle))
        return 0;

    constexpr int writer = lua_upvalueindex(1);
    auto& storage = rt.m_Outbound->Storage();
    if (lua_getreadonly(state, writer)) return 0;
    lua_rawgetfield(state, writer, "buf");
    lua_rawgetfield(state, writer, "cursor");
    lua_rawgetfield(state, writer, "count");
    lua_rawgetfield(state, writer, "cap");
    std::size_t capacity = 0;
    double cursor = 0, existing = 0, declared = 0;
    if (lua_tobuffer(state, -4, &capacity) != storage.Data() || capacity != storage.Capacity() ||
        !ReadUInt(state, -3, UINT32_MAX, cursor) || cursor < sizeof(FrameHeader) || cursor > capacity ||
        !ReadUInt(state, -2, UINT32_MAX - 256, existing) ||
        existing * sizeof(MessageHeader) > cursor - sizeof(FrameHeader) ||
        !ReadUInt(state, -1, UINT32_MAX, declared) || declared != capacity)
        return 0;
    lua_pop(state, 4);

    // No calls into script inside this loop. Return to the VM for interruption
    // and renewed state/epoch checks after at most 256 rows (or 64 KiB of fields).
    const auto limit = (std::min)({static_cast<std::size_t>(remaining), std::size_t{256},
        (frame.Size - start) / readStride, (std::max)(std::size_t{1}, 65536 / writeStride)});
    const MessageHeader header{out.MessageId, out.PrefixSize,
        static_cast<std::uint32_t>(target), static_cast<std::uint32_t>(target >> 32)};
    const auto* ops = reinterpret_cast<const RowField*>(program + 1);
    const auto* src = frame.Data + start;
    auto offset = static_cast<std::size_t>(cursor);
    std::uint32_t done = 0;
    bool failed = false;
    while (done < limit && std::memcmp(src, &head, sizeof(head)) == 0)
    {
        if (offset > storage.MaxBufferBytes() || writeStride > storage.MaxBufferBytes() - offset)
        {
            ++rt.m_Stats.OverflowCount;
            failed = true;
            break;
        }
        if (offset + writeStride > capacity)
        {
            const auto status = storage.GrowWithLuau(state, offset, offset + writeStride, true);
            if (status != BufferStatus::Ok)
            {
                if (status == BufferStatus::Overflow) ++rt.m_Stats.OverflowCount;
                failed = true;
                break;
            }
            lua_rawsetfield(state, writer, "buf");
            capacity = storage.Capacity();
            lua_pushnumber(state, static_cast<double>(capacity));
            lua_rawsetfield(state, writer, "cap");
        }
        auto* dst = storage.Data() + offset;
        if (!WriteMappedRow(ops, out.MapFields.size(), src + sizeof(head), dst + sizeof(header)))
        {
            failed = true;
            break;
        }
        std::memcpy(dst, &header, sizeof(header));
        offset += writeStride;
        ++done;
        src += readStride;
    }
    // Publish the committed prefix even on failure. The normal frame finalizer
    // still enforces outbound quotas, authorization, handle resolution and tickets.
    lua_pushnumber(state, static_cast<double>(offset));
    lua_rawsetfield(state, writer, "cursor");
    lua_pushnumber(state, existing + done);
    lua_rawsetfield(state, writer, "count");
    rt.m_Stats.NativeMappedRows += done;
    lua_pushinteger(state, static_cast<int>(done) + (failed ? 1 : 0));
    lua_pushboolean(state, failed);
    return 2;
}

// Capture the dispatcher and its private row reader once. Scripts that import
// the public host facade cannot mint views or point them at an arbitrary buffer.
int Runtime::BindBatchDriver(lua_State* state)
{
    const auto& rt = FromVm(state);
    if (!rt.m_ExecutingModule || rt.m_ExecutingModule->Path != "@luauflow/inbound" ||
        rt.m_State != RuntimeState::Booting || !lua_isfunction(state, 1) || !lua_istable(state, 2))
        return 0;
    lua_newtable(state);
    lua_pushvalue(state, 1);
    lua_pushcclosure(state, BatchRead, "batch.read", 1);
    lua_pushvalue(state, 2);
    lua_pushcclosure(state, BatchForward, "batch.forward", 1);
    lua_pushcclosure(state, BatchIndex, "batch.__index", 2);
    lua_setfield(state, -2, "__index");
    lua_pushboolean(state, false);
    lua_setfield(state, -2, "__metatable");
    lua_setreadonly(state, -1, true);
    lua_pushcclosure(state, RunBatch, "dispatchBatch", 1);
    return 1;
}

int Runtime::RunBatch(lua_State* state)
{
    auto& rt = FromVm(state);
    if (!rt.m_InboundChecked || rt.m_Phase != FramePhase::Preparing || state != rt.m_StepThread ||
        rt.m_State != RuntimeState::Running || rt.m_Batch.View || rt.m_DebuggerAttached)
        return 0;
    // Arguments: sealed frame, byte cursor, remaining messages, context,
    // handler, current epoch, expected message id, expected entity id.
    const auto frame = rt.m_Inbound->Front();
    std::size_t capacity = 0;
    double cursor = 0, remaining = 0, epoch = 0, messageId = 0;
    if (lua_tobuffer(state, 1, &capacity) != frame.Data || capacity < frame.Size ||
        !ReadUInt(state, 2, UINT32_MAX, cursor) || cursor < sizeof(FrameHeader) ||
        cursor + sizeof(MessageHeader) > frame.Size || !ReadUInt(state, 3, UINT32_MAX, remaining) ||
        remaining < 2 || !lua_istable(state, 4) || !lua_isfunction(state, 5) ||
        !ReadUInt(state, 6, UINT16_MAX, epoch) || !ReadUInt(state, 7, UINT16_MAX, messageId))
        return 0;
    const auto first = static_cast<std::uint32_t>(cursor);
    const auto header = ReadUnaligned<MessageHeader>(frame.Data + first);
    const auto* meta = rt.m_Schema.FindMessageMeta(header.MessageId);
    if (!meta || meta->Dir != BufferDir::Inbound || meta->BatchLayout.empty() || meta->HasAsyncToken ||
        header.MessageId != messageId || header.PayloadSize != meta->PrefixSize ||
        header.GetTarget().GetEntityId() != ReadEntityId(state, 8))
        return 0;
    const auto subject = rt.m_Handles.ResolveById(header.GetTarget().GetEntityId());
    if (subject.Handle.IsZero() || subject.HostEpoch != epoch ||
        (header.GetTarget().Raw > Handle::EntityIdMask && subject.Handle != header.GetTarget()))
        return 0;
    const auto stride = sizeof(MessageHeader) + header.PayloadSize;
    const auto limit = (std::min)(static_cast<std::uint32_t>(remaining), 256u);
    std::uint32_t count = 0;
    auto pos = static_cast<std::size_t>(first);
    while (count < limit && stride <= frame.Size - pos)
    {
        const auto next = ReadUnaligned<MessageHeader>(frame.Data + pos);
        if (next.MessageId != header.MessageId || next.PayloadSize != header.PayloadSize ||
            next.GetTarget() != header.GetTarget())
            break;
        pos += stride;
        ++count;
    }
    if (count < 2) return 0;

    // A value token is unique in this VM and never reused. A table or a
    // userdata per callback would keep allocating GC pages at high throughput.
    // Luau shares the lightuserdata metatable, so borrow it only for the
    // non-yieldable call. Respect any existing host metatable by falling back.
    if (rt.m_BatchSequence == UINTPTR_MAX) return 0;
    auto* view = reinterpret_cast<void*>(static_cast<std::uintptr_t>(++rt.m_BatchSequence));
    lua_pushlightuserdatatagged(state, view, BatchTag);
    const int borrow = lua_gettop(state);
    if (lua_getmetatable(state, borrow)) return 0;
    lua_pushvalue(state, 5);
    lua_pushvalue(state, 4);
    lua_pushvalue(state, borrow);
    lua_pushvalue(state, lua_upvalueindex(1));
    lua_setmetatable(state, borrow);
    const auto rejected = rt.Usage(Resource::VMBytes).Rejections;
    rt.m_Batch = {view, meta, rt.m_RuntimeId, rt.m_FrameIndex, first, count, subject.Handle};
    const int status = lua_pcall(state, 2, 1, 0);
    rt.m_Batch = {};
    lua_pushnil(state);
    lua_setmetatable(state, borrow);
    if (status == LUA_ERRMEM)
    {
        if (rt.m_RejectedVmBytes && rt.Usage(Resource::VMBytes).Rejections != rejected)
        {
            rt.RecordVmLimit();
            rt.Fault("Batch callback exceeded VM memory limit", FaultKind::ResourceLimit, Resource::VMBytes);
        }
        else
            rt.Fault("Out of memory in batch callback");
        lua_error(state);
    }
    lua_pushnumber(state, count);
    lua_pushboolean(state, status == LUA_OK);
    lua_pushvalue(state, -3);
    return 3;
}

Runtime& Runtime::RequireBatch(lua_State* state)
{
    auto& rt = FromVm(state);
    const auto& batch = rt.m_Batch;
    if (!batch.View || rt.m_StepThread != state || rt.m_Phase != FramePhase::Preparing ||
        rt.m_State != RuntimeState::Running || batch.RuntimeId != rt.m_RuntimeId ||
        batch.Frame != rt.m_FrameIndex || lua_tolightuserdatatagged(state, 1, BatchTag) != batch.View ||
        reinterpret_cast<std::uintptr_t>(batch.View) != rt.m_BatchSequence)
        luaL_error(state, "Expired or foreign LuauFlow batch");
    return rt;
}

int Runtime::BatchIndex(lua_State* state)
{
    const auto& batch = RequireBatch(state).m_Batch;
    std::size_t size = 0;
    const auto* value = luaL_checklstring(state, 2, &size);
    const std::string_view key(value, size);
    if (key == "count") lua_pushnumber(state, batch.Count);
    else if (key == "read") lua_pushvalue(state, lua_upvalueindex(1));
    else if (key == "forward") lua_pushvalue(state, lua_upvalueindex(2));
    else return 0;
    return 1;
}

int Runtime::BatchRead(lua_State* state)
{
    auto& rt = RequireBatch(state);
    const auto& batch = rt.m_Batch;
    double row = 0;
    if (!ReadUInt(state, 2, batch.Count, row) || !row || !lua_istable(state, 3) ||
        lua_getreadonly(state, 3) || lua_getmetatable(state, 3))
        luaL_error(state, "Invalid batch row or payload storage");
    const auto stride = sizeof(MessageHeader) + batch.Meta->PrefixSize;
    lua_pushvalue(state, lua_upvalueindex(1));
    lua_pushnumber(state, batch.Meta->MessageId);
    if (!rt.m_Inbound->FrontStorage().PushLuauBuffer(state))
        luaL_error(state, "Unavailable batch frame");
    lua_pushnumber(state, static_cast<double>(batch.First + sizeof(MessageHeader) +
        (static_cast<std::size_t>(row) - 1) * stride));
    lua_pushnumber(state, batch.Meta->PrefixSize);
    lua_pushvalue(state, 3);
    lua_call(state, 5, 1);
    return 1;
}

int Runtime::BatchForward(lua_State* state)
{
    auto& rt = RequireBatch(state);
    const auto& batch = rt.m_Batch;
    const auto fail = [](lua_State* s) { lua_pushboolean(s, false); return 1; };
    double id = 0;
    if (!ReadUInt(state, 2, UINT16_MAX, id)) return fail(state);
    const auto* out = rt.m_Schema.FindMessageMeta(static_cast<std::uint16_t>(id));
    if (!out || out->Dir != BufferDir::Outbound || out->HasAsyncToken ||
        out->PrefixSize != batch.Meta->PrefixSize || out->BatchLayout != batch.Meta->BatchLayout ||
        out->MessageId == gen::Core::CancelAction::MessageId || out->MessageId == gen::Core::RequestDespawn::MessageId ||
        out->MessageId == gen::Core::DebugStateChanged::MessageId || out->MessageId == gen::Core::DebugLog::MessageId)
        return fail(state);

    constexpr int writer = lua_upvalueindex(1);
    auto& storage = rt.m_Outbound->Storage();
    if (lua_getreadonly(state, writer)) return fail(state);
    lua_rawgetfield(state, writer, "buf");
    lua_rawgetfield(state, writer, "cursor");
    lua_rawgetfield(state, writer, "count");
    lua_rawgetfield(state, writer, "cap");
    std::size_t capacity = 0;
    double cursor = 0, existing = 0, declared = 0;
    if (lua_tobuffer(state, -4, &capacity) != storage.Data() || capacity != storage.Capacity() ||
        !ReadUInt(state, -3, UINT32_MAX, cursor) || cursor < sizeof(FrameHeader) || cursor > capacity ||
        !ReadUInt(state, -2, UINT32_MAX - batch.Count, existing) ||
        existing * sizeof(MessageHeader) > cursor - sizeof(FrameHeader) ||
        !ReadUInt(state, -1, UINT32_MAX, declared) || declared != capacity)
        return fail(state);
    lua_pop(state, 4);
    const auto nextCount = static_cast<std::uint32_t>(existing) + batch.Count;
    const auto quota = rt.m_Policy.Limits.MaxOutboundMessagesPerStep;
    if (quota && nextCount > quota)
    {
        rt.Account(Resource::Outbound, nextCount, quota);
        return fail(state);
    }
    const auto offset = static_cast<std::size_t>(cursor);
    const auto stride = sizeof(MessageHeader) + out->PrefixSize;
    const auto bytes = stride * batch.Count;
    if (offset > storage.MaxBufferBytes() || bytes > storage.MaxBufferBytes() - offset)
    {
        ++rt.m_Stats.OverflowCount;
        return fail(state);
    }
    const auto required = offset + bytes;
    if (required > capacity)
    {
        const auto status = storage.GrowWithLuau(state, offset, required, true);
        if (status != BufferStatus::Ok)
        {
            if (status == BufferStatus::Overflow) ++rt.m_Stats.OverflowCount;
            return fail(state);
        }
        // The four writer keys were interned and verified before the reserve.
        lua_rawsetfield(state, writer, "buf");
        lua_pushnumber(state, static_cast<double>(storage.Capacity()));
        lua_rawsetfield(state, writer, "cap");
    }
    const auto* src = rt.m_Inbound->Front().Data + batch.First;
    auto* dst = storage.Data() + offset;
    const auto target = batch.Target.GetEntityId();
    const MessageHeader header{out->MessageId, out->PrefixSize,
        static_cast<std::uint32_t>(target), static_cast<std::uint32_t>(target >> 32)};
    // The lease covers contiguous rows with the same stride. Inbound and
    // outbound have distinct storage. Publish only after rewriting all headers
    // and normalizing every handle in the reserved destination.
    std::memcpy(dst, src, bytes);
    for (std::uint32_t i = 0; i < batch.Count; ++i, dst += stride)
    {
        std::memcpy(dst, &header, sizeof(header));
        auto* payload = dst + sizeof(header);
        struct Destination { std::uint8_t* Data; std::uint16_t Size; } destination{payload, out->PrefixSize};
        if (out->VisitHandles && !out->VisitHandles(payload, out->PrefixSize,
            [](std::uint16_t at, Handle wire, bool requiredHandle, void* context) noexcept {
                const auto& output = *static_cast<Destination*>(context);
                if (std::size_t{at} + sizeof(wire) > output.Size) return false;
                const auto entity = wire.GetEntityId();
                std::memcpy(output.Data + at, &entity, sizeof(entity));
                return !requiredHandle || entity != 0;
            }, &destination))
            return fail(state);
    }
    lua_pushnumber(state, static_cast<double>(required));
    lua_rawsetfield(state, writer, "cursor");
    lua_pushnumber(state, nextCount);
    lua_rawsetfield(state, writer, "count");
    lua_pushboolean(state, true);
    return 1;
}

int Runtime::GrowOutbound(lua_State* state)
{
    auto& runtime = FromVm(state);
    double cursor = 0, required = 0;
    if (runtime.m_State != RuntimeState::Running || runtime.m_Phase != FramePhase::Preparing ||
        !ReadUInt(state, 1, UINT32_MAX, cursor) || !ReadUInt(state, 2, UINT32_MAX, required))
    {
        lua_pushnil(state);
        lua_pushnumber(state, 0);
        return 2;
    }
    auto& storage = runtime.m_Outbound->Storage();
    const auto status = storage.GrowWithLuau(state, static_cast<std::size_t>(cursor),
        static_cast<std::size_t>(required), true);
    if (status != BufferStatus::Ok)
    {
        if (status == BufferStatus::Overflow)
            ++runtime.m_Stats.OverflowCount;
        lua_pushnil(state);
        lua_pushnumber(state, 0);
    }
    else
        lua_pushnumber(state, static_cast<double>(storage.Capacity()));
    return 2;
}

int Runtime::InternNameNative(lua_State* state)
{
    std::size_t length = 0;
    const char* name = luaL_checklstring(state, 1, &length);
    auto& runtime = FromVm(state);
    const auto id = runtime.m_Reload ? runtime.InternLimited(runtime.m_Reload->Names, {name, length}) : runtime.InternName({name, length});
    if (!id && runtime.m_Policy.Limits.MaxInternedNames)
        luaL_error(state, "Cannot intern name within the configured limits");
    if (id == 0 && runtime.m_Names->IsFrozen())
        luaL_error(state, "Name was not interned before deterministic Boot completed");
    lua_pushnumber(state, id);
    return 1;
}

int Runtime::ModuleScope(lua_State* state)
{
    const auto& runtime = FromVm(state);
    if (runtime.m_ExecutingModule)
        lua_pushlstring(state, runtime.m_ExecutingModule->Path.data(), runtime.m_ExecutingModule->Path.size());
    else
        lua_pushnil(state);
    lua_pushboolean(state, runtime.m_Reload != nullptr);
    return 2;
}

ResolvedHandle Runtime::CheckHandle(lua_State* state, int index) const
{
    if (!IsOwner() || !state || !m_Lua || lua_mainthread(state) != m_Lua)
        return {};
    const int top = lua_gettop(state);
    if (index == 0 || index < -top || index > top)
        return {};
    return m_Handles.ResolveById(ReadEntityId(state, index));
}

int Runtime::ResolveHandleInfo(lua_State* state)
{
    const auto resolved = FromVm(state).CheckHandle(state, 1);
    if (resolved.Handle.IsZero())
        lua_pushnil(state);
    else
        lua_pushlightuserdata(state, reinterpret_cast<void*>(static_cast<std::uintptr_t>(resolved.Handle.Raw)));
    lua_pushnumber(state, resolved.HostEpoch);
    return 2;
}

int Runtime::Now(lua_State* state)
{
    lua_pushnumber(state, FromVm(state).m_LogicalTime);
    return 1;
}

int Runtime::ActionId(lua_State* state)
{
    double name = 0;
    const auto* catalog = FromVm(state).m_Config.ActionCatalog;
    const auto* action = ReadUInt(state, 1, UINT32_MAX, name) ? catalog->FindByNameId(static_cast<NameId>(name)) : nullptr;
    lua_pushnumber(state, action ? action->ActionId : 0);
    return 1;
}

det::Rng& Runtime::SelectRng(lua_State* state, int index)
{
    if (lua_isnoneornil(state, index))
        return m_MatchRng;
    if (const auto found = m_EntityRngs.find(ReadEntityId(state, index)); found != m_EntityRngs.end())
        return found->second;
    luaL_argerror(state, index, "expected a deterministic entity handle");
}

int Runtime::DetRand(lua_State* state)
{
    const auto bits = FromVm(state).SelectRng(state, 1).Next();
    lua_pushnumber(state, static_cast<double>(bits >> 32));
    return 1;
}

int Runtime::DetRandRange(lua_State* state)
{
    const auto first = ReadFixed(state, 1);
    const auto last = ReadFixed(state, 2);
    if (first > last)
        luaL_argerror(state, 2, "range end precedes its start");
    const auto count = static_cast<std::uint64_t>(last - first) + 1;
    const auto offset = FromVm(state).SelectRng(state, 3).Below(count);
    lua_pushnumber(state, static_cast<double>(first + static_cast<std::int64_t>(offset)));
    return 1;
}

int Runtime::DetFrame(lua_State* state)
{
    lua_pushnumber(state, FromVm(state).m_FrameIndex);
    return 1;
}

int Runtime::DetDt(lua_State* state)
{
    lua_pushnumber(state, FromVm(state).m_DeterministicDtMs);
    return 1;
}

void Runtime::FinishInboundFrame()
{
    const auto front = m_Inbound->Front();
    if (m_PendingRngDespawns != 0 && front.Data)
    {
        for (std::size_t offset = sizeof(FrameHeader); offset < front.Size;)
        {
            const auto message = ReadUnaligned<MessageHeader>(front.Data + offset);
            if (message.MessageId == gen::Core::EntityDespawned::MessageId)
                m_PendingRngDespawns -= m_EntityRngs.erase(message.GetTarget().GetEntityId());
            offset += sizeof(MessageHeader) + message.PayloadSize;
        }
    }
    m_Inbound->EndFrame();
}

StepResult Runtime::DiscardFrame()
{
    ReleaseStep();
    ClearDebugPause();
    FinishInboundFrame();
    m_Outbound->Reset();
    m_TicketCount = 0;
    m_Phase = FramePhase::Idle;
    return {StepStatus::Faulted};
}

StepResult Runtime::ResumeFrame(int argumentCount)
{
    auto* thread = m_StepThread;
    if (m_Watchdog.Paused)
    {
        if (m_Watchdog.BudgetMs)
        {
            const auto paused = Clock::now() - m_Watchdog.PausedAt;
            m_Watchdog.Started += paused;
            m_Watchdog.Deadline += paused;
        }
        m_Watchdog.Paused = false;
    }
    else
    {
        BeginWatchdog(m_FirstStepPending ? WatchdogPhase::FirstStep : WatchdogPhase::Step);
        if (m_FirstStepPending)
            m_Stats.FirstStepWatchdogMs = m_Watchdog.BudgetMs;
        m_Stats.LastStepWatchdogMs = m_Watchdog.BudgetMs;
        m_FirstStepPending = false;
    }
    if (m_TraceFrame) m_TraceTime = Clock::now();
    const int resumeStatus = m_DebuggerAttached || m_PausedThreads.Count != 0
        ? ResumeDebugThreads(argumentCount) : lua_resume(thread, nullptr, argumentCount);
    if (m_TraceFrame) FinishTracePart(&RuntimeFrameTrace::Resume);
    if (m_ExecutionExceeded || m_DeterministicBudgetExceeded)
        Fault(m_ExecutionExceeded ? "Execution safepoint budget exceeded" : "LuauFlow deterministic instruction budget exceeded",
            FaultKind::ResourceLimit, Resource::Safepoints);
    if (resumeStatus == LUA_YIELD && m_State != RuntimeState::Faulted &&
        m_Watchdog.Phase == WatchdogPhase::Step && m_Watchdog.BudgetMs &&
        m_Config.PerformanceConfig.WatchdogClockInterval > 1)
    {
        // A final native query can exhaust the budget between the last sample and yield.
        if (m_TraceFrame) ++m_TraceFrame->ClockReads;
        if (Clock::now() >= m_Watchdog.Deadline)
            Fault("LuauFlow Watchdog exceeded the execution budget Phase=Step at frame end");
    }
    if (resumeStatus == LUA_BREAK && m_State != RuntimeState::Faulted)
    {
        m_Watchdog.Paused = true;
        if (m_Watchdog.BudgetMs)
            m_Watchdog.PausedAt = Clock::now();
    }
    else
        m_Watchdog = {};
    if (m_State == RuntimeState::Faulted)
        return DiscardFrame();
    if (resumeStatus == LUA_BREAK)
    {
        ReleaseStep();
        m_State = RuntimeState::DebugPaused;
        return {StepStatus::DebugPaused};
    }
    if (resumeStatus != LUA_YIELD)
    {
        Log(LogLevel::Error, ErrorText(thread));
        const bool failedRequire = m_LastLimit == Resource::VMBytes &&
            std::string_view(ErrorText(thread)) == ModuleMemoryLimit;
        if (m_RejectedVmBytes && (resumeStatus == LUA_ERRMEM || failedRequire))
        {
            RecordVmLimit();
            Fault("Step exceeded VM memory limit", FaultKind::ResourceLimit, Resource::VMBytes);
        }
        else
            Fault("StepThread did not yield at the end of the frame");
        return DiscardFrame();
    }

    double yieldedBytes = 0, yieldedCount = 0;
    const bool validYield = lua_gettop(thread) == 2 && ReadUInt(thread, 1, UINT32_MAX, yieldedBytes) &&
        ReadUInt(thread, 2, UINT32_MAX, yieldedCount);
    lua_settop(thread, 0);
    const auto bytes = static_cast<std::uint32_t>(validYield ? yieldedBytes : 0);
    const auto count = static_cast<std::uint32_t>(validYield ? yieldedCount : 0);
    const auto status = m_Outbound->Validate(bytes, count, m_Schema);
    if (m_TraceFrame) FinishTracePart(&RuntimeFrameTrace::Validate);
    if (status != BufferStatus::Ok ||
        ReadUnaligned<FrameHeader>(m_Outbound->View().Data).FrameIndex != m_FrameIndex)
    {
        RecordBufferFailure(status == BufferStatus::Ok ? BufferStatus::InvalidFrame : status,
            "Invalid outbound frame", true);
        return DiscardFrame();
    }
    if (!Account(Resource::Outbound, count, m_Policy.Limits.MaxOutboundMessagesPerStep))
    {
        Fault("Outbound message budget exceeded", FaultKind::ResourceLimit, Resource::Outbound);
        return DiscardFrame();
    }
    BuildTickets(count);
    if (m_TraceFrame) FinishTracePart(&RuntimeFrameTrace::Tickets);
    if (m_State == RuntimeState::Running)
        AdvanceDeterministicSim();
    if (m_State != RuntimeState::Running)
        return DiscardFrame();
    m_DebugSkipBreakpoint = false;
    m_DebugOrigin = {};
    // StepOut has no caller beyond the root. StepOver and StepInto can continue in the next frame.
    m_DebugStepArmed = m_DebugStepArmed && m_DebugMode != DebugResumeMode::StepOut;
    if (m_DebugStepArmed)
    {
        // Resume can execute more instructions on the yield's source line before reaching the next line.
        const int depth = lua_stackdepth(thread);
        for (int level = 0; level < depth; ++level)
        {
            const auto yield = ReadDebugPosition(thread, level);
            if (yield.Line > 0)
            {
                m_DebugOrigin = yield;
                break;
            }
        }
    }
    if (m_Config.DeterministicExecution)
    {
        m_LastFrameHash = m_Outbound->ComputeHash().value_or(0);
        m_FrameHashes[m_FrameHashNext] = {m_FrameIndex, m_LastFrameHash};
        m_FrameHashNext = (m_FrameHashNext + 1) % m_FrameHashes.size();
        if (m_FrameHashCount < m_FrameHashes.size())
            ++m_FrameHashCount;
    }
    m_Dispatched = false;
    m_Phase = FramePhase::Ready;
    return {StepStatus::Ok, static_cast<std::uint32_t>(m_Outbound->View().Size), m_TicketCount};
}

int Runtime::BreakDebugStep(lua_State* state)
{
    if (!IsOwner() || m_State != RuntimeState::Running || m_Phase != FramePhase::Preparing || state != m_StepThread)
        return 0;
    m_DebugStopReason = DebugStopReason::Pause;
    return lua_break(state);
}

StepResult Runtime::ResumeDebugStep()
{
    return ResumeDebugStep(DebugResumeMode::Continue);
}

StepResult Runtime::BeginStep(double dt, std::uint32_t frameIndex)
{
    if (!IsOwner())
        return {StepStatus::InvalidState};
    if (m_State == RuntimeState::Faulted)
        return {StepStatus::Faulted};
    if (m_State == RuntimeState::DebugPaused)
        return {StepStatus::DebugPaused};
    if (m_State != RuntimeState::Running)
        return {StepStatus::InvalidState};
    if (s_ActiveStep || s_CallbackDepth || m_InNumericEval || m_Phase != FramePhase::Idle)
        return {StepStatus::Busy};
    if (!std::isfinite(dt) || dt < 0 || (m_HasFrame && static_cast<std::int32_t>(frameIndex - m_FrameIndex) <= 0))
        return {StepStatus::InvalidArgument};

    if (m_Config.DeterministicExecution)
    {
        const auto milliseconds = std::round(dt * 1000);
        if (milliseconds > UINT32_MAX || dt != milliseconds / 1000)
            return {StepStatus::InvalidArgument};
        m_DeterministicDtMs = static_cast<std::uint32_t>(milliseconds);
        dt = static_cast<double>(m_DeterministicDtMs) / 1000;
        m_DeterministicInterrupts = 0;
    }

    m_RejectedVmBytes = 0;
    s_ActiveStep = this;
    m_Phase = FramePhase::Preparing;
    if (auto* ring = m_Config.Trace; ring && ring->Frames && ring->Capacity && !m_Config.DeterministicExecution)
    {
        m_TraceFrame = &ring->Frames[ring->Written++ % ring->Capacity];
        *m_TraceFrame = {};
        m_TraceFrame->Frame = frameIndex;
        m_TraceFrame->RuntimeId = m_RuntimeId;
        m_InsideGC = false;
        m_TraceTime = Clock::now();
    }
    auto status = DrainStaging();
    if (m_TraceFrame) FinishTracePart(&RuntimeFrameTrace::Staging);
    if (m_State == RuntimeState::Faulted)
        return DiscardFrame();
    if (status != BufferStatus::Ok && m_Config.DeterministicExecution)
    {
        // Retry before consuming this frame number so every accepted input stays in the same batch.
        m_Phase = FramePhase::Idle;
        ReleaseStep();
        return {StepStatus::Busy};
    }
    if (status != BufferStatus::Ok)
        RecordBufferFailure(status, "Deferred staged input until the next frame", false);
    // Staging may return Busy without consuming the frame. From here on, even a
    // failed Luau front-buffer allocation belongs to this step.
    m_FrameIndex = frameIndex;
    m_InboundChecked = false;
    status = m_Inbound->FlushToFront(frameIndex);
    if (m_TraceFrame) FinishTracePart(&RuntimeFrameTrace::Seal);
    if (status != BufferStatus::Ok)
    {
        if (m_State != RuntimeState::Faulted)
            RecordBufferFailure(status, m_Config.DeterministicExecution && status == BufferStatus::Overflow
                ? "Deterministic inbound batch exceeds MaxBufferBytes" : "Could not seal inbound frame", true);
        return DiscardFrame();
    }

    m_NextInboundCount = static_cast<std::uint32_t>(m_Inbound->m_EventEnd - m_Inbound->m_EventHead);
    Usage(Resource::Inbound).Current = m_NextInboundCount;
    m_ExecutionExceeded = false;
    Usage(Resource::Queries).Current = 0;
    Usage(Resource::Safepoints).Current = 0;
    m_HasFrame = true;
    m_LogicalTime += dt;
    auto* thread = m_StepThread;
    if (!lua_checkstack(thread, 4) || !m_Inbound->FrontStorage().PushLuauBuffer(thread) ||
        !m_Outbound->Storage().PushLuauBuffer(thread))
    {
        Fault("Could not prepare StepThread stack");
        return DiscardFrame();
    }
    lua_pushnumber(thread, dt);
    lua_pushnumber(thread, frameIndex);
    return ResumeFrame(4);
}

void Runtime::ResetGCBaseline()
{
    m_GCPressure = {};
    if (m_Lua)
    {
        m_GCPressure.Heap = lua_totalbytes(m_Lua, -1);
        m_GCPressure.Allocated = m_Stats.AllocatedBytes;
    }
}

std::uint32_t Runtime::SelectGCBudget()
{
    constexpr auto maxBudget = static_cast<std::uint32_t>((std::numeric_limits<int>::max)() / 1024);
    const auto cap = (std::min)(m_Config.GCStepBudgetKB, maxBudget);
    auto& p = m_GCPressure;
    p.Reason = GCReason::Fixed;
    if (!cap || m_Config.DeterministicExecution || m_Config.PerformanceConfig.GarbageCollection == GCMode::Fixed)
        return cap;

    const std::uint64_t heap = lua_totalbytes(m_Lua, -1);
    const auto growth = heap > p.Heap ? heap - p.Heap : 0;
    const auto allocated = m_Stats.AllocatedBytes - p.Allocated;
    // A page allocation and logical heap growth can account for the same object.
    const auto fresh = (std::max)(allocated, growth);
    const std::uint64_t limit = std::uint64_t{m_Config.MaxVMMemoryMB} * 1024 * 1024;
    const bool emergency = limit && m_Stats.VMBytes >= limit - limit / 5;
    const bool paused = lua_gc(m_Lua, LUA_GCISPAUSED, 0) != 0;
    if (paused && p.CycleFrames) FinishGCCycle(heap); // automatic collection completed during resume
    if (m_TraceFrame) m_TraceFrame->GCNewBytes = fresh;
    if (!fresh && !emergency && !p.Debt)
    {
        if (!paused)
        {
            p.Reason = GCReason::Continue;
            return 1;
        }
        p.Reason = GCReason::Idle;
        p.Heap = heap;
        p.Allocated = m_Stats.AllocatedBytes;
        if (++p.IdleFrames < 120) return 0;
        p.IdleFrames = 0;
        p.Reason = GCReason::Maintenance;
        return 1;
    }

    p.IdleFrames = 0;
    // Debt counts work not requested yet, never the whole uncollected heap.
    // Bound it by the VM limit, including when the application is capped at 1 KiB.
    const auto ceiling = limit ? limit : std::uint64_t{UINT32_MAX};
    p.Debt += (std::min)(fresh, ceiling - p.Debt);
    if (emergency)
    {
        p.Reason = GCReason::MemoryLimit;
        return cap;
    }
    const auto lag = (std::min)(3u, p.CycleFrames / 32u);
    const auto boost = (std::max)(lag, p.GrowingCycles > 1 ? p.GrowingCycles - 1 : 0u);
    p.Reason = boost ? GCReason::CatchUp : GCReason::Allocation;
    if (boost == 3) return cap;
    // A 24 KiB floor for sustained mid-size allocations bounds retained pages.
    // At high allocation rates avoid transferring work to automatic assist.
    const auto kb = p.Debt <= 8192 ? std::uint64_t{8} :
        (std::max)(std::uint64_t{24}, (p.Debt + 1023) / 1024);
    return static_cast<std::uint32_t>((std::min)(std::uint64_t{cap}, kb << boost));
}

void Runtime::FinishGCCycle(std::uint64_t live)
{
    auto& p = m_GCPressure;
    // Compare only completed cycles. Small allocator fluctuations are expected.
    if (p.LiveHeap && live > p.LiveHeap && live - p.LiveHeap > 1024)
        p.GrowingCycles = (std::min)(4u, p.GrowingCycles + 1);
    else
        p.GrowingCycles = 0;
    p.LiveHeap = live;
    p.CycleFrames = 0;
    p.Debt = 0;
}

bool Runtime::RunGC(int command, int budget)
{
    const auto sample = m_TraceFrame ? m_Config.Trace->SampleGC : nullptr;
    if (m_TraceFrame) m_TraceFrame->HeapBeforeGC = lua_totalbytes(m_Lua, -1);
    if (sample) sample(m_TraceFrame->GCStart);
    const auto start = Clock::now();
    m_ExplicitGC = true;
    const auto rejected = Usage(Resource::VMBytes).Rejections;
    auto& p = m_GCPressure;
    const bool adaptive = command == LUA_GCSTEP && p.Reason != GCReason::Fixed;
    // Repeated LUA_GCSTEP calls adjust Luau's threshold repeatedly. Submit the
    // selected amount once to avoid shifting marking into business execution.
    // Preserve Luau's allocation credit for the next frame. Reducing the
    // requested KiB here instead would move collection into automatic assists.
    // Adjust work and threshold conversion only during ordinary allocation.
    const bool easeWork = adaptive && p.Reason == GCReason::Allocation &&
        budget >= 32 && p.CycleFrames < 4 && !p.GrowingCycles;
    const int previousMultiplier = easeWork ? lua_gc(m_Lua, LUA_GCSETSTEPMUL, 140) : 0;
    int arguments[] = {command, budget, 0};
    const auto status = ProtectedCall(m_Lua, [](lua_State* state, void* context) {
        auto* options = static_cast<int*>(context);
        options[2] = lua_gc(state, options[0], options[1]);
    }, arguments);
    // The protected call can return an OOM. Restore before any fault handling.
    if (easeWork) lua_gc(m_Lua, LUA_GCSETSTEPMUL, previousMultiplier);
    const auto elapsed = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count());
    if (sample) sample(m_TraceFrame->GCEnd);
    m_ExplicitGC = false;
    m_Stats.GCNanoseconds += elapsed;
    if (m_TraceFrame)
    {
        m_TraceFrame->ExplicitGC += elapsed;
        m_TraceFrame->GCSegments = 1;
        m_TraceFrame->GCWorkKB = static_cast<std::uint32_t>(budget);
    }
    if (status == LUA_ERRMEM && m_RejectedVmBytes && Usage(Resource::VMBytes).Rejections != rejected)
        Fault("Luau GC exceeded VM memory limit", FaultKind::ResourceLimit, Resource::VMBytes);
    else if (status != LUA_OK)
        Fault("Luau GC operation failed");
    else if (command == LUA_GCCOLLECT)
        ResetGCBaseline();
    else if (adaptive)
    {
        p.Heap = lua_totalbytes(m_Lua, -1);
        p.Allocated = m_Stats.AllocatedBytes;
        p.Debt -= (std::min)(p.Debt, static_cast<std::uint64_t>(budget) * 1024);
        if (arguments[2]) FinishGCCycle(p.Heap);
        else if (p.CycleFrames < UINT32_MAX) ++p.CycleFrames;
    }
    return status == LUA_OK;
}

bool Runtime::CollectGarbage()
{
    if (!IsOwner() || m_InNumericEval || m_State != RuntimeState::Running || m_Phase != FramePhase::Idle)
        return false;
    m_Phase = FramePhase::Ending;
    const auto result = RunGC(LUA_GCCOLLECT, 0);
    m_Phase = FramePhase::Idle;
    return result;
}

void Runtime::EndStep()
{
    if (!IsOwner() || m_Phase != FramePhase::Ready)
        return;
    if (!m_Dispatched)
    {
        m_Phase = FramePhase::Dispatching;
        NotifyOutbound();
    }
    m_Phase = FramePhase::Ending;
    FinishInboundFrame();
    m_Outbound->Reset();
    m_TicketCount = 0;
    if (m_State == RuntimeState::Running && m_Config.GCStepBudgetKB != 0)
    {
        const auto budget = SelectGCBudget();
        if (m_TraceFrame)
        {
            m_TraceFrame->GCBudgetKB = budget;
            m_TraceFrame->GCSchedule = m_GCPressure.Reason;
            m_TraceFrame->GCLiveHeap = m_GCPressure.LiveHeap;
            m_TraceFrame->GCDebtBytes = m_GCPressure.Debt;
            m_TraceFrame->GCCycleFrames = m_GCPressure.CycleFrames;
            m_TraceFrame->GCGrowingCycles = m_GCPressure.GrowingCycles;
        }
        if (budget) RunGC(LUA_GCSTEP, static_cast<int>(budget));
    }
    if (m_TraceFrame && m_Lua)
    {
        m_TraceFrame->HeapBytes = lua_totalbytes(m_Lua, -1);
        m_TraceFrame->VMBytes = m_Stats.VMBytes;
    }
    m_Phase = FramePhase::Idle;
    ReleaseStep();
}
}

// Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
#include "runtime_test_support.hpp"

#include "luauflow/c_api.h"

#if !defined(LUAUFLOW_SHARED)
#include "lua.h"

#include <cmath>
#endif

namespace
{
using namespace runtime_test;
using Status = lf::NumericEvalStatus;
constexpr char Path[] = "@luauflow/numeric.luau";
constexpr char ManifestPath[] = "@luauflow-gen/numeric_verified.manifest";

struct NumericHost : Host
{
    Runtime Vm;
    NumericFormulaHandle Valid;
    bool EvalOnDispatch = false;
    bool ReenterOnAllocation = false;
    unsigned Dispatched = 0;
    unsigned Reentries = 0;
    unsigned FormulaSourceReads = 0;

    NumericHost()
    {
        LoadFrameworkScripts(*this, false);
        Core::RegisterSchema(Vm.GetSchemaRegistry());
    }

    NumericFormulaHandle Register(std::string_view path, std::string source, std::uint32_t arity = 0,
        std::uint32_t budget = 0)
    {
        Scripts.emplace(path, std::move(source));
        NumericFormulaHandle handle;
        REQUIRE(Vm.RegisterNumericFormula(path, arity, handle, budget) == Status::Ok);
        REQUIRE(handle.IsValid());
        return handle;
    }

    RuntimeConfig Config()
    {
        auto config = Host::Config();
        config.EnableNumericEval = true;
        config.EnableDebugger = true;
        config.Alloc = [](void* context, void* ptr, std::size_t oldSize, std::size_t newSize) {
            auto& host = *static_cast<NumericHost*>(static_cast<Host*>(context));
            if (newSize && host.ReenterOnAllocation)
            {
                ++host.Reentries;
                double result = -1;
                REQUIRE(host.Vm.EvaluateNumeric(host.Valid, {}, result) == Status::Busy && result == -1);
                REQUIRE(!host.Vm.CollectGarbage());
                REQUIRE(!host.Vm.SetDebugOutputEnabled(true));
                REQUIRE(!host.Vm.SetDebuggerAttached(false));
                std::vector<EntityDebugSnapshot> snapshots;
                REQUIRE(!host.Vm.GetEntityDebugSnapshots({}, snapshots));
                HotReloadResult reload;
                const std::string_view changed[] = {Path};
                REQUIRE(host.Vm.HotReload(changed, reload) == HotReloadStatus::InvalidState);
            }
            return Host::Allocate(context, ptr, oldSize, newSize);
        };
        config.OnOutboundReady = [](void* context, const std::uint8_t* data, std::uint32_t size, std::uint32_t,
                                     std::uint32_t frame) {
            auto& host = *static_cast<NumericHost*>(static_cast<Host*>(context));
            if (host.EvalOnDispatch)
            {
                const double argument = 9;
                double result = 0;
                REQUIRE(host.Vm.GetOutboundView().Data == data);
                REQUIRE(host.Vm.EvaluateNumeric(host.Valid, {&argument, 1}, result) == Status::Ok && result == 3);
                REQUIRE(host.Vm.GetOutboundView().Data == data && host.Vm.GetOutboundView().Size == size);
                REQUIRE(ReadUnaligned<FrameHeader>(data).FrameIndex == frame);
                ++host.Dispatched;
            }
        };
        return config;
    }
};

void TestEvalAndFrameHealth()
{
    NumericHost host;
    host.Valid = host.Register(Path, "return function(x: number): number return math.sqrt(math.abs(x)) end", 1);
    const auto loop = host.Register("@luauflow/loop.luau",
        "return function() while true do end return 0 end", 0, 8);
    const auto error = host.Register("@luauflow/error.luau",
        "return function() return math.clamp(1, 2, 0) end");
    const auto nan = host.Register("@luauflow/nan.luau", "return function() return math.sqrt(-1) end");
    const auto inf = host.Register("@luauflow/inf.luau", "return function() return 1 / 0 end");
    const auto multiple = host.Register("@luauflow/multi.luau", "return function() return 1, 2 end");
    const auto boolean = host.Register("@luauflow/bool.luau", "return function() return false end");
    const auto noReturn = host.Register("@luauflow/none.luau", "return function() end");
    const auto config = host.Config();
    REQUIRE(host.Vm.Boot(config));
    REQUIRE(host.Vm.GetRuntimeId() == host.Valid.RuntimeId);
#if !defined(LUAUFLOW_SHARED)
    auto* formula = RuntimeTestAccess::FormulaThread(host.Vm);
    REQUIRE(formula && formula != RuntimeTestAccess::VmState(host.Vm));
    REQUIRE(lua_getreadonly(formula, LUA_GLOBALSINDEX) && !lua_getmetatable(formula, LUA_GLOBALSINDEX));
    for (const char* forbidden : {"_G", "LF", "require", "coroutine", "buffer", "debug", "os", "getfenv"})
    {
        lua_getglobal(formula, forbidden);
        REQUIRE(lua_isnil(formula, -1));
        lua_pop(formula, 1);
    }
    lua_getglobal(formula, "math");
    REQUIRE(lua_getreadonly(formula, -1) && !lua_getmetatable(formula, -1));
    lua_getfield(formula, -1, "random");
    REQUIRE(lua_isnil(formula, -1));
    lua_pop(formula, 2);
#endif

    const double argument = -25;
    double result = -1;
    REQUIRE(host.Vm.EvaluateNumeric(host.Valid, {&argument, 1}, result) == Status::Ok && result == 5);
    result = -1;
    REQUIRE(host.Vm.EvaluateNumeric(host.Valid, {}, result) == Status::InvalidArgument);
    const double badInput = std::numeric_limits<double>::infinity();
    REQUIRE(host.Vm.EvaluateNumeric(host.Valid, {&badInput, 1}, result) == Status::InvalidArgument);

    auto invalid = host.Valid;
    ++invalid.Generation;
    REQUIRE(host.Vm.EvaluateNumeric(invalid, {&argument, 1}, result) == Status::InvalidHandle);
    invalid = host.Valid;
    ++invalid.RuntimeId;
    REQUIRE(host.Vm.EvaluateNumeric(invalid, {&argument, 1}, result) == Status::InvalidHandle);
    std::thread worker([&] {
        double output = 0;
        REQUIRE(host.Vm.EvaluateNumeric(host.Valid, {&argument, 1}, output) == Status::InvalidState);
    });
    worker.join();

#if !defined(LUAUFLOW_SHARED)
    // Force the VM allocator to run inside the protected call, independent of
    // the small-object pages the interpreter already has available.
    lua_getglobal(formula, "math");
    lua_getfield(formula, 1, "abs");
    lua_setreadonly(formula, 1, false);
    lua_pushcfunction(formula, [](lua_State* state) -> int {
        lua_newbuffer(state, 1024 * 1024);
        lua_pushnumber(state, std::abs(lua_tonumber(state, 1)));
        return 1;
    }, "fault injection");
    lua_setfield(formula, 1, "abs");
    lua_setreadonly(formula, 1, true);
    REQUIRE(host.Vm.SetDebuggerAttached(true));
    const auto bytesBefore = host.Bytes;
    REQUIRE(host.Vm.GetStats().VMBytes == bytesBefore);
    host.ReenterOnAllocation = true;
    REQUIRE(host.Vm.EvaluateNumeric(host.Valid, {&argument, 1}, result) == Status::Ok && result == 5);
    REQUIRE(host.Reentries > 0 && host.Bytes > bytesBefore && host.Vm.GetStats().VMBytes == host.Bytes);
    const auto reentriesBeforeOom = host.Reentries;
    result = -1;
    host.RejectSize = 1;
    REQUIRE(host.Vm.EvaluateNumeric(host.Valid, {&argument, 1}, result) == Status::OutOfMemory);
    REQUIRE(host.Reentries > reentriesBeforeOom && host.Vm.GetStats().AllocationFailures > 0);
    REQUIRE(host.Vm.GetStats().VMBytes == host.Bytes);
    host.ReenterOnAllocation = false;
    REQUIRE(host.Vm.SetDebuggerAttached(false));
    host.RejectSize = (std::numeric_limits<std::size_t>::max)();
    REQUIRE(lua_gettop(formula) == 2);
    lua_setreadonly(formula, 1, false);
    lua_setfield(formula, 1, "abs");
    lua_setreadonly(formula, 1, true);
    lua_pop(formula, 1);
#endif
    REQUIRE(host.Vm.CollectGarbage() && host.Vm.GetStats().VMBytes == host.Bytes);
    result = -1;
    REQUIRE(host.Vm.EvaluateNumeric(error, {}, result) == Status::ScriptError);
    REQUIRE(host.Vm.EvaluateNumeric(loop, {}, result) == Status::BudgetExceeded);
    for (auto handle : {nan, inf, multiple, boolean, noReturn})
        REQUIRE(host.Vm.EvaluateNumeric(handle, {}, result) == Status::InvalidReturn);
    REQUIRE(result == -1);
#if !defined(LUAUFLOW_SHARED)
    REQUIRE(lua_gettop(formula) == 0);
#endif

    REQUIRE(host.Vm.BeginStep(0.016, 1).Status == StepStatus::Ok);
    REQUIRE(host.Vm.EvaluateNumeric(host.Valid, {&argument, 1}, result) == Status::Busy);
    host.EvalOnDispatch = true;
    host.Vm.DispatchOutbound();
    REQUIRE(host.Dispatched == 1);
    host.Vm.EndStep();
    REQUIRE(host.Vm.Step(0.016, 2).Status == StepStatus::Ok && host.Dispatched == 2);

    using FramePhase = RuntimeTestAccess::FramePhase;
    for (auto phase : {FramePhase::Preparing, FramePhase::Ending})
    {
        RuntimeTestAccess::SetPhase(host.Vm, phase);
        REQUIRE(host.Vm.EvaluateNumeric(host.Valid, {&argument, 1}, result) == Status::Busy);
    }
    RuntimeTestAccess::SetPhase(host.Vm, FramePhase::Idle);
    RuntimeTestAccess::SetDebugPaused(host.Vm, true);
    REQUIRE(host.Vm.EvaluateNumeric(host.Valid, {&argument, 1}, result) == Status::InvalidState);
    RuntimeTestAccess::SetDebugPaused(host.Vm, false);
    REQUIRE(RuntimeTestAccess::TestDuringReload(host.Vm, host.Valid, result) == Status::Busy);

    const std::string_view changed[] = {"@luauflow/./numeric.luau"};
    HotReloadResult reload;
    REQUIRE(host.Vm.HotReload(changed, reload) == HotReloadStatus::RestartRequired);
    REQUIRE(host.Vm.EvaluateNumeric(host.Valid, {&argument, 1}, result) == Status::Ok);
    REQUIRE(host.Vm.Reboot() && host.Vm.GetRuntimeId() != host.Valid.RuntimeId);
    REQUIRE(host.Vm.EvaluateNumeric(host.Valid, {&argument, 1}, result) == Status::InvalidHandle);
}

void TestSharedFormulaBudgets()
{
    NumericHost host;
    const auto normal = host.Register(Path,
        "return function(x: number): number for i = 1, 64 do x += 1 end return x end", 1);
    NumericFormulaHandle limited;
    REQUIRE(host.Vm.RegisterNumericFormula(Path, 1, limited, 8) == Status::Ok && limited.IsValid());
    REQUIRE(normal.RuntimeId == limited.RuntimeId && normal.FormulaIndex != limited.FormulaIndex);

    NumericFormulaHandle repeated;
    REQUIRE(host.Vm.RegisterNumericFormula("@luauflow/./numeric", 1, repeated, 8) == Status::Ok);
    REQUIRE(repeated.RuntimeId == limited.RuntimeId && repeated.FormulaIndex == limited.FormulaIndex &&
        repeated.Generation == limited.Generation);
    REQUIRE(host.Vm.RegisterNumericFormula(Path, 2, repeated, 8) == Status::InvalidArgument && !repeated.IsValid());

    auto config = host.Config();
    config.ReadScript = [](void* context, const char* path, std::uint8_t** data, std::size_t* size,
                            bool* bytecode, VfsFreeFn* release) {
        auto& host = *static_cast<NumericHost*>(static_cast<Host*>(context));
        if (std::string_view(path) == Path)
            ++host.FormulaSourceReads;
        return Host::Read(context, path, data, size, bytecode, release);
    };
    REQUIRE(host.Vm.Boot(config) && host.FormulaSourceReads == 1);
    const double argument = 2;
    double result = -1;
    REQUIRE(host.Vm.EvaluateNumeric(limited, {&argument, 1}, result) == Status::BudgetExceeded && result == -1);
    REQUIRE(host.Vm.EvaluateNumeric(normal, {&argument, 1}, result) == Status::Ok && result == 66);
    REQUIRE(host.Vm.EvaluateNumeric(limited, {&argument, 1}, result) == Status::BudgetExceeded && result == 66);
}

void TestBootValidation()
{
    for (const char* source : {
        "return function() return LF.name(1) end",
        "return function() return require('@luauflow/boot') end",
        "return function() return coroutine.yield() end",
        "return function() return buffer.len(0) end",
        "return function() return debug.info(0, 'n') end",
        "return function() return os.clock() end",
        "return function() return math.random() end",
        "return function() return math['sqrt'](4) end",
        "return function() return _G end",
        "return function() return yield() end",
        "return function() return getfenv() end",
        "return function() return tonumber(1) end",
        "return function(): typeof(require('@luauflow/boot')) return 0 end",
        "return function() math.sqrt = 2 return 0 end",
        "local value = 0 return function() value += 1 return value end",
        "--!optimize 2\nreturn function() return math.sqrt(4) end",
        "--!native\nreturn function() return 0 end",
        "return @native function() return 0 end",
        "return function(x) return x end", // Registered with arity zero.
    })
    {
        NumericHost host;
        host.Register(Path, source);
        REQUIRE(!host.Vm.Boot(host.Config()) && host.Vm.GetState() == RuntimeState::Faulted);
    }
    NumericHost host;
    host.Register(Path, "return function() return 1 end");
    auto config = host.Config();
    config.DeterministicExecution = true;
    REQUIRE(!host.Vm.Boot(config) && host.Vm.GetState() == RuntimeState::Faulted);
    config.DeterministicExecution = false;
    config.MaxNumericFormulaSourceBytes = 1;
    REQUIRE(!host.Vm.Boot(config));
    config.EnableNumericEval = false;
    REQUIRE(host.Vm.Boot(config));
    double result = -1;
    REQUIRE(host.Vm.EvaluateNumeric({}, {}, result) == Status::Disabled && result == -1);
}

void TestBytecodeAndCAbi()
{
    NumericHost host;
    const auto formula = host.Register(Path, {}, 1);
    const std::filesystem::path fixtureDir = LUAUFLOW_NUMERIC_FIXTURE_DIR;
    std::map<std::string, std::string, std::less<>> staged;
    for (const auto& [path, source] : host.Scripts)
    {
        const auto bytecodePath = path + 'c';
        staged.emplace(bytecodePath, ReadTextFile(fixtureDir / bytecodePath.substr(1)));
    }
    host.Scripts.swap(staged);
    auto& binary = host.Scripts.at(std::string(Path) + 'c');
    std::string manifest = std::string(Path) + "c\t";
    for (const auto value : det::ComputeSha256({reinterpret_cast<const uint8_t*>(binary.data()), binary.size()}))
    {
        constexpr char hex[] = "0123456789abcdef";
        manifest += hex[value >> 4];
        manifest += hex[value & 15];
    }
    auto config = host.Config();
    config.BytecodeOnly = true;
    config.ReadScript = [](void* user, const char* path, uint8_t** data, std::size_t* size, bool* bytecode, VfsFreeFn* free) {
        const bool read = Host::Read(user, path, data, size, bytecode, free);
        *bytecode = std::string_view(path).ends_with(".luauc");
        return read;
    };
    REQUIRE(!host.Vm.Boot(config)); // No verification manifest.
    host.Scripts.emplace(ManifestPath, std::move(manifest));
    NumericFormulaHandle renewed;
    REQUIRE(host.Vm.RegisterNumericFormula(Path, 1, renewed) == Status::Ok);
    REQUIRE(renewed.RuntimeId != formula.RuntimeId);
    REQUIRE(host.Vm.Boot(config));
    double result = 0;
    const double input = 3.9;
    REQUIRE(host.Vm.EvaluateNumeric(renewed, {&input, 1}, result) == Status::Ok && result == 3);
    REQUIRE(host.Vm.Step(0.016, 1).Status == StepStatus::Ok);
    host.Vm.Shutdown();
    binary.back() ^= 1;
    REQUIRE(host.Vm.RegisterNumericFormula(Path, 1, renewed) == Status::Ok);
    REQUIRE(!host.Vm.Boot(config));

    LfRuntimeConfigC c{};
    lf_runtime_config_init(&c);
    c.WatchdogMs = 0;
    c.EnableNativeCodegen = 0;
    c.UserData = &host;
    c.ReadScript = [](void* user, const char* path, uint8_t** data, size_t* size, uint8_t* bytecode,
                       LfVfsFreeFn* release) -> int32_t {
        bool ignored = false;
        VfsFreeFn nativeFree = nullptr;
        const bool read = Host::Read(user, path, data, size, &ignored, &nativeFree);
        *bytecode = std::string_view(path).ends_with(".luauc");
        *release = nativeFree;
        return read;
    };
    binary.back() ^= 1;
    LfRuntime* runtime = lf_runtime_create(&c);
    REQUIRE(runtime && lf_runtime_register_core_schemas(runtime, 0) == 0);
    REQUIRE(lf_runtime_configure_numeric_eval(runtime, 1, 1024, 4096) == LF_NUMERIC_OK);
    LfNumericFormulaHandle handle{};
    REQUIRE(lf_runtime_register_numeric_formula(runtime, Path, 1, 0, &handle) == LF_NUMERIC_OK);
    REQUIRE(lf_runtime_boot(runtime) == 0);
    REQUIRE(lf_runtime_evaluate_numeric(runtime, handle, &input, 1, &result) == LF_NUMERIC_OK && result == 3);
    REQUIRE(lf_runtime_begin_step(runtime, 0.016, 1) == 0);
    REQUIRE(lf_runtime_evaluate_numeric(runtime, handle, &input, 1, &result) == LF_NUMERIC_BUSY);
    lf_runtime_end_step(runtime);
    struct DispatchContext { LfRuntime* Runtime; LfNumericFormulaHandle Handle; bool Called = false; } dispatch{runtime, handle};
    REQUIRE(lf_runtime_step_with_callback(runtime, 0.016, 2, [](void* user, const LfBufferSlice* slice, uint32_t frame) {
        auto& context = *static_cast<DispatchContext*>(user);
        const double value = 8.2;
        double result = 0;
        REQUIRE(lf_runtime_evaluate_numeric(context.Runtime, context.Handle, &value, 1, &result) == LF_NUMERIC_OK);
        REQUIRE(result == 8 && ReadUnaligned<FrameHeader>(slice->Data).FrameIndex == frame);
        context.Called = true;
    }, &dispatch) == 0 && dispatch.Called);
    lf_runtime_destroy(runtime);
}
}

int main()
{
    TestEvalAndFrameHealth();
    TestSharedFormulaBudgets();
    TestBootValidation();
    TestBytecodeAndCAbi();
}

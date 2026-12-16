// Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
#include "runtime_test_support.hpp"

#include "luauflow/c_api.h"
#include "luauflow/generated/CoreDeterminism.buffer.gen.hpp"
#include "luauflow/generated/CorePresentation.buffer.gen.hpp"
#include "luauflow/replay.hpp"
#include "../tools_native/replay_fixture.hpp"
#include "lua.h"
#include "luauflow_thirdparty_bridge.h"

#include <algorithm>

namespace
{
using namespace runtime_test;
namespace Det = lf::det;
namespace Presentation = lf::gen::CorePresentation;
namespace Movement = lf::gen::CoreDeterminism;

constexpr char EntrySource[] = "@luauflow/det_entry.luau";
constexpr char EntryBytecode[] = "@luauflow/det_entry.luauc";
constexpr char ManifestPath[] = "@luauflow-gen/det_verified.manifest";

struct World
{
    Host Vfs;
    Runtime Vm;
    RuntimeConfig Config = Vfs.Config();

    World()
    {
        LoadFrameworkScripts(Vfs, true);
        const auto directory = std::filesystem::path(__FILE__).parent_path().parent_path() / "Scripts/LuauFlow/det";
        for (const auto& file : std::filesystem::directory_iterator(directory))
            if (file.path().extension() == ".luau")
                Vfs.Scripts.emplace("@luauflow/det/" + file.path().filename().string(), ReadTextFile(file.path()));
        Core::RegisterSchema(Vm.GetSchemaRegistry());
        Config.DeterministicExecution = true;
        Config.EntryModule = "@luauflow/det_entry";
        Config.ReadScript = [](void* context, const char* path, std::uint8_t** data,
                                std::size_t* size, bool* bytecode, VfsFreeFn* release) {
            const bool found = Host::Read(context, path, data, size, bytecode, release);
            *bytecode = std::string_view(path).ends_with(".luauc");
            return found;
        };
    }

    void SetEntry(std::string_view setup)
    {
        Vfs.Scripts[EntrySource] = "local boot = require('@luauflow/boot')\n" + std::string(setup) + "\nreturn boot\n";
    }

    void Boot()
    {
        const bool ready = Vm.Boot(Config);
        if (!ready)
            std::fputs(Vfs.Log.c_str(), stderr);
        REQUIRE(ready);
    }
};

std::string Hex(Det::Sha256Digest digest)
{
    constexpr std::string_view digits = "0123456789abcdef";
    std::string result;
    for (const auto byte : digest)
    {
        result += digits[byte >> 4];
        result += digits[byte & 15];
    }
    return result;
}

std::span<const std::uint8_t> Bytes(std::string_view text)
{
    return {reinterpret_cast<const std::uint8_t*>(text.data()), text.size()};
}

void TestAst()
{
    std::string error;
    for (const auto* source : {
        "for k,v in {} do end", "local t = {}; for k,v in t do end",
        "for k,v in pairs({}) do end", "for k,v in next, {} do end",
        "for k,v in ipairs({}), {} do end", "local ipairs = function(t) return t end; for k,v in ipairs({}) do end",
        "local t = {iter = function(s) return s end}; for k,v in t.iter(t) do end",
        "local O = require('@luauflow/det/ordered'); O = {}; for k,v in O.iter({}) do end",
        "return 2 ^ 3", "local a = 2; a ^= 4", "return 1.5", "return 0.1", "return 1e-2",
        "local fx = require('@luauflow/det/fx'); fx.add(9007199254740993e0, 0)",
        "return 9007199254740993E+0",
        "return 0x20000000000001", "return 0x10000000000000000",
        "return loadstring", "return _G.loadstring", "return _G['loadstring']",
        "--!native\nreturn 1", "--!strict\r\n--!optimize 2\r\nreturn 1", "local = ;"
    })
    {
        REQUIRE(!Det::ValidateSource("@game/invalid.luau", source, error));
        REQUIRE(error.starts_with("@game/invalid.luau:"));
    }
    REQUIRE(Det::ValidateSource("@game/valid.luau", R"lua(
-- --!native, 1.5, and ^ are just comment text here
local seq = require("@luauflow/det/ordered")
for k, v in seq.iter(seq.new()) do end
for _, value in ipairs({ 0xdead, 0B10, 1_000, 100 }) do end
assert(9007199254740992 == 0x20000000000000)
return "loadstring ^ 1.5"
)lua", error));
    REQUIRE(error.empty());

    World world;
    for (const auto& [path, source] : world.Vfs.Scripts)
    {
        if (!path.starts_with("@luauflow/") && !path.starts_with("@luauflow-gen/"))
            continue;
        if (!Det::ValidateSource(path, source, error))
        {
            std::fputs(error.c_str(), stderr);
            REQUIRE(false);
        }
    }
    world.SetEntry("require('./invalid')");
    world.Vfs.Scripts["@luauflow/invalid.luau"] = "return 1e-2";
    REQUIRE(!world.Vm.Boot(world.Config));
    REQUIRE(world.Vfs.Log.find("@luauflow/invalid.luau:1:8: expected an integer literal") != std::string::npos);
}

void TestNativeAttributes()
{
    constexpr std::string_view generated = "@project/nested/ProjectDet.buffer.gen.luau";
    std::string error;
    for (const std::string_view source : {
        "--!native\n@native\nlocal function f() return math.sin(1) end\nreturn f",
        "@native\nfunction f() return math.sin(1) end\nreturn f",
        "return function() return @native function() return math.sin(1) end end"
    })
    {
        REQUIRE(!Det::ValidateSource(generated, source, error));
        REQUIRE(error.find("@native is forbidden") != std::string::npos);

        char* diagnostic = nullptr;
        std::size_t size = 0;
        const auto status = luauflow_compile_deterministic_safe(source.data(), source.size(), &diagnostic, &size);
        REQUIRE(status == LUAUFLOW_THIRDPARTY_COMPILE_ERROR && diagnostic);
        REQUIRE(std::string_view(diagnostic, size).find("@native is forbidden") != std::string_view::npos);
        luauflow_free_buffer(diagnostic);
    }
    REQUIRE(!Det::ValidateSource(generated, "--!optimize 2\nreturn 1", error));
    REQUIRE(!Det::ValidateSource("@project/../ProjectDet.buffer.gen.luau", "--!native\nreturn 1", error));
    REQUIRE(Det::ValidateSource("@project/nested/_manifest.gen.luau", "--!native\nreturn {}", error));

    const auto compile = [](std::string_view header) {
        const std::string source = std::string(header) + "\nreturn math.sin(1)";
        char* compiled = nullptr;
        std::size_t size = 0;
        REQUIRE(luauflow_compile_deterministic_safe(source.data(), source.size(), &compiled, &size) ==
            LUAUFLOW_THIRDPARTY_OK);
        std::string bytecode(compiled, size);
        luauflow_free_buffer(compiled);
        return bytecode;
    };
    const auto plain = compile("-- comment");
    REQUIRE(compile("--!native") == plain && compile("--!optimize 2") == plain);
}

void TestCustomProtocol()
{
    World world;
    constexpr std::string_view imports[] = {"Core"};
    REQUIRE(world.Vm.GetSchemaRegistry().Register("ProjectDet", 0x123456789ABCDEF0ull, imports, true, {}, {}) ==
        SchemaStatus::Ok);
    REQUIRE(world.Vm.RegisterScriptRoot("project", "unused"));
    world.Vfs.Scripts["@project/nested/ProjectDet.buffer.gen.luau"] = R"lua(--!strict
--!native
-- AUTO-GENERATED by LuauFlowBufferGen.py from ProjectDet.buffer.yaml. DO NOT EDIT.
return table.freeze({
    Module = "ProjectDet", Deterministic = true, Imports = table.freeze({ "Core" }),
    SchemaHashHi = 0x12345678, SchemaHashLo = 0x9ABCDEF0,
    Id = table.freeze({}), Meta = table.freeze({}),
})
)lua";
    world.Vfs.Scripts[EntrySource] = R"lua(
local schema = require('@luauflow/schema')
local protocol = require('@project/nested/ProjectDet.buffer.gen')
schema.register(protocol, {})
local boot = require('@luauflow/boot')
assert(boot.modules.ProjectDet == protocol)
return boot
)lua";
    world.Boot();
    REQUIRE(world.Vm.Step(0.05, 1).Status == StepStatus::Ok);
}

void TestHostAstValidator()
{
    struct Validator
    {
        bool Accept = true;
        unsigned EntryCalls = 0;
    } validator;
    World world;
    REQUIRE(world.Vm.RegisterDeterministicScriptValidator(
        [](void* context, const char* path, const char*, std::size_t) {
            auto& validator = *static_cast<Validator*>(context);
            if (std::string_view(path) != EntrySource)
                return true;
            ++validator.EntryCalls;
            return validator.Accept;
        }, &validator));
    world.SetEntry("local fx = require('@luauflow/det/fx'); fx.add(9007199254740993, 0)");
    REQUIRE(!world.Vm.Boot(world.Config) && world.Vm.GetState() == RuntimeState::Faulted);
    REQUIRE(validator.EntryCalls == 0);
    REQUIRE(world.Vfs.Log.find("expected an integer literal parsed exactly") != std::string::npos);

    world.SetEntry("local fx = require('@luauflow/det/fx'); assert(fx.add(9007199254740992, 0) == 9007199254740992)");
    validator.Accept = false;
    REQUIRE(!world.Vm.Boot(world.Config) && validator.EntryCalls == 1);
    REQUIRE(world.Vfs.Log.find("failed deterministic AST validation by the registered validator") != std::string::npos);
    validator.Accept = true;
    world.Boot();
    REQUIRE(validator.EntryCalls == 2);
}

void TestDeterministicLibraries()
{
    World world;
    world.SetEntry(R"lua(
local format = string.format
assert(format('%% %s %q %-3c %+d %i %u %x %08X', 'txt', 'str', 65, 2, -3, 4, 15, 15)
    == '% txt "str" A   +2 -3 4 f 0000000F')
assert(format('%.3s %.4d', 'abcd', 12) == 'abc 0012')
assert(format('%d %i', -9007199254740992, 9007199254740992) == '-9007199254740992 9007199254740992')
assert(format('%c%c', 0, 255) == string.char(0, 255))
assert(format('%%* %s\0%d', 'ok', 42) == '%* ok\0' .. '42')
for _, conversion in ipairs({'%f', '%e', '%E', '%g', '%G', '%a', '%A', '%*', '%o', '%p', '%n', '%ld',
    '%1.2f', '%*d', '%08*d', '%1$d', '%', '%\0d', '%#d', '%0s', '%.1c'}) do
    assert(not pcall(format, conversion, 1), conversion)
end
for _, conversion in ipairs({'%c', '%d', '%i', '%u', '%x', '%X'}) do
    for _, value in ipairs({0 / 0, math.huge, -math.huge, 3 / 2, 9007199254740994, -9007199254740994, '5'}) do
        assert(not pcall(format, '%% %s ' .. conversion, 'ok', value), conversion)
    end
end
assert(not pcall(format, '%c', -1) and not pcall(format, '%c', 256))
assert(not pcall(format, '%d %x', 1))

for _, mode in ipairs({'k', 'v', 'kv', '', false, 0, {}}) do
    local rejected = { __mode = mode }
    local target = {}
    assert(not pcall(setmetatable, target, rejected))
    assert(getmetatable(target) == nil and not table.isfrozen(rejected))
end
local mt = { __index = { value = 42 }, __tostring = function() return 'ordinary' end }
local target = {}
assert(setmetatable(target, mt) == target and getmetatable(target) == mt)
assert(target.value == 42 and getmetatable(target).__tostring(target) == 'ordinary')
assert(table.isfrozen(mt))
assert(not pcall(function() mt.__mode = 'v' end))
assert(not pcall(rawset, getmetatable(target), '__mode', 'k'))
assert(rawget(mt, '__mode') == nil)
assert(setmetatable({}, mt).value == 42)
assert(setmetatable(target, nil) == target and getmetatable(target) == nil)
local protected = setmetatable({}, { __metatable = 'protected' })
assert(getmetatable(protected) == 'protected' and not pcall(setmetatable, protected, nil))
)lua");
    world.Boot();
}

void TestManifest()
{
    REQUIRE(Hex(Det::ComputeSha256(Bytes(""))) == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    REQUIRE(Hex(Det::ComputeSha256(Bytes("abc"))) == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    REQUIRE(Hex(Det::ComputeSha256(Bytes("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq"))) ==
        "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
    REQUIRE(Hex(Det::ComputeSha256(Bytes(std::string(1000000, 'a')))) ==
        "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");

    World world;
    world.SetEntry("assert(LF.det.frame() == 0)");
    const auto& source = world.Vfs.Scripts.at(EntrySource);
    std::string error;
    REQUIRE(Det::ValidateSource(EntrySource, source, error));
    char* compiled = nullptr;
    std::size_t size = 0;
    REQUIRE(luauflow_compile_deterministic_safe(source.data(), source.size(), &compiled, &size) == LUAUFLOW_THIRDPARTY_OK);
    const std::string bytecode(compiled, size);
    luauflow_free_buffer(compiled);
    const std::string line = std::string(EntryBytecode) + "\t" + Hex(Det::ComputeSha256(Bytes(bytecode)));
    const std::string manifest = "# validated bytecode\r\n\r\n" + line + " # entry\r\n";

    Det::VerifiedBytecodeManifest parsed;
    REQUIRE(parsed.Parse(manifest, error) && parsed.Verify(EntryBytecode, Bytes(bytecode), error));
    REQUIRE(!parsed.Parse(line + "\n" + line, error));
    REQUIRE(parsed.Verify(EntryBytecode, Bytes(bytecode), error));
    REQUIRE(!parsed.Parse("@luauflow/../det_entry.luauc " + line.substr(line.find('\t') + 1), error));

    world.Vfs.Scripts.erase(EntrySource);
    world.Vfs.Scripts[EntryBytecode] = bytecode;
    world.Vfs.Scripts[ManifestPath] = manifest;
    world.Boot();
    REQUIRE(world.Vm.Step(0.05, 1).Status == StepStatus::Ok);
    world.Vm.Shutdown();
    world.Vfs.Scripts[EntryBytecode].back() ^= 1;
    world.SetEntry("error('unexpected source fallback')");
    REQUIRE(!world.Vm.Boot(world.Config) && world.Vfs.Log.find("SHA-256 mismatch") != std::string::npos);
    REQUIRE(world.Vfs.Log.find("unexpected source fallback") == std::string::npos);
    world.Vfs.Scripts[EntryBytecode] = bytecode;
    world.Vfs.Scripts[ManifestPath] = "# missing entry\n";
    REQUIRE(!world.Vm.Boot(world.Config) && world.Vfs.Log.find("missing from det_verified.manifest") != std::string::npos);

    LfRuntimeConfigC config;
    lf_runtime_config_init(&config);
    config.EntryModule = world.Config.EntryModule;
    config.DeterministicExecution = 1;
    config.UserData = &world.Vfs;
    config.ReadScript = [](void* context, const char* path, std::uint8_t** data, std::size_t* size,
                            std::uint8_t* bytecode, LfVfsFreeFn* release) -> std::int32_t {
        bool unused = false;
        const bool found = Host::Read(context, path, data, size, &unused, release);
        *bytecode = std::string_view(path).ends_with(".luauc");
        return found;
    };
    auto* runtime = lf_runtime_create(&config);
    REQUIRE(runtime && lf_runtime_configure_determinism(runtime, 123, 50000) == 0);
    REQUIRE(lf_runtime_register_core_schemas(runtime, 0) == 0);
    REQUIRE(lf_runtime_register_deterministic_manifest(runtime, "invalid", 7) != 0);
    REQUIRE(lf_runtime_register_deterministic_manifest(runtime, manifest.data(), manifest.size()) == 0);
    REQUIRE(lf_runtime_boot(runtime) == 0);
    std::uint64_t hash = 0;
    Det::RngState global;
    REQUIRE(lf_runtime_get_frame_hash(runtime, 0, &hash) == -1);
    REQUIRE(lf_runtime_get_global_rng_state(runtime, global.data()) == 0);
    REQUIRE(lf_runtime_set_global_rng_state(runtime, global.data()) == 0);
    REQUIRE(lf_runtime_begin_step(runtime, 0.05, 0) == 0);
    lf_runtime_end_step(runtime);
    REQUIRE(lf_runtime_get_frame_hash(runtime, 0, &hash) == 0 && hash != 0);
    REQUIRE(lf_runtime_begin_step(runtime, 0.05, 2000) == 0);
    lf_runtime_end_step(runtime);
    REQUIRE(lf_runtime_get_frame_hash(runtime, 0, &hash) == 0);
    lf_runtime_destroy(runtime);

    REQUIRE(world.Vm.RegisterDeterministicManifest(manifest));
    world.Boot();

    World packaged;
    packaged.SetEntry("assert(LF.det.frame() == 0)");
    decltype(packaged.Vfs.Scripts) packedScripts;
    std::string packedManifest;
    for (const auto& [path, script] : packaged.Vfs.Scripts)
    {
        if (path.starts_with("@spec/"))
            continue;
        REQUIRE(Det::ValidateSource(path, script, error));
        REQUIRE(luauflow_compile_deterministic_safe(script.data(), script.size(), &compiled, &size) == LUAUFLOW_THIRDPARTY_OK);
        const std::string bytecodePath = path + "c";
        const auto& staged = packedScripts.emplace(bytecodePath, std::string(compiled, size)).first->second;
        luauflow_free_buffer(compiled);
        packedManifest += bytecodePath + "\t" + Hex(Det::ComputeSha256(Bytes(staged))) + "\n";
    }
    packedScripts["@luauflow-gen/deterministic_verified.manifest"] = std::move(packedManifest);
    packedScripts["@luauflow-gen/numeric_verified.manifest"] = "# No formulas needed by this World\n";
    packaged.Vfs.Scripts = std::move(packedScripts);
    // Verified loading supplements the deterministic manifest and sees real Luau bytecode.
    World verified;
    verified.Vfs.Scripts = packaged.Vfs.Scripts;
    verified.Config.ReadScriptEx = [](void* context, const char* path, std::uint8_t** data,
        std::size_t* bytes, bool* compiledFlag, VfsFreeFn* release) {
        if (!Host::Read(context, path, data, bytes, compiledFlag, release)) return ScriptReadResult::Missing;
        *compiledFlag = std::string_view(path).ends_with(".luauc");
        return ScriptReadResult::Found;
    };
    RuntimePolicy policy;
    policy.RulesHash = 101;
    policy.Load = ScriptLoadPolicy::VerifiedBytecodeOnly;
    policy.UserData = &verified.Vfs;
    policy.ValidateScript = [](void* context, const ScriptValidationContext& request) -> std::int32_t {
        const auto& files = static_cast<Host*>(context)->Scripts;
        const auto it = files.find(request.Path);
        return request.IsBytecode && it != files.end() && it->second.size() == request.Size &&
            std::memcmp(it->second.data(), request.Data, request.Size) == 0;
    };
    REQUIRE(verified.Vm.SetPolicy(policy));
    verified.Boot();
    REQUIRE(verified.Vm.Step(0.05, 1).Status == StepStatus::Ok && verified.Vm.GetPolicyHash() != 0);
    verified.Vm.Shutdown();

    packaged.Config.BytecodeOnly = true;
    packaged.Boot();
    REQUIRE(packaged.Vm.Step(0.05, 1).Status == StepStatus::Ok);
    packaged.Vm.Shutdown();

    REQUIRE(packaged.Vm.RegisterDeterministicScriptValidator(
        [](void*, const char*, const char*, std::size_t) { return true; }, nullptr));
    REQUIRE(!packaged.Vm.Boot(packaged.Config));
    REQUIRE(packaged.Vm.GetState() == RuntimeState::Faulted && packaged.Vfs.Bytes == 0);
    REQUIRE(packaged.Vfs.Log.find("Deterministic BytecodeOnly boot cannot run the registered script validator") != std::string::npos);
    packaged.Config.BytecodeOnly = false;
    REQUIRE(!packaged.Vm.Boot(packaged.Config)); // A custom VFS may still supply bytecode in mixed mode.
    REQUIRE(packaged.Vfs.Log.find("deterministic bytecode cannot run the registered script validator") != std::string::npos);
}

struct MockObservations final : IQueryProvider
{
    explicit MockObservations(int value) : Value(value) {}
    int Value;
    unsigned Calls = 0;
    NativeFnMeta Function{"localObservation", "() -> number", Query, this, false};

    static int Query(lua_State* state, Runtime&, void* userdata)
    {
        auto& host = *static_cast<MockObservations*>(userdata);
        ++host.Calls;
        lua_pushnumber(state, host.Value);
        return 1;
    }

    const NativeFnMeta* GetFunctions(std::size_t& count) const override
    {
        count = 1;
        return &Function;
    }
};

void PrepareReplay(World& world, MockObservations& observations, ActionCatalog& catalog)
{
    REQUIRE(world.Vm.RegisterQueryProvider(&observations));
    Presentation::RegisterSchema(world.Vm.GetSchemaRegistry());
    REQUIRE(catalog.Register({world.Vm.InternName("HitReact"), 2, 350}, "HitReact"));
    REQUIRE(catalog.Register({world.Vm.InternName("Attack"), 1, 600}, "Attack"));
    REQUIRE(catalog.ComputeHash() == 0x7B6BC32079D18C4Bull);
    world.Config.ActionCatalog = &catalog;
    world.Config.WatchdogMs = 1;
    world.Config.MatchSeed = 0;
    world.SetEntry(R"lua(
local LF = require('@luauflow/core')
local Core = require('@luauflow-gen/Core.buffer.gen')
local Wire = require('@luauflow/wire')
local Step = require('@luauflow/step')
require('@luauflow/presentation')
assert(pairs == nil and next == nil and os == nil and tick == nil and vector == nil)
assert(math.random == nil and math.randomseed == nil and math.sin == nil and math.sqrt == nil)
assert(LF.query.localObservation == nil and table.foreach == nil and buffer.readf32 == nil)
assert(LF.actionId(LF.name("Attack")) == 1 and LF.actionId(LF.name("HitReact")) == 2)
local name = LF.name("det_unit")
local det = assert(LF.det)
Step.onPostStep(function()
    assert(det.dt() == 50 and det.frame() == LF.frame())
    local param = det.randRange(-2147483648, 2147483647)
    assert(Core.write_EmitSignal(Wire.out, 0, name, param, 0))
end)
)lua");
    world.Boot();
    REQUIRE(catalog.IsFrozen() && world.Vm.GetNameTable().IsFrozen());
}

void TestReplay()
{
    ActionCatalog aCatalog, bCatalog;
    MockObservations aProvider(33), bProvider(-19);
    World a, b;
    PrepareReplay(a, aProvider, aCatalog);
    PrepareReplay(b, bProvider, bCatalog);
    std::uint64_t firstHash = 0;
    for (std::uint32_t frame = 1; frame <= 10000; ++frame)
    {
        REQUIRE(a.Vm.Step(0.05, frame).MessageCount == 1 && b.Vm.Step(0.05, frame).MessageCount == 1);
        REQUIRE(a.Vm.GetLastFrameHash() != 0 && a.Vm.GetLastFrameHash() == b.Vm.GetLastFrameHash());
        if (frame == 1)
            firstHash = a.Vm.GetLastFrameHash();
    }
    REQUIRE(aProvider.Calls == 0 && bProvider.Calls == 0);
    REQUIRE(a.Vm.Reboot() && a.Vm.Step(0.05, 1).Status == StepStatus::Ok && a.Vm.GetLastFrameHash() == firstHash);

    a.Vm.Shutdown();
    a.SetEntry("local LF = require('@luauflow/core'); require('@luauflow/step').onPostStep(function() LF.name('UnknownAtRuntime') end)");
    a.Boot();
    REQUIRE(a.Vm.InternName("UnknownAtRuntime") == 0);
    REQUIRE(a.Vm.Step(0.05, 1).Status == StepStatus::Faulted);
    REQUIRE(a.Vfs.Log.find("Name was not interned") != std::string::npos);
}

void TestBudget()
{
    World world;
    world.Config.MaxDeterministicInstructions = 5000;
    world.SetEntry(R"lua(
local Step = require('@luauflow/step')
local function spin(limit)
    local count = 0
    while count < limit do count += 1 end
end
Step.onPostStep(function()
    if LF.det.frame() == 3 then
        pcall(spin, 10000)
    else
        spin(4000)
    end
end)
)lua");
    world.Boot();
    REQUIRE(world.Vm.Step(0.05, 1).Status == StepStatus::Ok);
    REQUIRE(world.Vm.Step(0.05, 2).Status == StepStatus::Ok);
    REQUIRE(world.Vm.Step(0.05, 3).Status == StepStatus::Faulted);
    REQUIRE(world.Vfs.Log.find("deterministic instruction budget exceeded") != std::string::npos);

    world.SetEntry("local n = 0; while n < 10000 do n += 1 end");
    REQUIRE(!world.Vm.Boot(world.Config) && world.Vfs.Log.find("budget exceeded during Boot") != std::string::npos);
}

void TestFixedVectors()
{
    std::string astError;
    REQUIRE(!Det::ValidateSource(EntrySource, "local fx = require('@luauflow/det/fx'); fx.add(9007199254740993e0, 0)",
        astError));
    REQUIRE(astError.find("expected an integer literal parsed exactly") != std::string::npos);
    constexpr auto limit = Fixed::MaxRaw;
    std::int64_t result = 0;
    REQUIRE(Det::FixedAdd(limit - 1, 1, result) && result == limit);
    REQUIRE(!Det::FixedAdd(limit, 1, result) && result == limit);
    REQUIRE(!Det::FixedAdd(-limit - 1, 0, result) && !Det::FixedAdd(limit + 1, 0, result));
    REQUIRE(Det::FixedSub(-limit, 0, result) && result == -limit);
    REQUIRE(!Det::FixedSub(-limit, 1, result) && result == -limit);
    REQUIRE(Det::FixedAdd(-limit, 1, result) && result == -limit + 1);
    REQUIRE(Det::FixedMul(3, 9007199254736666, result) && result == 2702159776420);
    REQUIRE(Det::FixedMul(-3, 9007199254736666, result) && result == -2702159776420);
    REQUIRE(Det::FixedMul(-1, 9999, result) && result == 0);
    REQUIRE(Det::FixedMul(limit, -Fixed::Scale, result) && result == -limit);
    REQUIRE(!Det::FixedMul(limit, limit, result));
    REQUIRE(Det::FixedDiv(-10000, 30000, result) && result == -3333);
    REQUIRE(Det::FixedDiv(limit, Fixed::Scale, result) && result == limit);
    REQUIRE(!Det::FixedDiv(limit, 1, result) && !Det::FixedDiv(1, 0, result));
    REQUIRE(Det::FixedSqrt(20000, result) && result == 14142);
    REQUIRE(Det::FixedSqrt(limit, result) && result == 9490626562);
    REQUIRE(!Det::FixedSqrt(-1, result));
    REQUIRE(Det::FixedSin(5236) == 5000 && Det::FixedSin(-7854) == -7071);
    REQUIRE(Det::FixedSin(15708) == 10000 && Det::FixedSin(47124) == -10000);
    REQUIRE(Det::FixedSin(limit) == Det::FixedSin(limit % 62832));
    REQUIRE(Det::FixedCos(31416) == -10000 && Det::FixedCos(7854) == 7071);
    REQUIRE(Det::FixedAtan2(-1, 1) == -7854 && Det::FixedAtan2(1, -1) == 23562);
    REQUIRE(Det::FixedAtan2(1, 2) == 4636 && Det::FixedAtan2(0, -1) == Det::FixedPi);
    REQUIRE(Det::FixedAtan2(0, 0) == 0);

    Det::Rng rng(0);
    REQUIRE(rng.Next() == 0x99EC5F36CB75F2B4ull);
    std::array<std::uint8_t, 32> checkpoint{};
    for (std::size_t i = 0; i < rng.State.size(); ++i)
        for (unsigned j = 0; j < 8; ++j)
            checkpoint[8 * i + j] = static_cast<std::uint8_t>(rng.State[i] >> (8 * j));
    Det::Rng restored(42);
    restored.State.fill(0);
    for (std::size_t i = 0; i < restored.State.size(); ++i)
        for (unsigned j = 0; j < 8; ++j)
            restored.State[i] |= std::uint64_t{checkpoint[8 * i + j]} << (8 * j);
    for (int i = 0; i < 256; ++i)
        REQUIRE(rng.Next() == restored.Next());
}

void TestLuauFixedAndEntityRng()
{
    World world;
    world.SetEntry(R"lua(
local Fx = require('@luauflow/det/fx')
local Ordered = require('@luauflow/det/ordered')
local LF = require('@luauflow/core')
local Wire = require('@luauflow/wire')
local Entity = require('@luauflow/entity')
local HFSM = require('@luauflow/hfsm')
local Step = require('@luauflow/step')
HFSM.register(LF.name("RngEntity"), HFSM.define({
    name = "RngEntity", initial = "Idle", stateNames = { "Idle" }, states = { Idle = {} },
}))
local det = assert(LF.det)
local limit = 9007199254740992
assert(Fx.mul(3, 9007199254736666) == 2702159776420)
assert(not pcall(Fx.add, limit, 1) and not pcall(Fx.sub, -limit, 1))
assert(not pcall(Fx.sqrt, -1) and not pcall(Fx.div, 1, 0) and not pcall(Fx.mul, 1 / 2, 10000))
assert(1 / Fx.add(-0, 0) == math.huge and Fx.sub(-limit, -1) == -limit + 1)
assert(Fx.cos(Fx.PI) == -10000 and Fx.sin(Fx.PI / 2) == 10000 and Fx.atan2(-1, 0) == -Fx.PI / 2)
local wire = buffer.create(8)
buffer.writei32(wire, 4, -0x200000)
assert(Wire.readFixed(wire, 0) == -limit)
buffer.writeu32(wire, 0, 1)
assert(Wire.readFixed(wire, 0) == -limit + 1)
buffer.writei32(wire, 4, -0x200001)
buffer.writeu32(wire, 0, 0xffffffff)
assert(not pcall(Wire.readFixed, wire, 0))
buffer.writei32(wire, 4, 0x200000)
assert(not pcall(Wire.readFixed, wire, 0))
buffer.writeu32(wire, 0, 0)
assert(Wire.readFixed(wire, 0) == limit)
Wire.writeFixed(wire, 0, -0)
assert(buffer.readu32(wire, 0) == 0 and buffer.readu32(wire, 4) == 0)

local map = Ordered.new()
Ordered.set(map, "b", "!")
Ordered.set(map, "a", "?")
Ordered.set(map, 2, "B")
Ordered.set(map, 1, "A")
Ordered.set(map, "a", "C")
assert(Ordered.size(map) == 4 and Ordered.get(map, "a") == "C")
assert(Ordered.delete(map, "b") and not Ordered.delete(map, "b"))
local text = ""
for key, value in Ordered.iter(map) do
    text ..= value
    Ordered.delete(map, key)
end
assert(text == "ABC" and Ordered.size(map) == 0)
Ordered.set(map, "x", "x")
Ordered.clear(map)
assert(Ordered.size(map) == 0 and Ordered.get(map, "x") == nil)

assert(det.rand() == 0x99ec5f36)
local ids = {}
Entity.onSpawn(function(ctx)
    ids[#ids + 1] = ctx.id
end)
Step.onPostStep(function()
    if det.frame() == 1 then
        local first, second = ids[1], ids[2]
        assert(first and second)
        local handle = LF.entity(first).handle
        assert(det.rand(handle) == det.rand(second))
        local lhs, rhs = det.randRange(-limit, limit, first), det.randRange(-limit, limit, second)
        assert(lhs == rhs and lhs >= -limit and lhs <= limit)
    elseif det.frame() == 2 then
        assert(det.randRange(19, 19, ids[2]) == 19)
    else
        assert(not pcall(det.rand, ids[1]))
        assert(det.rand(ids[3]) == det.rand(ids[4]))
    end
end)
)lua");
    world.Boot();
    const auto script = world.Vm.GetNameTable().Find("RngEntity");
    REQUIRE(script != 0);
    const auto first = world.Vm.CreateEntity(HostType::Virtual, script, 0, 0, 42);
    REQUIRE(!first.IsZero() && !world.Vm.CreateEntity(HostType::Virtual, script, 0, 0, 42).IsZero());
    REQUIRE(world.Vm.Step(0.025, 1).Status == StepStatus::Ok);
    REQUIRE(world.Vm.DestroyEntity(first, 0) && world.Vm.Step(0.025, 2).Status == StepStatus::Ok);
    REQUIRE(!world.Vm.CreateEntity(HostType::Virtual, script, 0, 0, 42).IsZero());
    REQUIRE(!world.Vm.CreateEntity(HostType::Virtual, script, 0, 0, 42).IsZero());
    REQUIRE(world.Vm.Step(0.025, 3).Status == StepStatus::Ok);
}

std::vector<MessageView> Messages(BufferSlice bytes)
{
    REQUIRE(bytes.Size >= sizeof(FrameHeader));
    const auto header = ReadUnaligned<FrameHeader>(bytes.Data);
    std::vector<MessageView> messages;
    std::size_t offset = sizeof(FrameHeader);
    for (std::uint32_t i = 0; i < header.MessageCount; ++i)
    {
        REQUIRE(bytes.Size - offset >= sizeof(MessageHeader));
        const auto message = ReadUnaligned<MessageHeader>(bytes.Data + offset);
        offset += sizeof(MessageHeader);
        REQUIRE(bytes.Size - offset >= message.PayloadSize);
        messages.push_back({message.MessageId, message.PayloadSize, message.GetTarget(), bytes.Data + offset});
        offset += message.PayloadSize;
    }
    REQUIRE(bytes.Size == offset);
    return messages;
}

void TestDeterministicActionTiming()
{
    const auto run = [] {
        ActionCatalog catalog;
        World world;
        Presentation::RegisterSchema(world.Vm.GetSchemaRegistry());
        world.Config.EnableCoreDeterministicSim = true;
        REQUIRE(catalog.Register({world.Vm.InternName("Attack"), 1, 600}, "Attack"));
        REQUIRE(catalog.Register({world.Vm.InternName("ZeroDuration"), 2, 0}, "ZeroDuration"));
        world.Config.ActionCatalog = &catalog;
        world.SetEntry(R"lua(
local LF = require('@luauflow/core')
local Step = require('@luauflow/step')
local Entity = require('@luauflow/entity')
local HFSM = require('@luauflow/hfsm')
local Wire = require('@luauflow/wire')
local P = require('@luauflow-gen/CorePresentation.buffer.gen')
local attack, empty, absent = LF.name('Attack'), LF.name('ZeroDuration'), LF.name('Absent')
local actors = {}
HFSM.register(LF.name('TimedAction'), HFSM.define({
    name = 'TimedAction', initial = 'Idle', stateNames = { 'Idle' }, states = { Idle = {} },
}))
Entity.onSpawn(function(ctx) actors[#actors + 1] = ctx.id end)
Step.onPostStep(function()
    if LF.frame() == 1 then
        assert(P.write_PlayAction(Wire.out, actors[1], 1, attack, 0))
        assert(P.write_PlayAction(Wire.out, actors[2], 1, attack, 1600))
        assert(P.write_PlayAction(Wire.out, actors[3], 1, empty, 1000))
        assert(P.write_PlayAction(Wire.out, actors[4], 1, absent, 1000))
    end
end)
)lua");
        world.Boot();
        const auto script = world.Vm.GetNameTable().Find("TimedAction");
        std::array<Handle, 4> handles{};
        for (auto& handle : handles)
            handle = world.Vm.CreateEntity(HostType::Virtual, script, 0, 0);
        std::vector<std::uint64_t> hashes;
        for (std::uint32_t frame = 1; frame <= 10; ++frame)
        {
            REQUIRE(world.Vm.BeginStep(0.05, frame).Status == StepStatus::Ok);
            if (frame == 1)
            {
                ActionTicket unused;
                REQUIRE(world.Vm.AcquireActionTicket(1, unused) == lf::LF_TICKET_NO_TICKET_VALID && unused.Token == 0);
                REQUIRE(world.Vm.SubmitActionDone({world.Vm.GetRuntimeId(), handles[1], 1, 1, 0},
                    Core::ActionResult::Failed) == BufferStatus::ForbiddenMessage);
            }
            std::vector<Handle> done;
            for (const auto& message : Messages(world.Vm.GetInboundView()))
                if (const auto receipt = message.ReadAs<Core::ActionDone>())
                {
                    REQUIRE(receipt->Token == 1 && receipt->HostEpoch == 1);
                    REQUIRE(receipt->Result == (frame == 2 ? Core::ActionResult::Failed : Core::ActionResult::Succeeded));
                    done.push_back(message.Target);
                }
            if (frame == 2)
                REQUIRE(done == std::vector<Handle>({handles[0], handles[2], handles[3]}));
            else if (frame == 9) // ceil(375 / 50) ticks, then the next inbound window.
                REQUIRE(done == std::vector<Handle>({handles[1]}));
            else
                REQUIRE(done.empty());
            hashes.push_back(world.Vm.GetLastFrameHash());
            world.Vm.EndStep();
        }
        return hashes;
    };
    const auto a = run();
    REQUIRE(a == run());

    Det::ReplayRecording replay, decoded;
    std::vector<std::uint8_t> bytes;
    std::string error, dump;
    std::vector<std::uint64_t> hashes;
    REQUIRE(replay_fixture::Generate(2, replay, error));
    REQUIRE(replay.Header.ActionCatalogHash == 0x7B6BC32079D18C4Bull);
    replay.Header.ActionCatalogHash ^= 1;
    REQUIRE(Det::EncodeReplay(replay, bytes, error) && Det::DecodeReplay(bytes, decoded, error));
    REQUIRE(replay_fixture::Verify(decoded, 0, hashes, dump, error) == replay_fixture::VerifyStatus::InvalidRecording);
    REQUIRE(error == "ActionCatalogHash mismatch" && hashes.empty());
}

void TestMovementAndCheckpointRestore(bool custom = false)
{
    World world;
    if (custom) world.Config.QueueConfig = lf::RuntimeQueueConfig::ObjectOnly(256);
    Movement::RegisterSchema(world.Vm.GetSchemaRegistry());
    world.Config.EnableCoreDeterministicSim = true;
    world.SetEntry(R"lua(
local LF = require('@luauflow/core')
local Step = require('@luauflow/step')
local Entity = require('@luauflow/entity')
local HFSM = require('@luauflow/hfsm')
local Wire = require('@luauflow/wire')
local Core = require('@luauflow-gen/Core.buffer.gen')
local M = require('@luauflow-gen/CoreDeterminism.buffer.gen')
local actors = {}
HFSM.register(LF.name('MovementActor'), HFSM.define({
    name = 'MovementActor', initial = 'Idle', stateNames = { 'Idle' }, states = { Idle = {} },
}))
Entity.onSpawn(function(ctx) actors[#actors + 1] = ctx.id end)
Step.onPostStep(function()
    local frame = LF.frame()
    if frame == 1 then
        assert(M.write_MoveToFixed(Wire.out, actors[1], 1, 750, 0, 0, 250, 0))
        assert(M.write_MoveToEntityFixed(Wire.out, actors[2], 1, actors[5], 0, 0))
        assert(M.write_MoveToFixed(Wire.out, actors[3], 1, 10000, 0, 0, 0, 0))
        assert(M.write_MoveToFixed(Wire.out, actors[4], 1, -9007199254740992, 0, 0, 0, 0))
    elseif frame == 2 then
        assert(M.write_StopMoveFixed(Wire.out, actors[3]))
        assert(Core.write_CancelAction(Wire.out, actors[4], 1))
        assert(M.write_MoveToEntityFixed(Wire.out, actors[1], 2, actors[5], 0, 0))
    elseif frame == 3 then
        assert(M.write_MoveToFixed(Wire.out, actors[3], 2, 10000, 0, 0, 0, 0))
    elseif frame == 4 then
        assert(Core.write_CancelAction(Wire.out, actors[3], 2))
        assert(M.write_MoveToFixed(Wire.out, actors[3], 3, 10000, 0, 0, 0, 0))
    end
end)
)lua");
    world.Boot();
    const auto script = world.Vm.GetNameTable().Find("MovementActor");
    auto* sim = world.Vm.GetDeterministicSim();
    REQUIRE(sim);
    std::array<Handle, 5> handles{};
    for (auto& handle : handles)
        handle = world.Vm.CreateEntity(HostType::Virtual, script, 0, 0, 41);
    REQUIRE(sim->SetPosition(handles[3].GetEntityId(), {{Fixed::MaxRaw}, {}, {}}));
    REQUIRE(sim->SetPosition(handles[4].GetEntityId(), {{10000}, {}, {}}));
    const auto idleState = sim->SaveState();
    REQUIRE(world.Vm.Step(0.05, 1).Status == StepStatus::Ok);
    FixedVec3 pos;
    REQUIRE(sim->GetPosition(handles[0].GetEntityId(), pos) && pos.X.Raw == 500);
    REQUIRE(sim->GetPosition(handles[3].GetEntityId(), pos) && pos.X.Raw == Fixed::MaxRaw - 500);
    const auto checkpoint = Det::CaptureCheckpoint(world.Vm, 1);
    REQUIRE(!checkpoint.empty());
    const auto state = sim->SaveState();
    REQUIRE(!sim->LoadState(std::span{state}.first(state.size() - 1)) && sim->SaveState() == state);
    REQUIRE(!sim->LoadState(idleState) && sim->SaveState() == state);
    const Det::RngState changed{1, 2, 3, 4};
    REQUIRE(world.Vm.SetGlobalRngState(changed));
    REQUIRE(world.Vm.SetEntityRngState(handles[1].GetEntityId(), changed));
    REQUIRE(!world.Vm.SetEntityRngState(handles[1].GetEntityId(), {}));
    REQUIRE(sim->SetPosition(handles[1].GetEntityId(), {}));
    REQUIRE(Det::CaptureCheckpoint(world.Vm, 1) != checkpoint);
    REQUIRE(Det::RestoreCheckpoint(world.Vm, 1, checkpoint));
    REQUIRE(Det::CaptureCheckpoint(world.Vm, 1) == checkpoint);
    REQUIRE(sim->GetPosition(handles[1].GetEntityId(), pos) && pos.X.Raw == 500);
    REQUIRE(world.Vm.DestroyEntity(handles[4], 0));
    REQUIRE(world.Vm.BeginStep(0.05, 2).Status == StepStatus::Ok);
    auto messages = Messages(world.Vm.GetInboundView());
    REQUIRE(messages.size() == 2 && messages[0].Target == handles[0]);
    const auto success = messages[0].ReadAs<Core::ActionDone>();
    REQUIRE(success && success->Result == Core::ActionResult::Succeeded);
    ActionTicket ticket;
    REQUIRE(world.Vm.AcquireActionTicket(2, ticket) == lf::LF_TICKET_INVALID && ticket.Token == 0);
    REQUIRE(world.Vm.GetActiveActionToken(handles[3]) == 0);
    world.Vm.EndStep();
    Handle rebound;
    std::uint16_t epoch = 0;
    bool issued = false;
    REQUIRE(world.Vm.Rebind(handles[3], HostType::Mass, 0, Core::MigrationHandoffPolicy::ContinueExisting,
        rebound, epoch, ticket, issued));
    REQUIRE(rebound.GetEntityId() == handles[3].GetEntityId() && epoch == 2 && !issued);
    REQUIRE(world.Vm.BeginStep(0.05, 3).Status == StepStatus::Ok);
    messages = Messages(world.Vm.GetInboundView());
    REQUIRE(messages.size() == 5);
    const auto migration = messages[0].ReadAs<Core::HostMigrated>();
    REQUIRE(migration && messages[0].Target == rebound && migration->ActiveToken == 0 &&
        migration->HandoffPolicy == Core::MigrationHandoffPolicy::ContinueExisting);
    for (std::size_t i = 0; i < 4; ++i)
    {
        const auto done = messages[i + 1].ReadAs<Core::ActionDone>();
        REQUIRE(done && messages[i + 1].Target == handles[i] && done->Token == (i == 0 ? 2u : 1u));
        REQUIRE(done->Result == (i < 2 ? Core::ActionResult::Failed : Core::ActionResult::Cancelled));
    }
    world.Vm.EndStep();
    REQUIRE(sim->GetPosition(handles[3].GetEntityId(), pos) && pos.X.Raw == Fixed::MaxRaw - 500);
    REQUIRE(world.Vm.Step(0.05, 4).Status == StepStatus::Ok);
    REQUIRE(world.Vm.GetActiveActionToken(handles[2]) == 3);
    REQUIRE(world.Vm.BeginStep(0.05, 5).Status == StepStatus::Ok);
    REQUIRE(Messages(world.Vm.GetInboundView()).empty());
    world.Vm.EndStep();

    // The simulator owns its tickets internally. Check the wire and position too:
    // the absence of a ticket returned to the host alone cannot prove cancellation.
    const auto moving = handles[2];
    REQUIRE(world.Vm.GetActiveActionToken(moving) == 3);
    REQUIRE(sim->GetPosition(moving.GetEntityId(), pos));
    const auto stoppedX = pos.X.Raw;
    REQUIRE(world.Vm.Rebind(moving, HostType::Mass, 0, Core::MigrationHandoffPolicy::Cancel,
        rebound, epoch, ticket, issued));
    REQUIRE(!issued && world.Vm.Step(0.05, 6).Status == StepStatus::Ok);
    REQUIRE(world.Vm.GetActiveActionToken(rebound) == 0);
    Handle returned;
    REQUIRE(world.Vm.Rebind(rebound, HostType::Virtual, 0, Core::MigrationHandoffPolicy::ContinueExisting,
        returned, epoch, ticket, issued));
    REQUIRE(!issued && returned == moving && epoch == 3);
    REQUIRE(world.Vm.BeginStep(0.05, 7).Status == StepStatus::Ok);
    messages = Messages(world.Vm.GetInboundView());
    REQUIRE(messages.size() == 1 && messages[0].Target == returned);
    const auto back = messages[0].ReadAs<Core::HostMigrated>();
    REQUIRE(back && back->ActiveToken == 0);
    world.Vm.EndStep();
    REQUIRE(sim->GetPosition(moving.GetEntityId(), pos) && pos.X.Raw == stoppedX);
}

void TestWorkerShuffle()
{
    const auto run = [](bool shuffle, bool overflow, bool despawn, bool limited = false) {
        World world;
        if (limited)
        {
            lf::RuntimePolicy policy;
            policy.Limits.MaxInboundMessagesPerStep = 1;
            REQUIRE(world.Vm.SetPolicy(policy));
        }
        if (overflow)
            world.Config.MaxBufferBytes = 70;
        world.SetEntry(R"lua(
local LF = require('@luauflow/core')
local HFSM = require('@luauflow/hfsm')
local Core = require('@luauflow-gen/Core.buffer.gen')
local Wire = require('@luauflow/wire')
local signal = LF.name('WorkerSignal')
local det = assert(LF.det)
local function onSignal(ctx, ev)
    assert(Core.write_EmitSignal(Wire.out, ctx.id, signal, ev.Param + det.randRange(0, 1000, ctx.id), 0))
end
HFSM.register(LF.name('WorkerActor'), HFSM.define({
    name = 'WorkerActor', initial = 'Idle', stateNames = { 'Idle' },
    states = { Idle = { on = { Signal = onSignal }, eventNames = { 'Signal' } } },
}))
)lua");
        world.Boot();
        const auto target = world.Vm.CreateEntity(HostType::Virtual, world.Vm.GetNameTable().Find("WorkerActor"), 0, 0);
        REQUIRE(world.Vm.Step(0.05, 1).Status == StepStatus::Ok);
        const auto firstHash = world.Vm.GetLastFrameHash();
        auto& staging = world.Vm.GetInboundStaging();
        const auto signal = world.Vm.GetNameTable().Find("WorkerSignal");
        const auto push = [&](std::size_t shard, std::uint64_t producer, std::uint32_t seq, int param) {
            const Core::Signal payload{signal, param, {}};
            REQUIRE(staging.PushEvent(shard, Core::Signal::MessageId, target,
                {reinterpret_cast<const std::uint8_t*>(&payload), sizeof(payload)},
                ProducerKey::Make(ProducerDomain::LockstepPlayerInput, producer, seq)) == BufferStatus::Ok);
        };
        std::thread a([&] { push(shuffle ? 0 : 1, 2, 1, 30); });
        std::thread b([&] {
            if (!overflow || !despawn)
                push(shuffle ? 1 : 0, 1, 1, 10);
            if (!overflow)
                push(shuffle ? 1 : 0, 1, 2, 20);
        });
        a.join();
        b.join();
        if (despawn)
            REQUIRE(world.Vm.DestroyEntity(target, 0));
        const auto result = world.Vm.BeginStep(0.05, 2);
        if (overflow)
        {
            REQUIRE(result.Status == StepStatus::Faulted && world.Vm.GetState() == RuntimeState::Faulted);
            REQUIRE(!world.Vm.GetInboundView().Data && !world.Vm.GetOutboundView().Data);
            REQUIRE(world.Vm.GetStats().OverflowCount == 1 &&
                world.Vfs.Log.find("Deterministic inbound batch exceeds MaxBufferBytes") != std::string::npos);
            std::uint64_t hash = 0;
            REQUIRE(world.Vm.GetFrameHash(1, hash) && hash == firstHash && !world.Vm.GetFrameHash(2, hash));
            REQUIRE(world.Vm.Step(0.05, 3).Status == StepStatus::Faulted);
            return firstHash;
        }
        REQUIRE(result.Status == StepStatus::Ok);
        const auto inbound = Messages(world.Vm.GetInboundView());
        const auto outbound = Messages(world.Vm.GetOutboundView());
        if (limited)
        {
            REQUIRE(inbound.size() == 1 && inbound.front().MessageId == Core::EntityDespawned::MessageId);
            REQUIRE(outbound.empty());
            REQUIRE(world.Vm.GetResourceStats().Usage[static_cast<unsigned>(lf::Resource::Inbound)].Rejections == 3);
            world.Vm.EndStep();
            return world.Vm.GetLastFrameHash();
        }
        REQUIRE(inbound.size() == 4 && outbound.size() == 3);
        Det::Rng expected(0);
        for (std::size_t i = 0; i < 3; ++i)
        {
            const auto input = inbound[i].ReadAs<Core::Signal>();
            const auto output = outbound[i].ReadAs<Core::EmitSignal>();
            REQUIRE(input && output && input->Param == static_cast<int>(i + 1) * 10 &&
                output->Param == input->Param + static_cast<int>(expected.Below(1001)));
        }
        REQUIRE(inbound.back().MessageId == Core::EntityDespawned::MessageId);
        Det::RngState state;
        REQUIRE(world.Vm.GetEntityRngState(target.GetEntityId(), state) && state == expected.State);
        world.Vm.EndStep();
        REQUIRE(!world.Vm.GetEntityRngState(target.GetEntityId(), state));
        return world.Vm.GetLastFrameHash();
    };
    REQUIRE(run(true, false, true) == run(false, false, true));
    REQUIRE(run(true, false, true, true) == run(false, false, true, true));
    REQUIRE(run(true, true, true) == run(false, true, true));
    REQUIRE(run(true, true, false) == run(false, true, false));
}

void Test10KFramesHashMatch()
{
    Det::ReplayRecording original, decoded;
    std::vector<std::uint8_t> bytes;
    std::vector<std::uint64_t> hashes;
    std::string error, dump;
    const auto generated = replay_fixture::Generate(10000, original, error);
    if (!generated)
        std::fputs(error.c_str(), stderr);
    REQUIRE(generated && original.Frames.size() == 10000);
    REQUIRE(Det::EncodeReplay(original, bytes, error));
    REQUIRE(Det::DecodeReplay(bytes, decoded, error));
    REQUIRE(!Det::DecodeReplay(std::span{bytes}.first(bytes.size() - 1), decoded, error));
    {
        // v1 used a uint16 version and ended its header immediately after CheckpointInterval.
        // Form a legacy fixture without another copy of the protocol writer.
        auto legacy = bytes;
        legacy[4] = 1;
        legacy[5] = 0;
        std::size_t offset = 4 + 2 + 4 + original.Header.RuntimeVersion.size() + 8 + 2;
        for (const auto& module : original.Header.EnabledModules) offset += 4 + module.size();
        offset += 8 + 8 + 8 + 4 + 4;
        REQUIRE(offset + 8 < legacy.size());
        legacy.erase(legacy.begin() + offset, legacy.begin() + offset + 8);
        Det::ReplayRecording old;
        REQUIRE(Det::DecodeReplay(legacy, old, error) && old.Header.PolicyHash == 0);
        auto local = old.Header;
        REQUIRE(Det::ValidateReplayHeader(old.Header, local, error));
        local.PolicyHash = 123;
        REQUIRE(!Det::ValidateReplayHeader(old.Header, local, error) && error == "PolicyHash mismatch");
        old.Header.PolicyHash = local.PolicyHash;
        REQUIRE(Det::EncodeReplay(old, legacy, error) && Det::DecodeReplay(legacy, old, error));
        REQUIRE(old.Header.PolicyHash == local.PolicyHash && Det::ValidateReplayHeader(old.Header, local, error));
    }
    std::array<bool, 3> seen{};
    for (const auto& frame : decoded.Frames)
    {
        REQUIRE(frame.Checkpoint.empty() == (frame.FrameIndex % 500 != 0));
        if (!frame.Checkpoint.empty())
            REQUIRE(ReadUnaligned<std::uint32_t>(frame.Checkpoint.data()) == frame.FrameIndex &&
                ReadUnaligned<std::uint64_t>(frame.Checkpoint.data() + 4) == frame.ExpectedFrameHash);
        for (const auto& message : Messages({frame.Outbound.data(), frame.Outbound.size()}))
        {
            seen[0] |= message.MessageId == Movement::MoveToFixed::MessageId;
            seen[1] |= message.MessageId == Movement::MoveToEntityFixed::MessageId;
            seen[2] |= message.MessageId == Presentation::PlayAction::MessageId;
        }
    }
    REQUIRE(std::all_of(seen.begin(), seen.end(), [](bool value) { return value; }));

    const auto& first = decoded.Frames.front();
    auto reordered = first.Outbound;
    std::vector<std::size_t> signals;
    for (const auto& message : Messages({first.Outbound.data(), first.Outbound.size()}))
        if (message.MessageId == Core::Id::EmitSignal)
            signals.push_back(message.Payload - first.Outbound.data() - sizeof(MessageHeader));
    REQUIRE(signals.size() >= 2);
    const auto wireSize = sizeof(MessageHeader) + Core::EmitSignal::WireSize;
    std::swap_ranges(reordered.begin() + signals[0], reordered.begin() + signals[0] + wireSize,
        reordered.begin() + signals[1]);
    Runtime unused;
    const auto orderDump = Det::DumpDesync(first, 0, {first.Inbound.data(), first.Inbound.size()},
        {reordered.data(), reordered.size()}, unused);
    REQUIRE(orderDump.find("First differing hashed Outbound message [4]\n") != std::string::npos);
    REQUIRE(orderDump.find("Differing entities\n  EntityId=16777216 Outbound\n  EntityId=16777217 Outbound\n")
        != std::string::npos);

    auto fourEntities = first;
    fourEntities.Outbound.resize(sizeof(FrameHeader) + 4 * wireSize);
    auto header = ReadUnaligned<FrameHeader>(first.Outbound.data());
    header.MessageCount = 4;
    header.PayloadBytes = static_cast<std::uint32_t>(4 * wireSize);
    std::memcpy(fourEntities.Outbound.data(), &header, sizeof(header));
    for (std::uint32_t index = 0; index < 4; ++index)
    {
        auto* message = fourEntities.Outbound.data() + sizeof(FrameHeader) + index * wireSize;
        std::memcpy(message, first.Outbound.data() + signals.front(), wireSize);
        const auto id = 16777216u + index;
        std::memcpy(message + offsetof(MessageHeader, TargetLo), &id, sizeof(id));
    }
    auto doubleSwap = fourEntities.Outbound;
    for (const auto start : {sizeof(FrameHeader), sizeof(FrameHeader) + 2 * wireSize})
        std::swap_ranges(doubleSwap.begin() + start, doubleSwap.begin() + start + wireSize,
            doubleSwap.begin() + start + wireSize);
    const auto doubleSwapDump = Det::DumpDesync(fourEntities, 0, {first.Inbound.data(), first.Inbound.size()},
        {doubleSwap.data(), doubleSwap.size()}, unused);
    REQUIRE(doubleSwapDump.find("First differing hashed Outbound message [0]\n") != std::string::npos);
    REQUIRE(doubleSwapDump.find("Differing entities\n  EntityId=16777216 Outbound\n  EntityId=16777217 Outbound\n"
        "  EntityId=16777218 Outbound\n  EntityId=16777219 Outbound\n") != std::string::npos);

    REQUIRE(replay_fixture::Verify(decoded, 0, hashes, dump, error) == replay_fixture::VerifyStatus::Ok);
    REQUIRE(hashes.size() == 10000 && dump.empty());
    for (std::size_t i = 0; i < hashes.size(); ++i)
        REQUIRE(hashes[i] == original.Frames[i].ExpectedFrameHash);
    REQUIRE(replay_fixture::Verify(decoded, 5432, hashes, dump, error) == replay_fixture::VerifyStatus::Desync);
    REQUIRE(hashes.size() == 5432 && hashes.back() != original.Frames[5431].ExpectedFrameHash);
    REQUIRE(dump.find("FrameIndex=5432\n") != std::string::npos);
    REQUIRE(dump.find("Differing entities\n  EntityId=16777217 Inbound Outbound\n") != std::string::npos);
    REQUIRE(dump.find("GlobalRngState=") != std::string::npos &&
        dump.find("EntityRngState EntityId=16777217=") != std::string::npos);
    const auto fullDump = dump;
    const std::vector<std::uint64_t> suffix(hashes.begin() + 5000, hashes.end());
    decoded.Frames.front().Inputs.clear(); // The restarted VM must never execute the prefix.
    REQUIRE(replay_fixture::Verify(decoded, 5432, hashes, dump, error, 5000, 5432)
        == replay_fixture::VerifyStatus::Desync);
    REQUIRE(hashes.size() == 432 && hashes == suffix && dump == fullDump);
    decoded.Frames.front().Inputs = original.Frames.front().Inputs;
    decoded.Frames[499].Checkpoint.back() ^= 1;
    REQUIRE(replay_fixture::Verify(decoded, 0, hashes, dump, error) == replay_fixture::VerifyStatus::InvalidRecording);
    REQUIRE(error == "Checkpoint mismatch at FrameIndex=500");

    REQUIRE(replay_fixture::Generate(32, original, error, 0) && original.Header.CheckpointInterval == 0);
    REQUIRE(std::all_of(original.Frames.begin(), original.Frames.end(),
        [](const auto& frame) { return frame.Checkpoint.empty(); }));
    REQUIRE(Det::EncodeReplay(original, bytes, error) && Det::DecodeReplay(bytes, decoded, error));
    REQUIRE(replay_fixture::Verify(decoded, 0, hashes, dump, error) == replay_fixture::VerifyStatus::Ok);
    REQUIRE(hashes.size() == 32);

    // Frame 137 has a free slot, reused by a new entity immediately after restart.
    REQUIRE(replay_fixture::Generate(145, original, error, 137));
    REQUIRE(Det::EncodeReplay(original, bytes, error) && Det::DecodeReplay(bytes, decoded, error));
    REQUIRE(replay_fixture::Verify(decoded, 0, hashes, dump, error, 137) == replay_fixture::VerifyStatus::Ok);
    REQUIRE(hashes.size() == 8 && hashes.back() == original.Frames.back().ExpectedFrameHash);
    const auto queues = lf::RuntimeQueueConfig::ObjectOnly(256);
    REQUIRE(replay_fixture::Verify(decoded, 0, hashes, dump, error, 137, 0, queues) ==
        replay_fixture::VerifyStatus::InvalidRecording && error == "PolicyHash mismatch");
    REQUIRE(replay_fixture::Generate(145, original, error, 137, queues) && original.Header.PolicyHash != 0);
    REQUIRE(Det::EncodeReplay(original, bytes, error) && Det::DecodeReplay(bytes, decoded, error));
    REQUIRE(replay_fixture::Verify(decoded, 0, hashes, dump, error, 137, 0, queues) == replay_fixture::VerifyStatus::Ok);
    REQUIRE(hashes.size() == 8 && hashes.back() == original.Frames.back().ExpectedFrameHash);
}
}

int main(int argc, char** argv)
{
    REQUIRE(argc == 2);
    const std::string_view test = argv[1];
    if (test == "Det.WhitelistAndAstGuard")
    {
        TestAst();
        TestNativeAttributes();
        TestCustomProtocol();
        TestHostAstValidator();
        TestDeterministicLibraries();
        TestManifest();
        TestReplay();
        TestBudget();
        TestDeterministicActionTiming();
        TestMovementAndCheckpointRestore();
        TestMovementAndCheckpointRestore(true);
    }
    else if (test == "Det.FixedPointVectors")
    {
        TestFixedVectors();
        TestLuauFixedAndEntityRng();
    }
    else if (test == "Det.WorkerShuffleAndLifecycleOrder")
        TestWorkerShuffle();
    else
    {
        REQUIRE(test == "Det.10KFramesHashMatch");
        Test10KFramesHashMatch();
    }
}

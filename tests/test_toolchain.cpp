// Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
#include "luauflow/export.hpp"
#include "luauflow_thirdparty_bridge.h"

#include "lua.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

static_assert(LUA_USE_LONGJMP == 1);

namespace
{
struct Chunk
{
    const char* Bytecode;
    size_t Size;
    bool UseCodeGen = false;
    int LoadStatus = -1;
    int32_t CodeGenStatus = LUAUFLOW_THIRDPARTY_OK;
};

struct Allocator
{
    size_t Attempts = 0;
    size_t FailAt = 0;
    size_t LiveBytes = 0;
};

void* Reallocate(void* ud, void* ptr, size_t oldSize, size_t newSize)
{
    auto& allocator = *static_cast<Allocator*>(ud);
    if (newSize == 0)
    {
        allocator.LiveBytes -= oldSize;
        std::free(ptr);
        return nullptr;
    }

    if (++allocator.Attempts == allocator.FailAt)
        return nullptr;

    void* result = std::realloc(ptr, newSize);
    if (result)
        allocator.LiveBytes = allocator.LiveBytes - oldSize + newSize;
    return result;
}

int ProbeNativeExecution(lua_State* L)
{
    lua_pushboolean(L, lua_incustomexecution(L, 1));
    return 1;
}

int ProtectedTrampoline(lua_State* L)
{
    auto* chunk = static_cast<Chunk*>(lua_touserdata(L, 1));
    chunk->LoadStatus = luau_load(L, "=toolchain", chunk->Bytecode, chunk->Size, 0);
    if (chunk->LoadStatus == 0 && chunk->UseCodeGen)
    {
        chunk->CodeGenStatus = luauflow_codegen_compile_safe(L, -1);
        lua_pushcfunction(L, ProbeNativeExecution, "probeNative");
        lua_setglobal(L, "probeNative");
    }
    return 1;
}

int BootstrapTrampoline(lua_State* L)
{
    auto* trampolineRef = static_cast<int*>(lua_touserdata(L, 1));
    lua_pushcfunction(L, ProtectedTrampoline, "toolchain_trampoline");
    *trampolineRef = lua_ref(L, -1);
    lua_pop(L, 1);
    return 0;
}

void ReportPanic(lua_State*, int status)
{
    std::fprintf(stderr, "Unexpected Luau panic (status %d).\n", status);
}

lua_State* CreateVm(Allocator& allocator)
{
    lua_State* L = lua_newstate(Reallocate, &allocator);
    if (L)
        lua_callbacks(L)->panic = ReportPanic;
    return L;
}

int ProtectedLoad(lua_State* L, int trampolineRef, Chunk& chunk)
{
    lua_getref(L, trampolineRef);
    lua_pushlightuserdata(L, &chunk);
    return lua_pcall(L, 1, 1, 0);
}

bool VerifyResult(lua_State* L, bool expectNative)
{
    if (lua_pcall(L, 0, 2, 0) != LUA_OK)
        return false;

    const bool succeeded = lua_type(L, -2) == LUA_TNUMBER && lua_tointeger(L, -2) == 42
        && lua_type(L, -1) == LUA_TBOOLEAN && (lua_toboolean(L, -1) != 0) == expectNative;
    lua_pop(L, 2);
    return succeeded;
}

bool TestCompilerDiagnostic()
{
    constexpr char source[] = "local x =";
    char* diagnostic = nullptr;
    size_t size = 0;
    const int32_t status = luauflow_compile_safe(source, sizeof(source) - 1, nullptr, &diagnostic, &size);
    const bool succeeded = status == LUAUFLOW_THIRDPARTY_COMPILE_ERROR && diagnostic && size != 0 && diagnostic[0] != '\0';
    luauflow_free_buffer(diagnostic);
    return succeeded;
}

bool TestVm(Chunk chunk, size_t& bootstrapAllocations, size_t& loadAllocations)
{
    Allocator allocator;
    lua_State* L = CreateVm(allocator);
    if (!L)
        return false;

    int trampolineRef = LUA_NOREF;
    const size_t beforeBootstrap = allocator.Attempts;
    const int bootstrapStatus = lua_cpcall(L, BootstrapTrampoline, &trampolineRef);
    bootstrapAllocations = allocator.Attempts - beforeBootstrap;
    bool succeeded = bootstrapStatus == LUA_OK && trampolineRef > LUA_REFNIL && lua_gettop(L) == 0
        && luauflow_codegen_compile_safe(L, -1) == LUAUFLOW_THIRDPARTY_INVALID_ARGUMENT;

    if (succeeded)
    {
        const size_t beforeLoad = allocator.Attempts;
        const int callStatus = ProtectedLoad(L, trampolineRef, chunk);
        loadAllocations = allocator.Attempts - beforeLoad;
        succeeded = callStatus == LUA_OK && chunk.LoadStatus == 0 && VerifyResult(L, false);
    }

    if (succeeded)
    {
        const int supported = luauflow_codegen_supported();
        const int32_t createStatus = luauflow_codegen_create_safe(L);
        if (supported == 1 && createStatus == LUAUFLOW_THIRDPARTY_OK)
        {
            chunk.UseCodeGen = true;
            succeeded = ProtectedLoad(L, trampolineRef, chunk) == LUA_OK && chunk.LoadStatus == 0
                && chunk.CodeGenStatus == LUAUFLOW_THIRDPARTY_OK && VerifyResult(L, true);
        }
        else
        {
            succeeded = supported == 0 && createStatus == LUAUFLOW_THIRDPARTY_UNSUPPORTED;
        }
        std::printf("Native CodeGen supported: %d\n", supported);
    }

    lua_close(L);
    return succeeded && allocator.LiveBytes == 0;
}

bool TestBootstrapOom(size_t failAt)
{
    Allocator allocator;
    lua_State* L = CreateVm(allocator);
    if (!L)
        return false;

    int trampolineRef = LUA_NOREF;
    allocator.FailAt = allocator.Attempts + failAt;
    const int status = lua_cpcall(L, BootstrapTrampoline, &trampolineRef);
    const bool succeeded = status == LUA_ERRMEM && trampolineRef == LUA_NOREF;
    lua_close(L);
    return succeeded && allocator.LiveBytes == 0;
}

bool TestLoadOom(Chunk chunk, size_t failAt)
{
    Allocator allocator;
    lua_State* L = CreateVm(allocator);
    if (!L)
        return false;

    int trampolineRef = LUA_NOREF;
    bool succeeded = lua_cpcall(L, BootstrapTrampoline, &trampolineRef) == LUA_OK;
    if (succeeded)
    {
        allocator.FailAt = allocator.Attempts + failAt;
        // The outer call must succeed because luau_load handles the injected failure.
        succeeded = ProtectedLoad(L, trampolineRef, chunk) == LUA_OK && chunk.LoadStatus != 0
            && lua_type(L, -1) == LUA_TSTRING && std::strcmp(lua_tostring(L, -1), "not enough memory") == 0;
        if (succeeded)
        {
            lua_pop(L, 1);
            succeeded = ProtectedLoad(L, trampolineRef, chunk) == LUA_OK && chunk.LoadStatus == 0 && VerifyResult(L, false);
        }
    }

    lua_close(L);
    return succeeded && allocator.LiveBytes == 0;
}
}

int main()
{
    const char* version = lf::GetCoreVersion();
    if (!version || !*version)
    {
        std::fputs("LuauFlowCore did not return a version.\n", stderr);
        return 1;
    }

    if (!TestCompilerDiagnostic())
    {
        std::fputs("The compiler bridge did not return a syntax diagnostic.\n", stderr);
        return 1;
    }

    // The root chunk is cold in Luau 0.748. Probe the inner function compiled by CodeGen.
    constexpr char source[] = R"(
        local function answer(probe)
            return 40 + 2, if probe then probe() else false
        end
        return answer(probeNative)
    )";
    const LuauFlowCompileOptions options{1, 1, 0, 0};
    char* bytecode = nullptr;
    size_t size = 0;
    const int32_t status = luauflow_compile_safe(source, sizeof(source) - 1, &options, &bytecode, &size);
    const Chunk chunk{bytecode, size};
    size_t bootstrapAllocations = 0;
    size_t loadAllocations = 0;
    bool succeeded = status == LUAUFLOW_THIRDPARTY_OK && bytecode && size != 0
        && TestVm(chunk, bootstrapAllocations, loadAllocations);
    if (!succeeded)
        std::fputs("The valid chunk failed compilation, loading, execution, or CodeGen.\n", stderr);

    if (succeeded && (bootstrapAllocations == 0 || loadAllocations < 2))
    {
        std::fprintf(stderr, "Insufficient OOM coverage: %zu bootstrap and %zu bytecode load allocations.\n",
            bootstrapAllocations, loadAllocations);
        succeeded = false;
    }

    for (size_t attempt = 1; succeeded && attempt <= bootstrapAllocations; ++attempt)
    {
        succeeded = TestBootstrapOom(attempt);
        if (!succeeded)
            std::fprintf(stderr, "Bootstrap OOM test failed at allocation %zu.\n", attempt);
    }

    for (size_t attempt = 1; succeeded && attempt <= loadAllocations; ++attempt)
    {
        succeeded = TestLoadOom(chunk, attempt);
        if (!succeeded)
            std::fprintf(stderr, "Bytecode load OOM test failed at allocation %zu.\n", attempt);
    }

    if (succeeded)
        std::printf("OOM injection passed at %zu bootstrap and %zu bytecode load allocations.\n", bootstrapAllocations, loadAllocations);

    luauflow_free_buffer(bytecode);
    return succeeded ? 0 : 1;
}

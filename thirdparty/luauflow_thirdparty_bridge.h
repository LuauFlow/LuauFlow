// Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct lua_State;

enum
{
    LUAUFLOW_THIRDPARTY_OK = 0,
    LUAUFLOW_THIRDPARTY_INVALID_ARGUMENT = 1,
    LUAUFLOW_THIRDPARTY_COMPILE_ERROR = 2,
    LUAUFLOW_THIRDPARTY_OUT_OF_MEMORY = 3,
    LUAUFLOW_THIRDPARTY_UNSUPPORTED = 4,
    LUAUFLOW_THIRDPARTY_EXCEPTION = 5
};

typedef struct LuauFlowCompileOptions
{
    int32_t optimizationLevel; // 0-2, default 1
    int32_t debugLevel;        // 0-2, default 1
    int32_t typeInfoLevel;     // 0-1, default 0
    int32_t coverageLevel;     // 0-2, default 0
} LuauFlowCompileOptions;

// Pass NULL options for Luau defaults. The caller owns any returned buffer.
// OK returns bytecode. COMPILE_ERROR returns the diagnostic bytes (without a null
// terminator). Other statuses return no buffer. Release either buffer with
// luauflow_free_buffer.
int32_t luauflow_compile_safe(
    const char* source, size_t sourceSize, const LuauFlowCompileOptions* options, char** outBuffer, size_t* outSize);

// Compile at optimization level 0, ignoring optimization directives and rejecting optimizing function attributes.
int32_t luauflow_compile_deterministic_safe(const char* source, size_t sourceSize, char** outBuffer, size_t* outSize);

// Validate a single numeric formula and compile it at optimization level zero.
// See luauflow_compile_safe for diagnostic and allocation ownership.
int32_t luauflow_compile_numeric_formula_safe(const char* source, size_t sourceSize, char** outBuffer, size_t* outSize);

enum
{
    LUAUFLOW_DETERMINISTIC_STRICT_NUMBERS = 1,
    LUAUFLOW_DETERMINISTIC_ALLOW_NATIVE_HEADER = 2
};

// On validation failure, COMPILE_ERROR returns diagnostic bytes owned by the caller.
int32_t luauflow_validate_deterministic_ast_safe(
    const char* source, size_t sourceSize, uint32_t flags, char** outDiagnostic, size_t* outSize);

void luauflow_free_buffer(void* ptr);

int luauflow_codegen_supported(void);

// Call at most once for each VM, on its main thread.
// OK indicates the upstream void API returned without a C++ exception.
int32_t luauflow_codegen_create_safe(struct lua_State* L);

// Call after create. funcIdx must index a loaded Luau function on the stack.
// OK indicates the upstream void API returned without a C++ exception. To
// observe native execution, use lua_incustomexecution on the running frame.
int32_t luauflow_codegen_compile_safe(struct lua_State* L, int funcIdx);

#ifdef __cplusplus
}

inline constexpr const char* LuauFlowNumericMathFunctions[] = {"abs", "min", "max", "clamp", "floor", "ceil", "sqrt"};
#endif

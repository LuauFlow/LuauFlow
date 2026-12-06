// Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
#pragma once

#ifndef LF_API
#if defined(LUAUFLOW_SHARED)
#if defined(_WIN32)
#if defined(LUAUFLOW_BUILDING_CORE)
#define LF_API __declspec(dllexport)
#else
#define LF_API __declspec(dllimport)
#endif
#elif defined(__GNUC__) || defined(__clang__)
#define LF_API __attribute__((visibility("default")))
#endif
#endif
#endif

#ifndef LF_API
#define LF_API
#endif

#ifndef LF_C_API
#define LF_C_API LF_API
#endif

#ifdef __cplusplus
namespace lf
{
// Returns the core version as a static, null-terminated string.
LF_API const char* GetCoreVersion() noexcept;
}
#endif

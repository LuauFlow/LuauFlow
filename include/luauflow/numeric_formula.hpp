// Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
#pragma once

#include <cstdint>

namespace lf
{
struct NumericFormulaHandle
{
    std::uint64_t RuntimeId = 0;
    std::uint32_t FormulaIndex = 0;
    std::uint32_t Generation = 0;

    constexpr bool IsValid() const { return RuntimeId != 0 && Generation != 0; }
};

enum class NumericEvalStatus : std::int32_t
{
    Ok = 0, Disabled = -1, InvalidState = -2, Busy = -3, InvalidHandle = -4,
    InvalidArgument = -5, BudgetExceeded = -6, ScriptError = -7, InvalidReturn = -8, OutOfMemory = -9
};

// Luau 0.748's Luau function parameter limit.
inline constexpr std::uint32_t MaxNumericFormulaArity = 200;
inline constexpr std::uint32_t DefaultNumericFormulaSafepointBudget = 1024;
inline constexpr std::uint32_t DefaultMaxNumericFormulaSourceBytes = 64 * 1024;
}

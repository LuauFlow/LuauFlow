// Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
#pragma once

#include <string>
#include <string_view>

namespace lf
{
enum class DebugResumeMode { Continue, StepOver, StepInto, StepOut };
enum class DebugStopReason { Breakpoint, Step, Pause };
enum class DebugScope { Locals, Upvalues };

struct DebugBreakpoint
{
    int Line = 0;
    // Supports a local/upvalue, dotted raw table fields, optional `not`, or a
    // comparison with nil, a boolean, a number or a quoted string.
    std::string Condition;
    int ResolvedLine = 0;
    bool Accepted = false;
};

struct DebugStackFrameView
{
    int Id = 0;
    std::string_view Source;
    std::string_view Name;
    int Line = 0;
};

struct DebugVariableView
{
    std::string_view Name;
    std::string_view Value;
    std::string_view Type;
    int TableId = 0;
};

// Views are valid only during the callback. The visitor must not reenter the Runtime.
using DebugStackVisitor = void (*)(void*, const DebugStackFrameView&);
using DebugVariableVisitor = void (*)(void*, const DebugVariableView&);
}

// Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
#pragma once

#include "luauflow/handle.hpp"

struct lua_State;

namespace lf
{
class Runtime;
struct MessageView;

class IBufferDispatcher
{
public:
    virtual ~IBufferDispatcher() = default;
    // The view and ticket are borrowed. Copy the ticket before starting asynchronous work.
    virtual bool Dispatch(const MessageView& message, Handle resolvedTarget,
        const ActionTicket* optionalTicket) = 0;
};

class IHostAdapter : public IBufferDispatcher
{
public:
    // The adapter selects the executor bound to resolvedTarget.
    virtual HostType GetHostType() const = 0;
};

// Native functions run inside the VM protection boundary. Use Runtime::CheckHandle
// for handle arguments and keep nontrivial locals out of frames that call Luau APIs.
using NativeFn = int (*)(lua_State*, Runtime&, void* userData);

struct NativeFnMeta
{
    const char* Name = nullptr;
    const char* Signature = nullptr;
    NativeFn Function = nullptr;
    void* UserData = nullptr;
    bool Deterministic = false;
};

enum class BuiltinFnGroup { Global, Native, Deterministic };

struct BuiltinFnType
{
    BuiltinFnGroup Group;
    const char* Name;
    const char* Signature;
    bool RequiresActionCatalog = false;
};

class IQueryProvider
{
public:
    virtual ~IQueryProvider() = default;
    // The provider and its callback context must outlive the runtime registration.
    virtual const NativeFnMeta* GetFunctions(std::size_t& count) const = 0;
};
}

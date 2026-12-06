// Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
#include "luauflow_thirdparty_bridge.h"

#include "lua.h"
#include "luacode.h"
#include "luacodegen.h"
#include "Luau/BytecodeBuilder.h"
#include "Luau/Compiler.h"
#include "Luau/Parser.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <new>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace
{
std::string_view StringValue(Luau::AstExpr* expr)
{
    if (auto* literal = expr->as<Luau::AstExprConstantString>())
        return {literal->value.data, literal->value.size};
    return {};
}

const Luau::AstLocal* LocalBinding(Luau::AstExpr* expr)
{
    if (auto* local = expr->as<Luau::AstExprLocal>())
        return local->local;
    return nullptr;
}

bool IsGlobal(Luau::AstExpr* expr, const char* name)
{
    const auto* global = expr->as<Luau::AstExprGlobal>();
    return global && global->name == name;
}

bool IsOrderedImport(Luau::AstExpr* expr)
{
    const auto* call = expr->as<Luau::AstExprCall>();
    return call && !call->self && IsGlobal(call->func, "require") && call->args.size == 1 &&
        StringValue(call->args.data[0]) == "@luauflow/det/ordered";
}

class DeterministicAttributeVisitor : public Luau::AstVisitor
{
public:
    Luau::Location Where{};
    const char* Error = nullptr;

    bool visit(Luau::AstExprFunction* node) override
    {
        return CheckAttributes(node->attributes);
    }

    bool visit(Luau::AstStatDeclareFunction* node) override
    {
        return CheckAttributes(node->attributes);
    }

protected:
    bool Reject(const Luau::Location& location, const char* error)
    {
        if (!Error)
        {
            Where = location;
            Error = error;
        }
        return false;
    }

private:
    bool CheckAttributes(const Luau::AstArray<Luau::AstAttr*>& attributes)
    {
        for (const auto* attribute : attributes)
        {
            using Type = Luau::AstAttr::Type;
            if (attribute->type == Type::Native)
                return Reject(attribute->location, "@native is forbidden in deterministic source");
            if (attribute->type != Type::Checked && attribute->type != Type::Deprecated)
                return Reject(attribute->location, "unsupported function attribute in deterministic source");
        }
        return !Error;
    }
};

class DeterministicAstVisitor final : public DeterministicAttributeVisitor
{
public:
    DeterministicAstVisitor(std::string_view source, uint32_t flags)
        : Source(source), StrictNumbers((flags & LUAUFLOW_DETERMINISTIC_STRICT_NUMBERS) != 0)
    {
        for (size_t i = 0; i < source.size(); ++i)
            if (source[i] == '\n')
                LineStarts.push_back(i + 1);
    }

    bool visit(Luau::AstStatLocal* node) override
    {
        for (size_t i = 0; i < node->vars.size && i < node->values.size; ++i)
            if (IsOrderedImport(node->values.data[i]))
                OrderedImports.insert(node->vars.data[i]);
        return !Error;
    }

    bool visit(Luau::AstStatAssign* node) override
    {
        for (auto* variable : node->vars)
            RejectReassignment(variable);
        return !Error;
    }

    bool visit(Luau::AstStatCompoundAssign* node) override
    {
        RejectReassignment(node->var);
        return node->op == Luau::AstExprBinary::Pow ? Reject(node->location, "operator ^= is forbidden") : !Error;
    }

    bool visit(Luau::AstStatForIn* node) override
    {
        const auto* call = node->values.size == 1 ? node->values.data[0]->as<Luau::AstExprCall>() : nullptr;
        if (call && !call->self)
        {
            if (IsGlobal(call->func, "ipairs"))
                return !Error;
            if (const auto* index = call->func->as<Luau::AstExprIndexName>(); index && index->index == "iter" &&
                OrderedImports.contains(LocalBinding(index->expr)))
                return !Error;
        }
        return Reject(node->location, "generic for requires ipairs(...) or a local @luauflow/det/ordered import's iter(...)");
    }

    bool visit(Luau::AstExprBinary* node) override
    {
        return node->op == Luau::AstExprBinary::Pow ? Reject(node->location, "operator ^ is forbidden") : !Error;
    }

    bool visit(Luau::AstExprConstantNumber* node) override
    {
        if (!StrictNumbers || Error)
            return !Error;
        const auto& location = node->location;
        const auto start = LineStarts[location.begin.line] + location.begin.column;
        const auto token = Source.substr(start, location.end.column - location.begin.column);
        // Hexadecimal 'e' is a digit. Decimal exponent syntax can round before validation.
        const bool based = token.starts_with("0x") || token.starts_with("0X") ||
            token.starts_with("0b") || token.starts_with("0B");
        if (node->parseResult != Luau::ConstantNumberParseResult::Ok || !std::isfinite(node->value) ||
            token.find('.') != std::string_view::npos ||
            (!based && token.find_first_of("eE") != std::string_view::npos))
            return Reject(location, "expected an integer literal parsed exactly in deterministic source");
        return true;
    }

    bool visit(Luau::AstExprGlobal* node) override
    {
        return node->name == "loadstring" ? Reject(node->location, "loadstring is forbidden") : !Error;
    }

    bool visit(Luau::AstExprIndexName* node) override
    {
        return node->index == "loadstring" && IsGlobal(node->expr, "_G") ?
            Reject(node->location, "loadstring is forbidden") : !Error;
    }

    bool visit(Luau::AstExprIndexExpr* node) override
    {
        return StringValue(node->index) == "loadstring" && IsGlobal(node->expr, "_G") ?
            Reject(node->location, "loadstring is forbidden") : !Error;
    }

private:
    void RejectReassignment(Luau::AstExpr* variable)
    {
        if (OrderedImports.contains(LocalBinding(variable)))
            Reject(variable->location, "deterministic ordered iterator imports cannot be reassigned");
    }

    std::string_view Source;
    bool StrictNumbers;
    std::vector<size_t> LineStarts{0};
    std::unordered_set<const Luau::AstLocal*> OrderedImports;
};

std::string_view HeaderDirective(const Luau::HotComment& comment)
{
    if (!comment.header)
        return {};
    std::string_view text = comment.content;
    const auto first = text.find_first_not_of(" \t");
    if (first == std::string_view::npos)
        return {};
    text.remove_prefix(first);
    return text.substr(0, text.find_first_of(" \t\r"));
}

std::string ValidateDeterministic(const char* source, size_t size, uint32_t flags)
{
    Luau::Allocator allocator;
    Luau::AstNameTable names(allocator);
    const auto parsed = Luau::Parser::parse(source, size, names, allocator);
    const auto describe = [](const Luau::Location& location, const char* error) {
        return Luau::format("%d:%d: %s", location.begin.line + 1, location.begin.column + 1, error);
    };
    if (!parsed.errors.empty())
        return describe(parsed.errors.front().getLocation(), parsed.errors.front().what());
    for (const auto& comment : parsed.hotcomments)
    {
        const auto name = HeaderDirective(comment);
        if (name == "optimize" || (name == "native" && !(flags & LUAUFLOW_DETERMINISTIC_ALLOW_NATIVE_HEADER)))
            return describe(comment.location, "--!native and --!optimize are forbidden in deterministic source");
    }
    DeterministicAstVisitor visitor({source, size}, flags);
    parsed.root->visit(&visitor);
    return visitor.Error ? describe(visitor.Where, visitor.Error) : std::string{};
}

std::string CompileDeterministic(const char* source, size_t sourceSize)
{
    Luau::Allocator allocator;
    Luau::AstNameTable names(allocator);
    auto parsed = Luau::Parser::parse(source, sourceSize, names, allocator);
    if (!parsed.errors.empty())
    {
        const auto& error = parsed.errors.front();
        return Luau::BytecodeBuilder::getError(Luau::format(":%d: %s", error.getLocation().begin.line + 1, error.what()));
    }

    // Luau 0.748 can raise the module optimization level for header directives or a native function.
    std::erase_if(parsed.hotcomments, [](const Luau::HotComment& comment) {
        const auto name = HeaderDirective(comment);
        return name == "native" || name == "optimize";
    });
    DeterministicAttributeVisitor visitor;
    parsed.root->visit(&visitor);
    if (visitor.Error)
        return Luau::BytecodeBuilder::getError(Luau::format(":%d: %s", visitor.Where.begin.line + 1, visitor.Error));

    Luau::CompileOptions options;
    options.optimizationLevel = 0;
    try
    {
        Luau::BytecodeBuilder bytecode;
        Luau::compileOrThrow(bytecode, parsed, names, options);
        return bytecode.getBytecode();
    }
    catch (const Luau::CompileError& error)
    {
        return Luau::BytecodeBuilder::getError(Luau::format(":%d: %s", error.getLocation().begin.line + 1, error.what()));
    }
}

class NumericFormulaVisitor final : public Luau::AstVisitor
{
public:
    explicit NumericFormulaVisitor(const Luau::AstExprFunction* formula) : Formula(formula) {}

    Luau::AstNode* Rejected = nullptr;

    bool visit(Luau::AstExpr* node) override { return Reject(node); }
    bool visit(Luau::AstStat* node) override { return Reject(node); }
    bool visit(Luau::AstType* node) override { return Reject(node); }
    bool visit(Luau::AstTypePack* node) override { return Reject(node); }
    bool visit(Luau::AstTypePackExplicit*) override { return !Rejected; }
    bool visit(Luau::AstTypeReference* node) override
    {
        return !node->prefix && !node->hasParameterList && (node->name == "number" || node->name == "boolean")
            ? !Rejected : Reject(node);
    }
    bool visit(Luau::AstExprFunction* node) override { return node == Formula ? !Rejected : Reject(node); }
    bool visit(Luau::AstStatBlock*) override { return !Rejected; }
    bool visit(Luau::AstStatIf*) override { return !Rejected; }
    bool visit(Luau::AstStatWhile*) override { return !Rejected; }
    bool visit(Luau::AstStatRepeat*) override { return !Rejected; }
    bool visit(Luau::AstStatFor*) override { return !Rejected; }
    bool visit(Luau::AstStatBreak*) override { return !Rejected; }
    bool visit(Luau::AstStatContinue*) override { return !Rejected; }
    bool visit(Luau::AstStatLocal*) override { return !Rejected; }
    bool visit(Luau::AstStatAssign*) override { return !Rejected; }
    bool visit(Luau::AstStatReturn*) override { return !Rejected; }
    bool visit(Luau::AstExprGroup*) override { return !Rejected; }
    bool visit(Luau::AstExprIfElse*) override { return !Rejected; }
    bool visit(Luau::AstExprConstantBool*) override { return !Rejected; }
    bool visit(Luau::AstExprConstantNumber* node) override
    {
        return std::isfinite(node->value) ? !Rejected : Reject(node);
    }
    bool visit(Luau::AstExprLocal* node) override { return node->upvalue ? Reject(node) : !Rejected; }
    bool visit(Luau::AstExprUnary* node) override
    {
        return node->op == Luau::AstExprUnary::Op::Len ? Reject(node) : !Rejected;
    }
    bool visit(Luau::AstExprBinary* node) override
    {
        return node->op == Luau::AstExprBinary::Concat ? Reject(node) : !Rejected;
    }
    bool visit(Luau::AstStatCompoundAssign* node) override
    {
        return node->op == Luau::AstExprBinary::Concat ? Reject(node) : !Rejected;
    }
    bool visit(Luau::AstExprCall* node) override
    {
        const auto* member = node->func->as<Luau::AstExprIndexName>();
        if (node->self || !member || !IsGlobal(member->expr, "math") ||
            !std::any_of(std::begin(LuauFlowNumericMathFunctions), std::end(LuauFlowNumericMathFunctions),
                [member](const char* name) { return member->index == name; }))
            return Reject(node);
        // Walk arguments only. Global and member lookups are forbidden outside this call form.
        for (auto* argument : node->args)
            argument->visit(this);
        return false;
    }

private:
    const Luau::AstExprFunction* Formula;

    bool Reject(Luau::AstNode* node)
    {
        if (!Rejected)
            Rejected = node;
        return false;
    }
};

std::string CompileNumericFormula(const char* source, size_t sourceSize)
{
    Luau::Allocator allocator;
    Luau::AstNameTable names(allocator);
    const auto parsed = Luau::Parser::parse(source, sourceSize, names, allocator);
    const auto reject = [](const Luau::Location& where, const char* reason) {
        return Luau::BytecodeBuilder::getError(Luau::format(":%d:%d: %s",
            where.begin.line + 1, where.begin.column + 1, reason));
    };
    if (!parsed.errors.empty())
        return reject(parsed.errors.front().getLocation(), parsed.errors.front().what());
    for (const auto& comment : parsed.hotcomments)
    {
        const auto name = HeaderDirective(comment);
        if (name == "native" || name == "optimize")
            return reject(comment.location, "--!native and --!optimize are forbidden in numeric formulas");
    }

    const auto* result = parsed.root->body.size == 1 ? parsed.root->body.data[0]->as<Luau::AstStatReturn>() : nullptr;
    auto* formula = result && result->list.size == 1 ? result->list.data[0]->as<Luau::AstExprFunction>() : nullptr;
    if (!formula || formula->vararg || formula->attributes.size || formula->generics.size || formula->genericPacks.size)
        return reject(parsed.root->location, "numeric module must return a single fixed-arity function with no attributes");

    NumericFormulaVisitor visitor(formula);
    formula->visit(&visitor);
    if (visitor.Rejected)
        return reject(visitor.Rejected->location, "operation is outside the numeric formula AST whitelist");

    Luau::CompileOptions options;
    options.optimizationLevel = 0; // Disables imported global and builtin FASTCALL optimizations.
    Luau::BytecodeBuilder bytecode;
    Luau::compileOrThrow(bytecode, parsed, names, options);
    return bytecode.getBytecode();
}

using ValidatedCompiler = std::string (*)(const char*, size_t);

int32_t Compile(const char* source, size_t sourceSize, const LuauFlowCompileOptions* options,
    ValidatedCompiler validatedCompiler, char** outBuffer, size_t* outSize)
{
    if (outBuffer == nullptr || outSize == nullptr)
        return LUAUFLOW_THIRDPARTY_INVALID_ARGUMENT;

    *outBuffer = nullptr;
    *outSize = 0;

    if (source == nullptr)
        return LUAUFLOW_THIRDPARTY_INVALID_ARGUMENT;

    // Value-initialize upstream options, including the default 32-bit vector precision.
    lua_CompileOptions compileOptions{};
    if (options != nullptr)
    {
        if (options->optimizationLevel < 0 || options->optimizationLevel > 2 ||
            options->debugLevel < 0 || options->debugLevel > 2 ||
            options->typeInfoLevel < 0 || options->typeInfoLevel > 1 ||
            options->coverageLevel < 0 || options->coverageLevel > 2)
            return LUAUFLOW_THIRDPARTY_INVALID_ARGUMENT;

        compileOptions.optimizationLevel = options->optimizationLevel;
        compileOptions.debugLevel = options->debugLevel;
        compileOptions.typeInfoLevel = options->typeInfoLevel;
        compileOptions.coverageLevel = options->coverageLevel;
    }

    try
    {
        size_t size = 0;
        char* buffer = nullptr;
        if (validatedCompiler)
        {
            const auto bytecode = validatedCompiler(source, sourceSize);
            size = bytecode.size();
            buffer = static_cast<char*>(std::malloc(size));
            if (buffer)
                std::memcpy(buffer, bytecode.data(), size);
        }
        else
            buffer = luau_compile(source, sourceSize, options ? &compileOptions : nullptr, &size);
        if (buffer == nullptr)
            return LUAUFLOW_THIRDPARTY_OUT_OF_MEMORY;

        // Luau encodes compiler diagnostics with bytecode version zero.
        const bool hasDiagnostic = size != 0 && buffer[0] == '\0';
        if (hasDiagnostic)
        {
            --size;
            std::memmove(buffer, buffer + 1, size);
        }

        *outBuffer = buffer;
        *outSize = size;
        return hasDiagnostic ? LUAUFLOW_THIRDPARTY_COMPILE_ERROR : LUAUFLOW_THIRDPARTY_OK;
    }
    catch (const Luau::CompileError&)
    {
        return LUAUFLOW_THIRDPARTY_COMPILE_ERROR;
    }
    catch (const std::bad_alloc&)
    {
        return LUAUFLOW_THIRDPARTY_OUT_OF_MEMORY;
    }
    catch (...)
    {
        return LUAUFLOW_THIRDPARTY_EXCEPTION;
    }
}
}

int32_t luauflow_compile_safe(
    const char* source, size_t sourceSize, const LuauFlowCompileOptions* options, char** outBuffer, size_t* outSize)
{
    return Compile(source, sourceSize, options, nullptr, outBuffer, outSize);
}

int32_t luauflow_compile_deterministic_safe(const char* source, size_t sourceSize, char** outBuffer, size_t* outSize)
{
    return Compile(source, sourceSize, nullptr, CompileDeterministic, outBuffer, outSize);
}

int32_t luauflow_compile_numeric_formula_safe(const char* source, size_t sourceSize, char** outBuffer, size_t* outSize)
{
    return Compile(source, sourceSize, nullptr, CompileNumericFormula, outBuffer, outSize);
}

int32_t luauflow_validate_deterministic_ast_safe(
    const char* source, size_t sourceSize, uint32_t flags, char** outDiagnostic, size_t* outSize)
{
    if (!outDiagnostic || !outSize)
        return LUAUFLOW_THIRDPARTY_INVALID_ARGUMENT;
    *outDiagnostic = nullptr;
    *outSize = 0;
    constexpr uint32_t knownFlags = LUAUFLOW_DETERMINISTIC_STRICT_NUMBERS | LUAUFLOW_DETERMINISTIC_ALLOW_NATIVE_HEADER;
    if (!source || (flags & ~knownFlags) != 0)
        return LUAUFLOW_THIRDPARTY_INVALID_ARGUMENT;

    try
    {
        const auto diagnostic = ValidateDeterministic(source, sourceSize, flags);
        if (diagnostic.empty())
            return LUAUFLOW_THIRDPARTY_OK;
        auto* copy = static_cast<char*>(std::malloc(diagnostic.size()));
        if (!copy)
            return LUAUFLOW_THIRDPARTY_OUT_OF_MEMORY;
        std::memcpy(copy, diagnostic.data(), diagnostic.size());
        *outDiagnostic = copy;
        *outSize = diagnostic.size();
        return LUAUFLOW_THIRDPARTY_COMPILE_ERROR;
    }
    catch (const std::bad_alloc&)
    {
        return LUAUFLOW_THIRDPARTY_OUT_OF_MEMORY;
    }
    catch (...)
    {
        return LUAUFLOW_THIRDPARTY_EXCEPTION;
    }
}

void luauflow_free_buffer(void* ptr)
{
    std::free(ptr);
}

int luauflow_codegen_supported(void)
{
    try
    {
        return luau_codegen_supported();
    }
    catch (...)
    {
        return 0;
    }
}

int32_t luauflow_codegen_create_safe(lua_State* L)
{
    if (L == nullptr || L != lua_mainthread(L))
        return LUAUFLOW_THIRDPARTY_INVALID_ARGUMENT;

    try
    {
        if (!luau_codegen_supported())
            return LUAUFLOW_THIRDPARTY_UNSUPPORTED;

        luau_codegen_create(L);
        return LUAUFLOW_THIRDPARTY_OK;
    }
    catch (const std::bad_alloc&)
    {
        return LUAUFLOW_THIRDPARTY_OUT_OF_MEMORY;
    }
    catch (...)
    {
        return LUAUFLOW_THIRDPARTY_EXCEPTION;
    }
}

int32_t luauflow_codegen_compile_safe(lua_State* L, int funcIdx)
{
    if (L == nullptr)
        return LUAUFLOW_THIRDPARTY_INVALID_ARGUMENT;

    const int stackSize = lua_gettop(L);
    if (funcIdx == 0 || funcIdx < -stackSize || funcIdx > stackSize || !lua_isLfunction(L, funcIdx))
        return LUAUFLOW_THIRDPARTY_INVALID_ARGUMENT;

    try
    {
        if (!luau_codegen_supported())
            return LUAUFLOW_THIRDPARTY_UNSUPPORTED;

        luau_codegen_compile(L, funcIdx);
        return LUAUFLOW_THIRDPARTY_OK;
    }
    catch (const std::bad_alloc&)
    {
        return LUAUFLOW_THIRDPARTY_OUT_OF_MEMORY;
    }
    catch (...)
    {
        return LUAUFLOW_THIRDPARTY_EXCEPTION;
    }
}

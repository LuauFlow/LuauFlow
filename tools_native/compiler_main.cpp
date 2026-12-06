// Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
#include "luauflow/determinism.hpp"
#include "luauflow_thirdparty_bridge.h"

#include <cstdio>
#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4530) // MSVC's filesystem includes timezone helpers that use exceptions.
#endif
#include <filesystem>
#include <fstream>
#ifdef _MSC_VER
#pragma warning(pop)
#endif
#include <iterator>
#include <memory>

namespace
{
struct Options
{
    std::filesystem::path Input;
    std::filesystem::path Output;
    std::string_view VirtualPath;
    LuauFlowCompileOptions Compile{2, 1, 0, 0};
    bool Deterministic = false;
    bool NumericFormula = false;
};

template<class Character>
bool ParseOptions(int argc, Character** argv, Options& options, std::string& virtualPath)
{
    for (int i = 1; i < argc; ++i)
    {
        const auto flag = std::filesystem::path(argv[i]).string();
        if (flag == "--deterministic")
        {
            options.Deterministic = true;
            continue;
        }
        if (flag == "--numeric-formula")
        {
            options.NumericFormula = true;
            continue;
        }
        if (++i == argc)
            return false;
        const std::filesystem::path value(argv[i]);
        if (flag == "--input")
            options.Input = value;
        else if (flag == "--output")
            options.Output = value;
        else if (flag == "--virtual-path")
            virtualPath = value.string();
        else if (flag == "--opt" || flag == "--debug")
        {
            const auto level = value.string();
            if (level.size() != 1 || level[0] < '0' || level[0] > '2')
                return false;
            auto& option = flag == "--opt" ? options.Compile.optimizationLevel : options.Compile.debugLevel;
            option = level[0] - '0';
        }
        else
            return false;
    }
    options.VirtualPath = virtualPath;
    return options.Input.extension() == ".luau" && options.Output.extension() == ".luauc" &&
        !(options.Deterministic && options.NumericFormula) &&
        (!options.Deterministic || (options.VirtualPath.starts_with('@') && options.VirtualPath.ends_with(".luau") &&
            options.VirtualPath.find('/') != std::string_view::npos));
}

int Compile(const Options& options)
{
    std::ifstream in(options.Input, std::ios::binary);
    if (!in)
    {
        std::fputs("Unable to open input script\n", stderr);
        return 1;
    }
    const std::string source((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (in.bad())
        return 1;

    std::string error;
    if (options.Deterministic && !lf::det::ValidateSource(options.VirtualPath, source, error))
    {
        std::fprintf(stderr, "%s\n", error.c_str());
        return 1;
    }
    char* buffer = nullptr;
    std::size_t size = 0;
    const auto status = options.Deterministic
        ? luauflow_compile_deterministic_safe(source.data(), source.size(), &buffer, &size)
        : options.NumericFormula ? luauflow_compile_numeric_formula_safe(source.data(), source.size(), &buffer, &size)
        : luauflow_compile_safe(source.data(), source.size(), &options.Compile, &buffer, &size);
    const std::unique_ptr<char, decltype(&luauflow_free_buffer)> bytecode(buffer, luauflow_free_buffer);
    if (status != LUAUFLOW_THIRDPARTY_OK)
    {
        if (buffer)
            std::fwrite(buffer, 1, size, stderr);
        std::fprintf(stderr, "\nLuau compilation failed (status %d)\n", status);
        return 1;
    }
    std::ofstream out(options.Output, std::ios::binary | std::ios::trunc);
    out.write(buffer, static_cast<std::streamsize>(size));
    out.close();
    if (!out)
    {
        std::fputs("Unable to write output bytecode\n", stderr);
        return 1;
    }
    if (options.Deterministic || options.NumericFormula)
    {
        for (const auto byte : lf::det::ComputeSha256({reinterpret_cast<const std::uint8_t*>(buffer), size}))
            std::printf("%02x", static_cast<unsigned>(byte));
        std::puts("");
    }
    return 0;
}
}

#ifdef _WIN32
int wmain(int argc, wchar_t** argv)
#else
int main(int argc, char** argv)
#endif
{
    Options options;
    std::string virtualPath;
    if (!ParseOptions(argc, argv, options, virtualPath))
    {
        std::fputs("Usage: LuauFlowCompiler --input file.luau --output file.luauc [--opt 0-2] [--debug 0-2] "
            "[--numeric-formula | --deterministic --virtual-path @alias/file.luau]\n", stderr);
        return 2;
    }
    return Compile(options);
}

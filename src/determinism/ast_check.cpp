// Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
#include "luauflow/determinism.hpp"

#include "luauflow_thirdparty_bridge.h"

namespace lf::det
{
namespace
{
std::string_view Trim(std::string_view text)
{
    constexpr std::string_view space = " \t\r";
    const auto first = text.find_first_not_of(space);
    if (first == std::string_view::npos)
        return {};
    return text.substr(first, text.find_last_not_of(space) - first + 1);
}

bool IsCanonicalScriptPath(std::string_view path, std::string_view extension)
{
    if (!path.starts_with('@') || !path.ends_with(extension))
        return false;
    path.remove_prefix(1);
    const auto slash = path.find('/');
    if (slash == std::string_view::npos || slash == 0)
        return false;
    path.remove_suffix(extension.size());
    if (path.size() <= slash + 1)
        return false;

    constexpr std::string_view characters = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.-";
    while (!path.empty())
    {
        const auto split = path.find('/');
        const auto part = path.substr(0, split);
        if (part.empty() || part.back() == '.' || part.find_first_not_of(characters) != std::string_view::npos)
            return false;
        if (split == std::string_view::npos)
            return true;
        path.remove_prefix(split + 1);
    }
    return false;
}

int HexDigit(char digit)
{
    if (digit >= '0' && digit <= '9')
        return digit - '0';
    if (digit >= 'a' && digit <= 'f')
        return digit - 'a' + 10;
    if (digit >= 'A' && digit <= 'F')
        return digit - 'A' + 10;
    return -1;
}

bool ParseDigest(std::string_view hex, Sha256Digest& digest)
{
    if (hex.size() != 2 * digest.size())
        return false;
    for (std::size_t i = 0; i < digest.size(); ++i)
    {
        const int hi = HexDigit(hex[2 * i]);
        const int lo = HexDigit(hex[2 * i + 1]);
        if (hi < 0 || lo < 0)
            return false;
        digest[i] = static_cast<std::uint8_t>(16 * hi + lo);
    }
    return true;
}

}

bool ValidateSource(std::string_view virtualPath, std::string_view source, std::string& outError)
{
    // The generator emits a native header hint which deterministic compilation strips.
    std::uint32_t flags = LUAUFLOW_DETERMINISTIC_STRICT_NUMBERS;
    if ((virtualPath.ends_with(".buffer.gen.luau") || virtualPath.ends_with("_manifest.gen.luau")) &&
        IsCanonicalScriptPath(virtualPath, ".luau"))
        flags |= LUAUFLOW_DETERMINISTIC_ALLOW_NATIVE_HEADER;

    char* diagnostic = nullptr;
    std::size_t size = 0;
    const auto status = luauflow_validate_deterministic_ast_safe(source.empty() ? "" : source.data(), source.size(),
        flags, &diagnostic, &size);
    outError.clear();
    if (status != LUAUFLOW_THIRDPARTY_OK)
    {
        outError.assign(virtualPath);
        outError += ':';
        if (diagnostic)
        {
            outError.append(diagnostic, size);
        }
        else
            outError += " deterministic AST validation failed (status " + std::to_string(status) + ")";
    }
    luauflow_free_buffer(diagnostic);
    return status == LUAUFLOW_THIRDPARTY_OK;
}

bool VerifiedBytecodeManifest::Parse(std::string_view text, std::string& outError)
{
    decltype(m_Digests) digests;
    outError.clear();
    for (std::size_t lineNumber = 1; !text.empty(); ++lineNumber)
    {
        const auto end = text.find('\n');
        auto line = text.substr(0, end);
        text = end == std::string_view::npos ? std::string_view{} : text.substr(end + 1);
        line = Trim(line.substr(0, line.find('#')));
        if (line.empty())
            continue;
        const auto split = line.find_first_of(" \t");
        const auto path = line.substr(0, split);
        Sha256Digest digest{};
        if (split == std::string_view::npos || !IsCanonicalScriptPath(path, ".luauc") ||
            !ParseDigest(Trim(line.substr(split)), digest) || !digests.emplace(path, digest).second)
        {
            outError = "Invalid or duplicate det_verified.manifest entry at line " + std::to_string(lineNumber);
            return false;
        }
    }

    m_Digests.swap(digests);
    return true;
}

bool VerifiedBytecodeManifest::Verify(std::string_view virtualPath, std::span<const std::uint8_t> bytecode,
    std::string& outError) const
{
    const auto entry = m_Digests.find(virtualPath);
    if (entry != m_Digests.end() && ComputeSha256(bytecode) == entry->second)
    {
        outError.clear();
        return true;
    }
    outError.assign(virtualPath);
    outError += entry == m_Digests.end() ? ": missing from det_verified.manifest" : ": bytecode SHA-256 mismatch";
    return false;
}
}

// Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
#pragma once

#include "luauflow/types.hpp"

#include <array>
#include <map>
#include <span>
#include <string>

namespace lf::det
{
LF_API bool ValidateSource(std::string_view virtualPath, std::string_view source, std::string& outError);

using Sha256Digest = std::array<std::uint8_t, 32>;
LF_API Sha256Digest ComputeSha256(std::span<const std::uint8_t> data);

class VerifiedBytecodeManifest
{
public:
    // A failed parse leaves the previous manifest intact.
    LF_API bool Parse(std::string_view text, std::string& outError);
    LF_API bool Verify(std::string_view virtualPath, std::span<const std::uint8_t> bytecode,
        std::string& outError) const;

private:
    std::map<std::string, Sha256Digest, std::less<>> m_Digests;
};

// All operands and results are raw fixed values (scale 10000).
// On failure, the output is left untouched.
LF_API bool FixedAdd(std::int64_t a, std::int64_t b, std::int64_t& out);
LF_API bool FixedSub(std::int64_t a, std::int64_t b, std::int64_t& out);
LF_API bool FixedMul(std::int64_t a, std::int64_t b, std::int64_t& out);
LF_API bool FixedDiv(std::int64_t a, std::int64_t b, std::int64_t& out);
LF_API bool FixedSqrt(std::int64_t a, std::int64_t& out);

// Quantized radians: one quarter turn is 15708, a full turn is 62832.
// FixedAtan2 returns a principal angle in [-31416, 31416] and maps (0, 0) to 0.
inline constexpr std::int64_t FixedPi = 31416;
LF_API std::int64_t FixedSin(std::int64_t angleFixed);
LF_API std::int64_t FixedCos(std::int64_t angleFixed);
LF_API std::int64_t FixedAtan2(std::int64_t y, std::int64_t x);

using RngState = std::array<std::uint64_t, 4>;

struct Rng
{
    LF_API explicit Rng(std::uint64_t seed = 0);
    LF_API void Seed(std::uint64_t seed);
    LF_API std::uint64_t Next();
    // Uniform result in [0, bound). Requires a nonzero bound and valid PRNG state.
    LF_API std::uint64_t Below(std::uint64_t bound);

    // Checkpoints store the four words in order, as little-endian uint64 values.
    // Restored Xoshiro state must contain at least one nonzero word.
    RngState State{};
};
}

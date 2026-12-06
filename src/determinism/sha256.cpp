// Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
#include "luauflow/determinism.hpp"

#include <bit>
#include <cstring>

namespace lf::det
{
namespace
{
constexpr std::array<std::uint32_t, 64> RoundConstants{
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2
};

void Compress(std::array<std::uint32_t, 8>& state, const std::uint8_t* block)
{
    std::array<std::uint32_t, 64> words{};
    for (std::size_t i = 0; i < 16; ++i)
    {
        const auto* bytes = block + 4 * i;
        words[i] = (std::uint32_t{bytes[0]} << 24) | (std::uint32_t{bytes[1]} << 16) |
            (std::uint32_t{bytes[2]} << 8) | bytes[3];
    }
    for (std::size_t i = 16; i < words.size(); ++i)
    {
        const auto x = words[i - 15];
        const auto y = words[i - 2];
        const auto sigma0 = std::rotr(x, 7) ^ std::rotr(x, 18) ^ (x >> 3);
        const auto sigma1 = std::rotr(y, 17) ^ std::rotr(y, 19) ^ (y >> 10);
        words[i] = words[i - 16] + sigma0 + words[i - 7] + sigma1;
    }

    auto [a, b, c, d, e, f, g, h] = state;
    for (std::size_t i = 0; i < words.size(); ++i)
    {
        const auto sigma1 = std::rotr(e, 6) ^ std::rotr(e, 11) ^ std::rotr(e, 25);
        const auto choose = (e & f) ^ (~e & g);
        const auto t1 = h + sigma1 + choose + RoundConstants[i] + words[i];
        const auto sigma0 = std::rotr(a, 2) ^ std::rotr(a, 13) ^ std::rotr(a, 22);
        const auto majority = (a & b) ^ (a & c) ^ (b & c);
        h = g;
        g = f;
        f = e;
        e = d + t1;
        d = c;
        c = b;
        b = a;
        a = t1 + sigma0 + majority;
    }
    const std::array working{a, b, c, d, e, f, g, h};
    for (std::size_t i = 0; i < state.size(); ++i)
        state[i] += working[i];
}
}

Sha256Digest ComputeSha256(std::span<const std::uint8_t> data)
{
    std::array<std::uint32_t, 8> state{
        0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19
    };
    const auto bitCount = static_cast<std::uint64_t>(data.size()) * 8;
    while (data.size() >= 64)
    {
        Compress(state, data.data());
        data = data.subspan(64);
    }

    std::array<std::uint8_t, 128> finalBlocks{};
    if (!data.empty())
        std::memcpy(finalBlocks.data(), data.data(), data.size());
    finalBlocks[data.size()] = 0x80;
    const std::size_t finalSize = data.size() < 56 ? 64 : 128;
    for (std::size_t i = 0; i < 8; ++i)
        finalBlocks[finalSize - 1 - i] = static_cast<std::uint8_t>(bitCount >> (8 * i));
    Compress(state, finalBlocks.data());
    if (finalSize == 128)
        Compress(state, finalBlocks.data() + 64);

    Sha256Digest digest{};
    for (std::size_t i = 0; i < digest.size(); ++i)
        digest[i] = static_cast<std::uint8_t>(state[i / 4] >> (24 - 8 * (i % 4)));
    return digest;
}
}

// Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
#include "luauflow/determinism.hpp"

#include <bit>

namespace lf::det
{
Rng::Rng(std::uint64_t seed)
{
    Seed(seed);
}

void Rng::Seed(std::uint64_t seed)
{
    for (auto& word : State)
    {
        seed += 0x9E3779B97F4A7C15ull;
        auto mixed = seed;
        mixed = (mixed ^ (mixed >> 30)) * 0xBF58476D1CE4E5B9ull;
        mixed = (mixed ^ (mixed >> 27)) * 0x94D049BB133111EBull;
        word = mixed ^ (mixed >> 31);
    }
}

std::uint64_t Rng::Next()
{
    const auto result = std::rotl(State[1] * 5, 7) * 9;
    const auto shifted = State[1] << 17;
    State[2] ^= State[0];
    State[3] ^= State[1];
    State[1] ^= State[2];
    State[0] ^= State[3];
    State[2] ^= shifted;
    State[3] = std::rotl(State[3], 45);
    return result;
}

std::uint64_t Rng::Below(std::uint64_t bound)
{
    const auto threshold = (std::uint64_t{0} - bound) % bound;
    std::uint64_t sample;
    do
        sample = Next();
    while (sample < threshold);
    return sample % bound;
}
}

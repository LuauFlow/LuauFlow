// Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
#pragma once

#include <compare>
#include <cstdint>

#if defined(_MSC_VER) && !defined(__clang__)
#include <intrin.h>
#endif

namespace lf::det::detail
{
struct WideUInt
{
    std::uint64_t Hi;
    std::uint64_t Lo;

    auto operator<=>(const WideUInt&) const = default;
};

inline WideUInt Multiply(std::uint64_t a, std::uint64_t b)
{
#if defined(_MSC_VER) && !defined(__clang__)
    WideUInt result{};
    result.Lo = _umul128(a, b, &result.Hi);
    return result;
#else
    const auto result = static_cast<__uint128_t>(a) * b;
    return {static_cast<std::uint64_t>(result >> 64), static_cast<std::uint64_t>(result)};
#endif
}

inline std::uint64_t Divide(WideUInt value, std::uint64_t divisor)
{
#if defined(_MSC_VER) && !defined(__clang__)
    std::uint64_t remainder;
    return _udiv128(value.Hi, value.Lo, divisor, &remainder);
#else
    return static_cast<std::uint64_t>(((static_cast<__uint128_t>(value.Hi) << 64) | value.Lo) / divisor);
#endif
}

inline WideUInt Add(WideUInt a, WideUInt b)
{
    const auto low = a.Lo + b.Lo;
    return {a.Hi + b.Hi + (low < a.Lo), low};
}

inline std::uint64_t Magnitude(std::int64_t value)
{
    const auto bits = static_cast<std::uint64_t>(value);
    return value < 0 ? std::uint64_t{0} - bits : bits;
}

// high is an exclusive bound on the square root for the caller's domain.
inline std::uint64_t Sqrt(WideUInt radicand, std::uint64_t high)
{
    std::uint64_t low = 0;
    while (high - low > 1)
    {
        const auto mid = low + (high - low) / 2;
        if (Multiply(mid, mid) <= radicand)
            low = mid;
        else
            high = mid;
    }
    return low;
}
}

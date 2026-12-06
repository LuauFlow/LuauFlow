// Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
#include "luauflow/determinism.hpp"
#include "wide_math.hpp"

#include <bit>

namespace lf::det
{
namespace
{
using detail::Divide;
using detail::Magnitude;
using detail::Multiply;
using detail::WideUInt;

bool ScaledQuotient(WideUInt numerator, std::uint64_t divisor, bool negative, std::int64_t& out)
{
    // A high word at least as large as the divisor would overflow a 64-bit quotient.
    if (numerator.Hi >= divisor)
        return false;
    const auto quotient = Divide(numerator, divisor);
    if (quotient > static_cast<std::uint64_t>(Fixed::MaxRaw))
        return false;
    out = negative ? -static_cast<std::int64_t>(quotient) : static_cast<std::int64_t>(quotient);
    return true;
}

constexpr auto QuarterTurn = FixedPi / 2;
constexpr auto FullTurn = FixedPi * 2;
constexpr std::int64_t AngleUnitsPerQuarter = 100000000000000;
constexpr std::int64_t VectorUnit = std::int64_t{1} << 49;
constexpr std::int64_t CordicGainInverse = 341853011478205;

// atan(2^-i), rounded to integer units of 1e-14 quarter turns.
constexpr std::array<std::int64_t, 42> CordicAngles{
    50000000000000, 29516723530087, 15595826075474, 7916684832113, 3973704861108, 1988789564718,
    994637455790, 497349078734, 248678333743, 124339641185, 62169879882, 31084947352,
    15542474603, 7771237417, 3885618723, 1942809363, 971404682, 485702341, 242851170,
    121425585, 60712793, 30356396, 15178198, 7589099, 3794550, 1897275, 948637, 474319,
    237159, 118580, 59290, 29645, 14822, 7411, 3706, 1853, 926, 463, 232, 116, 58, 29
};

std::int64_t SinReduced(std::int64_t angle)
{
    const bool negative = angle < 0;
    if (negative)
        angle = -angle;
    if (angle > QuarterTurn)
        angle = FixedPi - angle;
    if (angle == 0)
        return 0;
    if (angle == QuarterTurn)
        return negative ? -Fixed::Scale : Fixed::Scale;
    if (angle * 3 == QuarterTurn)
        return negative ? -Fixed::Scale / 2 : Fixed::Scale / 2;

    std::int64_t phase = angle * AngleUnitsPerQuarter / QuarterTurn;
    std::int64_t x = CordicGainInverse;
    std::int64_t y = 0;
    for (std::size_t i = 0; i < CordicAngles.size(); ++i)
    {
        const auto direction = phase >= 0 ? 1 : -1;
        const auto deltaX = direction * (y >> i);
        y += direction * (x >> i);
        x -= deltaX;
        phase -= direction * CordicAngles[i];
    }
    return (negative ? -y : y) * Fixed::Scale / VectorUnit;
}
}

bool FixedAdd(std::int64_t a, std::int64_t b, std::int64_t& out)
{
    if (!Fixed{a}.IsInValidRange() || !Fixed{b}.IsInValidRange() ||
        (b > 0 && a > Fixed::MaxRaw - b) || (b < 0 && a < Fixed::MinRaw - b))
        return false;
    out = a + b;
    return true;
}

bool FixedSub(std::int64_t a, std::int64_t b, std::int64_t& out)
{
    return Fixed{b}.IsInValidRange() && FixedAdd(a, -b, out);
}

bool FixedMul(std::int64_t a, std::int64_t b, std::int64_t& out)
{
    return Fixed{a}.IsInValidRange() && Fixed{b}.IsInValidRange() &&
        ScaledQuotient(Multiply(Magnitude(a), Magnitude(b)), Fixed::Scale, (a < 0) != (b < 0), out);
}

bool FixedDiv(std::int64_t a, std::int64_t b, std::int64_t& out)
{
    return Fixed{a}.IsInValidRange() && Fixed{b}.IsInValidRange() && b != 0 &&
        ScaledQuotient(Multiply(Magnitude(a), Fixed::Scale), Magnitude(b), (a < 0) != (b < 0), out);
}

bool FixedSqrt(std::int64_t a, std::int64_t& out)
{
    if (a < 0 || a > Fixed::MaxRaw)
        return false;

    const auto radicand = Multiply(static_cast<std::uint64_t>(a), Fixed::Scale);
    out = static_cast<std::int64_t>(detail::Sqrt(radicand, std::uint64_t{1} << 34));
    return true;
}

std::int64_t FixedSin(std::int64_t angleFixed)
{
    auto angle = angleFixed % FullTurn;
    if (angle > FixedPi)
        angle -= FullTurn;
    else if (angle < -FixedPi)
        angle += FullTurn;
    return SinReduced(angle);
}

std::int64_t FixedCos(std::int64_t angleFixed)
{
    return FixedSin(angleFixed % FullTurn + QuarterTurn);
}

std::int64_t FixedAtan2(std::int64_t y, std::int64_t x)
{
    if (y == 0)
        return x < 0 ? FixedPi : 0;
    if (x == 0)
        return y < 0 ? -QuarterTurn : QuarterTurn;

    // Work in the first quadrant with headroom for CORDIC's vector gain.
    const auto absX = Magnitude(x);
    const auto absY = Magnitude(y);
    const auto width = static_cast<int>(std::bit_width(absX | absY));
    const auto normalize = [width](std::uint64_t value) {
        return static_cast<std::int64_t>(width <= 59 ? value << (59 - width) : value >> (width - 59));
    };
    auto vx = normalize(absX);
    auto vy = normalize(absY);
    std::int64_t phase = 0;
    for (std::size_t i = 0; i < CordicAngles.size() && vy != 0; ++i)
    {
        const auto direction = vy > 0 ? 1 : -1;
        const auto deltaX = direction * (vy >> i);
        vy -= direction * (vx >> i);
        vx += deltaX;
        phase += direction * CordicAngles[i];
    }
    if (phase < 0)
        phase = 0;
    if (phase > AngleUnitsPerQuarter)
        phase = AngleUnitsPerQuarter;
    if (x < 0)
        phase = 2 * AngleUnitsPerQuarter - phase;
    const auto angle = phase * QuarterTurn / AngleUnitsPerQuarter;
    return y < 0 ? -angle : angle;
}
}

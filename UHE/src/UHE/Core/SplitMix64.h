#pragma once

#include "UHE/Core/Core.h"

namespace UHE
{
/// SplitMix64's output function: spreads a seed or a UUID over all 64 bits.
/// It is a bijection, so distinct inputs never give the same output.
constexpr u64 SplitMix64(u64 value)
{
    u64 z = value + 0x9e3779b97f4a7c15ull;
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
    return z ^ (z >> 31);
}
} // namespace UHE

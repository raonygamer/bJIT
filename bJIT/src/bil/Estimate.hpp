#pragma once

#include <cstdint>

// The SSE estimates RCPSS, RCPPS, RSQRTSS and RSQRTPS give, as Intel's processors give
// them, bit for bit, by single's bits: the architecture only bounds their error, and the
// host's own instructions differ by vendor. Each is a table of the reciprocal, or reciprocal
// square root, at the middle of an interval of the input's significand, rounded to nearest
// at 12 bits after the point: 11 bits of the significand index the reciprocal's, and the
// exponent's lowest bit and 10 of the significand's the reciprocal square root's.
namespace bjit::bil
{
    // Zero and denormals give the infinity of their sign, infinities the zero of theirs,
    // and results below the least normal zero. A NaN gives itself quiet.
    std::uint32_t reciprocalEstimate(std::uint32_t bits) noexcept;
    // Zero and denormals give the infinity of their sign, +infinity +0, and other negative
    // values the default NaN. A NaN gives itself quiet.
    std::uint32_t reciprocalSqrtEstimate(std::uint32_t bits) noexcept;
}

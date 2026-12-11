#pragma once

#include <limits>
#include <numbers>

// The f64 values the x87 lifting uses: those FLD's constants push, rounded to nearest, and
// the bounds its classifications compare against. See docs/x87.md.
namespace bjit::lift::x87constants
{
    inline constexpr double Zero = 0.0;
    inline constexpr double One = 1.0;
    inline constexpr double Eight = 8.0;
    inline constexpr double Pi = std::numbers::pi;
    inline constexpr double Log2E = std::numbers::log2e;
    // log2(10) and log10(2), rounded to nearest.
    inline constexpr double Log2Ten = 3.321928094887362347870319429489390175864831393;
    inline constexpr double Log10Two = 0.301029995663981195213738894724493026768189881;
    inline constexpr double Ln2 = std::numbers::ln2;
    inline constexpr double Infinity = std::numeric_limits<double>::infinity();
    // The least normal f64: below it, and above zero, are the denormals.
    inline constexpr double LeastNormal = 0x1p-1022;
}

#pragma once

namespace bjit
{
    // What the host's processor has that translated code may use, where it has a fallback
    // without: the processor bJIT runs on, detected once, and the same on every core.
    struct HostFeatures
    {
        // Whether Magnum's rewrites apply to this host's translations: amd64's only.
#if defined(__aarch64__) || defined(_M_ARM64)
        static constexpr bool Optimizes = false;
#else
        static constexpr bool Optimizes = true;
#endif
        // Whether this host has a lowering, see docs/lowering.md: amd64 only.
#if defined(__aarch64__) || defined(_M_ARM64)
        static constexpr bool Lowers = false;
#else
        static constexpr bool Lowers = true;
#endif

        // amd64: BMI2, whose SHRX and RORX shift without changing the flags.
        bool BMI2 = false;
        // amd64: SSE3's FISTTP, which stores an x87 value truncated, whatever the control
        // word's rounding.
        bool SSE3 = false;
        // amd64: POPCNT, which counts a value's set bits.
        bool POPCNT = false;
        // amd64: SSE4.1's ROUNDSD, which rounds to an integer in a mode it names.
        bool SSE41 = false;
        // aarch64: FEAT_FlagM's CFINV, which inverts the carry in one instruction.
        bool FlagM = false;
        // aarch64: FEAT_LSE's atomic instructions, in place of exclusive-access loops.
        bool LSE = false;

        static HostFeatures detect() noexcept;
    };
}

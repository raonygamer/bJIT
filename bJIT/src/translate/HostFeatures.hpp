#pragma once

namespace bjit::translate
{
    /// What the host's processor has that translated code may use, where it has a fallback
    /// without: the processor bJIT runs on, detected once, and the same on every core.
    struct HostFeatures
    {
        /// BMI2, whose SHRX and RORX shift without changing the flags.
        bool BMI2 = false;
        /// SSE3's FISTTP, which stores an x87 value truncated, whatever the control word's
        /// rounding.
        bool SSE3 = false;
        /// Three-operand scalar conversions and interleaves, with OS support for AVX state.
        bool AVX = false;

        /// @return What the processor this runs on has.
        static HostFeatures Detect() noexcept;
    };
}

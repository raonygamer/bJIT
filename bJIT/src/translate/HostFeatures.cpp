#include "translate/HostFeatures.hpp"

#include <asmjit/core.h>

namespace bjit
{
    HostFeatures HostFeatures::detect() noexcept
    {
        const asmjit::CpuFeatures& features = asmjit::CpuInfo::host().features();
        HostFeatures detected;
#if defined(__aarch64__) || defined(_M_ARM64)
        detected.FlagM = features.arm().has_flagm();
        detected.LSE = features.arm().has_lse();
#else
        detected.BMI2 = features.x86().has_bmi2();
        detected.SSE3 = features.x86().has_sse3();
        detected.POPCNT = features.x86().has_popcnt();
#endif
        return detected;
    }
}

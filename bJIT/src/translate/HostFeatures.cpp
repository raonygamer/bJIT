#include "translate/HostFeatures.hpp"

#include <asmjit/core.h>

namespace bjit
{
    HostFeatures HostFeatures::detect() noexcept
    {
        const asmjit::CpuFeatures& features = asmjit::CpuInfo::host().features();
        HostFeatures detected;
        detected.BMI2 = features.x86().has_bmi2();
        detected.SSE3 = features.x86().has_sse3();
        return detected;
    }
}

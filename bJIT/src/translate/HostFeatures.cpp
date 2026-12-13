#include "translate/HostFeatures.hpp"

#include <asmjit/core.h>

namespace bjit::translate
{
    HostFeatures HostFeatures::Detect() noexcept
    {
        const asmjit::CpuFeatures& features = asmjit::CpuInfo::host().features();
        HostFeatures detected;
        detected.BMI2 = features.x86().has_bmi2();
        detected.SSE3 = features.x86().has_sse3();
        detected.AVX = features.x86().has_avx();
        return detected;
    }
}

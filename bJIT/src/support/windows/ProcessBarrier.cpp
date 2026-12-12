#include "support/ProcessBarrier.hpp"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

namespace bjit
{
    bool ProcessBarrierAvailable() noexcept
    {
        return true;
    }

    void ProcessBarrier() noexcept
    {
        FlushProcessWriteBuffers();
    }
}

#include "support/ProcessBarrier.hpp"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

namespace bjit
{
    bool processBarrierAvailable() noexcept
    {
        return true;
    }

    void processBarrier() noexcept
    {
        FlushProcessWriteBuffers();
    }
}

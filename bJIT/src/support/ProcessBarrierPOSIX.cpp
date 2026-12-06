#include "support/ProcessBarrier.hpp"

#ifdef __linux__
#include <linux/membarrier.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace bjit
{
#ifdef __linux__
    namespace
    {
        long membarrier(int command) noexcept
        {
            return syscall(SYS_membarrier, command, 0, 0);
        }

        // The expedited private command interrupts only the process's own threads that are
        // running, and needs the process registered for it once.
        bool registerBarrier() noexcept
        {
            const long commands = membarrier(MEMBARRIER_CMD_QUERY);
            if (commands < 0 || !(commands & MEMBARRIER_CMD_PRIVATE_EXPEDITED) || !(commands & MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED))
            {
                return false;
            }
            return membarrier(MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED) == 0;
        }
    }

    bool processBarrierAvailable() noexcept
    {
        static const bool s_Available = registerBarrier();
        return s_Available;
    }

    void processBarrier() noexcept
    {
        membarrier(MEMBARRIER_CMD_PRIVATE_EXPEDITED);
    }
#else
    bool processBarrierAvailable() noexcept
    {
        return false;
    }

    void processBarrier() noexcept
    {
    }
#endif
}

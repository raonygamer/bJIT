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
        /// Issues one membarrier command.
        ///
        /// @param command The MEMBARRIER_CMD_ asked for.
        /// @return The command's result: for a query, the commands offered; -1 where it failed.
        long Membarrier(int command) noexcept
        {
            return syscall(SYS_membarrier, command, 0, 0);
        }

        /// Registers the process for the expedited private command, which interrupts only the
        /// process's own threads that are running and needs the registration once.
        ///
        /// @return Whether the system offers the command and the registration succeeded.
        bool RegisterBarrier() noexcept
        {
            const long commands = Membarrier(MEMBARRIER_CMD_QUERY);
            if (commands < 0 || !(commands & MEMBARRIER_CMD_PRIVATE_EXPEDITED) || !(commands & MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED))
            {
                return false;
            }
            return Membarrier(MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED) == 0;
        }
    }

    bool ProcessBarrierAvailable() noexcept
    {
        static const bool Available = RegisterBarrier();
        return Available;
    }

    void ProcessBarrier() noexcept
    {
        Membarrier(MEMBARRIER_CMD_PRIVATE_EXPEDITED);
    }
#else
    bool ProcessBarrierAvailable() noexcept
    {
        return false;
    }

    void ProcessBarrier() noexcept
    {
    }
#endif
}

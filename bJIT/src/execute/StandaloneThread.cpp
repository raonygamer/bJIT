#include "execute/StandaloneThread.hpp"

#include <algorithm>
#include <cstddef>

namespace bjit
{
    namespace
    {
        constexpr guest::Address s_GuestSpaceEnd = 0x80000000;

        // The Xbox kernel's processor control region, which guests reach through FS. Layout
        // as in Cxbx-Reloaded's xboxkrnl headers: an NT_TIB, then SelfPcr, Prcb, Irql and the
        // KPRCB, whose first field is the current thread.
        struct KPCR
        {
            guest::Address ExceptionList;
            guest::Address StackBase;
            guest::Address StackLimit;
            guest::Address SubSystemTib;
            guest::Address FiberData;
            guest::Address ArbitraryUserPointer;
            guest::Address Self;
            guest::Address SelfPcr;
            guest::Address Prcb;
            std::uint8_t Irql;
            std::uint8_t Padding[3];
            guest::Address CurrentThread;
        };

        static_assert(offsetof(KPCR, Self) == 0x18);
        static_assert(offsetof(KPCR, SelfPcr) == 0x1C);
        static_assert(offsetof(KPCR, Prcb) == 0x20);
        static_assert(offsetof(KPCR, CurrentThread) == 0x28);

        // The control region page holds the KPCR; the thread object follows on the next page.
        constexpr std::uint32_t s_ThreadObjectOffset = 0x1000;
        constexpr std::uint32_t s_ControlRegionSize = 0x2000;
        constexpr guest::Address s_EndOfExceptionList = 0xFFFFFFFF;
    }

    Result<StandaloneThread> StandaloneThread::create(guest::Address startAddress, std::uint32_t stackSize, guest::Address searchFrom)
    {
        const std::size_t granularity = guest::Reservation::GetGranularity();
        const std::size_t stackBytes = (std::max<std::size_t>(stackSize, granularity) + granularity - 1) / granularity * granularity;

        StandaloneThread thread;
        auto stack = guest::Reservation::ReserveWithin(searchFrom, s_GuestSpaceEnd, stackBytes);
        if (!stack)
        {
            return std::unexpected(std::move(stack.error()));
        }
        thread.m_Stack = std::move(*stack);
        auto control = guest::Reservation::ReserveWithin(searchFrom, s_GuestSpaceEnd, std::max<std::size_t>(s_ControlRegionSize, granularity));
        if (!control)
        {
            return std::unexpected(std::move(control.error()));
        }
        thread.m_ControlRegion = std::move(*control);

        if (auto result = thread.m_Stack.Commit(thread.m_Stack.GetBase(), thread.m_Stack.GetSize()); !result)
        {
            return std::unexpected(std::move(result.error()));
        }
        if (auto result = thread.m_ControlRegion.Commit(thread.m_ControlRegion.GetBase(), s_ControlRegionSize); !result)
        {
            return std::unexpected(std::move(result.error()));
        }

        const guest::Address stackBase = thread.m_Stack.GetBase() + static_cast<guest::Address>(thread.m_Stack.GetSize());
        const guest::Address kpcr = thread.m_ControlRegion.GetBase();
        guest::Store(kpcr, KPCR{
                               .ExceptionList = s_EndOfExceptionList,
                               .StackBase = stackBase,
                               .StackLimit = thread.m_Stack.GetBase(),
                               .SubSystemTib = 0,
                               .FiberData = 0,
                               .ArbitraryUserPointer = 0,
                               .Self = kpcr,
                               .SelfPcr = kpcr,
                               .Prcb = kpcr + static_cast<guest::Address>(offsetof(KPCR, CurrentThread)),
                               .Irql = 0,
                               .Padding = {},
                               .CurrentThread = kpcr + s_ThreadObjectOffset,
                           });

        // The start routine finds the exit address as its return address.
        const guest::Address stackPointer = stackBase - 4;
        guest::Store(stackPointer, ThreadExitAddress);

        thread.m_Start = ThreadStart{ .EntryPoint = startAddress, .StackPointer = stackPointer, .FSBase = kpcr };
        return thread;
    }
}

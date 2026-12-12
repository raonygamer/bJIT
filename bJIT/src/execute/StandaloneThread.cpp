#include "execute/StandaloneThread.hpp"

#include <algorithm>
#include <cstddef>

namespace bjit::execute
{
    namespace
    {
        /// The end of the range the stack and the control region are reserved in, exclusive.
        constexpr guest::Address GuestSpaceEnd = 0x80000000;

        /// The Xbox kernel's processor control region, which guests reach through FS.
        ///
        /// Layout as in Cxbx-Reloaded's xboxkrnl headers: an NT_TIB, then SelfPcr, Prcb, Irql and
        /// the KPRCB, whose first field is the current thread.
        struct KPCR
        {
            guest::Address ExceptionList;        ///< The SEH chain's head, or EndOfExceptionList.
            guest::Address StackBase;            ///< The stack's top, exclusive.
            guest::Address StackLimit;           ///< The stack's lowest address.
            guest::Address SubSystemTib;         ///< Zero here.
            guest::Address FiberData;            ///< Zero here.
            guest::Address ArbitraryUserPointer; ///< Zero here.
            guest::Address Self;                 ///< The NT_TIB's own address.
            guest::Address SelfPcr;              ///< The KPCR's own address.
            guest::Address Prcb;                 ///< The KPRCB, which starts at CurrentThread.
            std::uint8_t Irql;                   ///< The interrupt request level, 0 here.
            std::uint8_t Padding[3];             ///< Aligns the KPRCB.
            guest::Address CurrentThread;        ///< The thread object.
        };

        static_assert(offsetof(KPCR, Self) == 0x18);
        static_assert(offsetof(KPCR, SelfPcr) == 0x1C);
        static_assert(offsetof(KPCR, Prcb) == 0x20);
        static_assert(offsetof(KPCR, CurrentThread) == 0x28);

        /// Where the thread object is in the control region: its first page holds the KPCR, and
        /// the thread object follows on the next page.
        constexpr std::uint32_t ThreadObjectOffset = 0x1000;
        /// The control region's size: the KPCR's page and the thread object's.
        constexpr std::uint32_t ControlRegionSize = 0x2000;
        /// The exception list's end marker, which an empty list holds.
        constexpr guest::Address EndOfExceptionList = 0xFFFFFFFF;
    }

    Result<StandaloneThread> StandaloneThread::Create(guest::Address startAddress, std::uint32_t stackSize, guest::Address searchFrom)
    {
        const std::size_t granularity = guest::Reservation::GetGranularity();
        const std::size_t stackBytes = (std::max<std::size_t>(stackSize, granularity) + granularity - 1) / granularity * granularity;

        StandaloneThread thread;
        auto stack = guest::Reservation::ReserveWithin(searchFrom, GuestSpaceEnd, stackBytes);
        if (!stack)
        {
            return std::unexpected(std::move(stack.error()));
        }
        thread.stack = std::move(*stack);
        auto control = guest::Reservation::ReserveWithin(searchFrom, GuestSpaceEnd, std::max<std::size_t>(ControlRegionSize, granularity));
        if (!control)
        {
            return std::unexpected(std::move(control.error()));
        }
        thread.controlRegion = std::move(*control);

        if (auto result = thread.stack.Commit(thread.stack.GetBase(), thread.stack.GetSize()); !result)
        {
            return std::unexpected(std::move(result.error()));
        }
        if (auto result = thread.controlRegion.Commit(thread.controlRegion.GetBase(), ControlRegionSize); !result)
        {
            return std::unexpected(std::move(result.error()));
        }

        const guest::Address stackBase = thread.stack.GetBase() + static_cast<guest::Address>(thread.stack.GetSize());
        const guest::Address kpcr = thread.controlRegion.GetBase();
        guest::Store(kpcr, KPCR{
                               .ExceptionList = EndOfExceptionList,
                               .StackBase = stackBase,
                               .StackLimit = thread.stack.GetBase(),
                               .SubSystemTib = 0,
                               .FiberData = 0,
                               .ArbitraryUserPointer = 0,
                               .Self = kpcr,
                               .SelfPcr = kpcr,
                               .Prcb = kpcr + static_cast<guest::Address>(offsetof(KPCR, CurrentThread)),
                               .Irql = 0,
                               .Padding = {},
                               .CurrentThread = kpcr + ThreadObjectOffset,
                           });

        // The start routine finds the exit address as its return address.
        const guest::Address stackPointer = stackBase - 4;
        guest::Store(stackPointer, guest::ThreadExitAddress);

        thread.start = guest::ThreadStart{ .EntryPoint = startAddress, .StackPointer = stackPointer, .FSBase = kpcr };
        return thread;
    }
}

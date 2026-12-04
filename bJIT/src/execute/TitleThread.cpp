#include "execute/TitleThread.hpp"

#include <algorithm>

namespace bjit
{
    namespace
    {
        constexpr Address s_TitleSpaceEnd = 0x80000000;

        // The Xbox kernel's processor control region, which titles reach through FS. Layout
        // as in Cxbx-Reloaded's xboxkrnl headers: an NT_TIB, then SelfPcr, Prcb, Irql and the
        // KPRCB, whose first field is the current thread.
        struct KPCR
        {
            Address ExceptionList;
            Address StackBase;
            Address StackLimit;
            Address SubSystemTib;
            Address FiberData;
            Address ArbitraryUserPointer;
            Address Self;
            Address SelfPcr;
            Address Prcb;
            std::uint8_t Irql;
            std::uint8_t Padding[3];
            Address CurrentThread;
        };

        static_assert(offsetof(KPCR, Self) == 0x18);
        static_assert(offsetof(KPCR, SelfPcr) == 0x1C);
        static_assert(offsetof(KPCR, Prcb) == 0x20);
        static_assert(offsetof(KPCR, CurrentThread) == 0x28);

        // The control region page holds the KPCR; the thread object follows on the next page.
        constexpr std::uint32_t s_ThreadObjectOffset = 0x1000;
        constexpr std::uint32_t s_ControlRegionSize = 0x2000;
        constexpr Address s_EndOfExceptionList = 0xFFFFFFFF;
        constexpr std::uint32_t s_InitialEFLAGS = 0x202;
        constexpr std::uint32_t s_InitialMXCSR = 0x1F80;
        constexpr std::uint16_t s_InitialFPUControl = 0x027F;
    }

    Result<TitleThread> TitleThread::create(Address startAddress, std::uint32_t stackSize, Address searchFrom)
    {
        const std::size_t granularity = AddressReservation::granularity();
        const std::size_t stackBytes = (std::max<std::size_t>(stackSize, granularity) + granularity - 1) / granularity * granularity;

        TitleThread thread;
        auto stack = AddressReservation::reserveWithin(searchFrom, s_TitleSpaceEnd, stackBytes);
        if (!stack)
        {
            return std::unexpected(std::move(stack.error()));
        }
        thread.m_Stack = std::move(*stack);
        auto control = AddressReservation::reserveWithin(searchFrom, s_TitleSpaceEnd, std::max<std::size_t>(s_ControlRegionSize, granularity));
        if (!control)
        {
            return std::unexpected(std::move(control.error()));
        }
        thread.m_ControlRegion = std::move(*control);

        if (auto result = thread.m_Stack.commit(thread.m_Stack.base(), thread.m_Stack.size()); !result)
        {
            return std::unexpected(std::move(result.error()));
        }
        if (auto result = thread.m_ControlRegion.commit(thread.m_ControlRegion.base(), s_ControlRegionSize); !result)
        {
            return std::unexpected(std::move(result.error()));
        }

        const Address stackBase = thread.m_Stack.base() + static_cast<Address>(thread.m_Stack.size());
        const Address kpcr = thread.m_ControlRegion.base();
        store(kpcr, KPCR{
                        .ExceptionList = s_EndOfExceptionList,
                        .StackBase = stackBase,
                        .StackLimit = thread.m_Stack.base(),
                        .SubSystemTib = 0,
                        .FiberData = 0,
                        .ArbitraryUserPointer = 0,
                        .Self = kpcr,
                        .SelfPcr = kpcr,
                        .Prcb = kpcr + static_cast<Address>(offsetof(KPCR, CurrentThread)),
                        .Irql = 0,
                        .Padding = {},
                        .CurrentThread = kpcr + s_ThreadObjectOffset,
                    });

        // The start routine finds the exit address as its return address.
        const Address stackPointer = stackBase - 4;
        store(stackPointer, ThreadExitAddress);

        thread.m_Context = std::make_unique<ThreadContext>();
        ThreadContext& context = *thread.m_Context;
        context.GPR[4] = stackPointer;
        context.EIP = startAddress;
        context.EFLAGS = s_InitialEFLAGS;
        context.MXCSR = s_InitialMXCSR;
        context.FPUControl = s_InitialFPUControl;
        context.KPCR = kpcr;
        return thread;
    }
}

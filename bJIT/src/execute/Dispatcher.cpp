#include "execute/Dispatcher.hpp"

#include "execute/TitleThread.hpp"

namespace bjit
{
    namespace
    {
        // The kernel thunk table holds 0x80000000 | ordinal until kernel exports are bound,
        // so a call through it arrives here with the ordinal in the low bits.
        constexpr Address s_KernelOrdinalBase = 0x80000000;
        constexpr Address s_KernelOrdinalEnd = 0x80000200;
    }

    Result<StopInfo> Dispatcher::run(ThreadContext& context)
    {
        for (;;)
        {
            const Address address = context.EIP;
            if (address == ThreadExitAddress)
            {
                return stopInfo(context, StopReason::ThreadExit);
            }
            if (address >= s_KernelOrdinalBase && address < s_KernelOrdinalEnd)
            {
                return stopInfo(context, StopReason::KernelCall);
            }

            const TranslatedBlock* block = m_Cache.find(address);
            if (!block)
            {
                auto translated = m_Translator.translate(address);
                if (!translated)
                {
                    return std::unexpected(std::move(translated.error()));
                }
                if (!*translated)
                {
                    return stopInfo(context, StopReason::InvalidTarget);
                }
                block = &m_Cache.insert(std::move(**translated));
            }

            context.Target = block->HostStart;
            context.Stop = StopReason::None;
            m_Stubs.enter(context);
            if (context.Stop != StopReason::None)
            {
                return stopInfo(context, context.Stop);
            }
        }
    }

    StopInfo Dispatcher::stopInfo(const ThreadContext& context, StopReason reason) const
    {
        StopInfo info{};
        info.Reason = reason;
        info.Registers = RegisterState{
            .EAX = context.GPR[0],
            .ECX = context.GPR[1],
            .EDX = context.GPR[2],
            .EBX = context.GPR[3],
            .ESP = context.GPR[4],
            .EBP = context.GPR[5],
            .ESI = context.GPR[6],
            .EDI = context.GPR[7],
            .EIP = context.EIP,
            .EFLAGS = context.EFLAGS,
        };
        info.Fault = context.Fault;
        info.FaultAddress = context.FaultAddress;
        if (reason == StopReason::KernelCall)
        {
            info.KernelOrdinal = context.EIP - s_KernelOrdinalBase;
        }
        info.Instruction = m_Translator.describe(context.EIP);
        return info;
    }
}

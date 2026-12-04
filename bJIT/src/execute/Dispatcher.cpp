#include "execute/Dispatcher.hpp"

#include <span>

namespace bjit
{
    namespace
    {
        // The kernel thunk table holds 0x80000000 | ordinal until kernel exports are bound,
        // so a call through it arrives here with the ordinal in the low bits.
        constexpr Address s_KernelOrdinalBase = 0x80000000;
        constexpr Address s_KernelOrdinalEnd = 0x80000200;

        std::uint32_t calleeCleanupBytes(const HostBinding& binding)
        {
            switch (binding.Convention)
            {
            case CallingConvention::Stdcall:
                return binding.ArgumentCount * 4;
            case CallingConvention::Fastcall:
                return binding.ArgumentCount > 2 ? (binding.ArgumentCount - 2) * 4 : 0;
            case CallingConvention::Cdecl:
                return 0;
            }
            return 0;
        }
    }

    Result<StopInfo> Dispatcher::run(ThreadContext& context)
    {
        for (;;)
        {
            // Blocks are not chained yet, so every block returns here and sees a stop request.
            if (m_Environment.StopRequested.load(std::memory_order_relaxed))
            {
                return stopInfo(context, StopReason::Terminated);
            }
            const Address address = context.EIP;
            if (address == ThreadExitAddress)
            {
                return stopInfo(context, StopReason::ThreadExit);
            }
            if (const auto binding = m_Environment.Bindings.find(address))
            {
                if (!callHost(context, *binding))
                {
                    return stopInfo(context, StopReason::ThreadExit);
                }
                continue;
            }
            if (address >= s_KernelOrdinalBase && address < s_KernelOrdinalEnd)
            {
                return stopInfo(context, StopReason::KernelCall);
            }

            auto block = blockAt(address);
            if (!block)
            {
                return std::unexpected(std::move(block.error()));
            }
            if (!*block)
            {
                return stopInfo(context, StopReason::InvalidTarget);
            }
            context.Target = (*block)->HostStart;
            context.Stop = StopReason::None;
            m_Environment.Stubs.enter(context);
            if (context.Stop != StopReason::None)
            {
                return stopInfo(context, context.Stop);
            }
        }
    }

    bool Dispatcher::callHost(ThreadContext& context, const HostBinding& binding) const
    {
        CallFrame frame(std::span<std::uint32_t, 8>(context.GPR), m_Thread, binding.Convention);
        const Address returnAddress = frame.returnAddress();
        binding.Function(frame);
        if (frame.exitsThread())
        {
            return false;
        }
        // Return as the called function would: pop the return address and, for callee
        // cleanup, the stack arguments.
        context.EIP = returnAddress;
        context.GPR[static_cast<std::size_t>(Register::ESP)] += 4 + calleeCleanupBytes(binding);
        return true;
    }

    Result<const TranslatedBlock*> Dispatcher::blockAt(Address address) const
    {
        if (const TranslatedBlock* cached = m_Environment.Cache.find(address))
        {
            return cached;
        }
        auto translated = m_Environment.BlockTranslator.translate(address);
        if (!translated)
        {
            return std::unexpected(std::move(translated.error()));
        }
        if (!*translated)
        {
            return nullptr;
        }
        const std::uintptr_t hostStart = (*translated)->HostStart;
        const auto [cached, inserted] = m_Environment.Cache.insert(std::move(**translated));
        if (!inserted)
        {
            // Another thread translated the same block first.
            m_Environment.BlockTranslator.discard(hostStart);
        }
        return &cached;
    }

    StopInfo Dispatcher::stopInfo(const ThreadContext& context, StopReason reason) const
    {
        StopInfo info{};
        info.Reason = reason;
        info.Thread = m_Thread;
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
        info.Instruction = m_Environment.BlockTranslator.describe(context.EIP);
        return info;
    }
}

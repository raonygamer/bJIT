#include "execute/Dispatcher.hpp"

#include <bjit/Magnum.hpp>

#include <algorithm>
#include <span>
#include <utility>

namespace bjit
{
    namespace
    {
        // The kernel thunk table holds 0x80000000 | ordinal until kernel exports are bound,
        // so a call through it arrives here with the ordinal in the low bits.
        constexpr Address s_KernelOrdinalBase = 0x80000000;
        constexpr Address s_KernelOrdinalEnd = 0x80000200;
        constexpr std::uint32_t s_DirectionFlag = 0x400;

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
        m_Context = &context;
        m_Stop.reset();
        loop(std::nullopt);
        return std::move(*m_Stop);
    }

    Dispatcher::LoopEnd Dispatcher::loop(std::optional<Address> escapeESP)
    {
        ThreadContext& context = *m_Context;
        for (;;)
        {
            if (m_Stop)
            {
                return LoopEnd::Stopped;
            }
            // A stop request unlinks every block, so that each thread comes back here.
            if (m_Environment.StopRequested.load(std::memory_order_relaxed))
            {
                stop(StopReason::Terminated);
                return LoopEnd::Stopped;
            }
            const Address address = context.EIP;
            const std::uintptr_t exitLink = std::exchange(context.ExitLink, 0);
            if (escapeESP)
            {
                if (address == NestedReturnAddress)
                {
                    return LoopEnd::Returned;
                }
                if (context.GPR[static_cast<std::size_t>(Register::ESP)] > *escapeESP)
                {
                    return LoopEnd::Escaped;
                }
            }
            if (address == ThreadExitAddress)
            {
                stop(StopReason::ThreadExit);
                return LoopEnd::Stopped;
            }
            if (const auto binding = m_Environment.Bindings.find(address))
            {
                callHost(*binding);
                continue;
            }
            if (address >= s_KernelOrdinalBase && address < s_KernelOrdinalEnd)
            {
                stop(StopReason::KernelCall);
                return LoopEnd::Stopped;
            }

            auto block = blockAt(address);
            if (!block)
            {
                m_Stop = std::unexpected(std::move(block.error()));
                return LoopEnd::Stopped;
            }
            if (!*block)
            {
                stop(StopReason::InvalidTarget);
                return LoopEnd::Stopped;
            }
            const TranslatedBlock& next = **block;
            if (exitLink != 0)
            {
                if (m_Environment.Links.link(exitLink, next))
                {
                    m_Environment.Diagnostics.print(LogCategory::Linking, "linked the exit at host {:#x} → 0x{:08X}", exitLink, next.Entry);
                }
                else
                {
                    m_Environment.Diagnostics.print(LogCategory::Linking, "could not link the exit at host {:#x} → 0x{:08X} · it goes through the dispatcher", exitLink, next.Entry);
                }
            }
            m_Environment.Links.remember(next);
            context.Target = next.HostStart;
            // A nested call sees every indirect branch here, as its return and any unwinding
            // past the host function that made it are indirect branches.
            context.IndirectTable = escapeESP ? m_Environment.Links.missTable() : m_Environment.Links.table();
            context.IndirectMiss = m_Environment.Links.missTarget();
            context.Stop = StopReason::None;
            context.Service = ServiceRequest::None;
            m_Environment.Stubs.enter(context);
            if (context.Stop != StopReason::None)
            {
                stop(context.Stop);
                return LoopEnd::Stopped;
            }
            if (context.Service != ServiceRequest::None)
            {
                serve(context.Service);
            }
        }
    }

    void Dispatcher::callHost(const HostBinding& binding)
    {
        ThreadContext& context = *m_Context;
        CallFrame frame(std::span<std::uint32_t, 8>(context.GPR), m_Thread, binding.Convention, this);
        const Address returnAddress = frame.returnAddress();
        binding.Function(frame);
        if (m_Stop)
        {
            return;
        }
        if (m_Escaped)
        {
            // The title left the call by unwinding; it continues where it went.
            m_Escaped = false;
            return;
        }
        if (frame.exitsThread())
        {
            stop(StopReason::ThreadExit);
            return;
        }
        // Return as the called function would: pop the return address and, for callee
        // cleanup, the stack arguments.
        context.EIP = returnAddress;
        context.GPR[static_cast<std::size_t>(Register::ESP)] += 4 + calleeCleanupBytes(binding);
    }

    void Dispatcher::serve(ServiceRequest request)
    {
        ThreadContext& context = *m_Context;
        switch (request)
        {
        case ServiceRequest::ReadTimeStampCounter: {
            const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - m_Environment.TimeStampEpoch).count();
            // In whole seconds and the rest, so that the product cannot overflow.
            constexpr std::uint64_t second = 1'000'000'000;
            const auto nanoseconds = static_cast<std::uint64_t>(std::max<std::int64_t>(elapsed, 0));
            const std::uint64_t ticks = nanoseconds / second * TimeStampFrequency + nanoseconds % second * TimeStampFrequency / second;
            context.GPR[static_cast<std::size_t>(Register::EAX)] = static_cast<std::uint32_t>(ticks);
            context.GPR[static_cast<std::size_t>(Register::EDX)] = static_cast<std::uint32_t>(ticks >> 32);
            break;
        }
        case ServiceRequest::None:
            break;
        }
    }

    TitleCallResult Dispatcher::callTitle(Address function, std::span<const std::uint32_t> arguments)
    {
        ThreadContext& context = *m_Context;
        if (m_Stop)
        {
            return { TitleCallStatus::Stopped, 0, 0 };
        }
        std::uint32_t saved[8];
        std::copy(std::begin(context.GPR), std::end(context.GPR), saved);
        const Address savedEIP = context.EIP;
        const std::uint32_t savedEFLAGS = context.EFLAGS;

        const Address escapeESP = context.GPR[static_cast<std::size_t>(Register::ESP)];
        Address stackPointer = escapeESP;
        for (auto it = arguments.rbegin(); it != arguments.rend(); ++it)
        {
            stackPointer -= 4;
            store(stackPointer, *it);
        }
        stackPointer -= 4;
        store(stackPointer, NestedReturnAddress);
        context.GPR[static_cast<std::size_t>(Register::ESP)] = stackPointer;
        context.EIP = function;
        // Title functions expect the direction flag clear.
        context.EFLAGS = savedEFLAGS & ~s_DirectionFlag;

        switch (loop(escapeESP))
        {
        case LoopEnd::Returned: {
            const TitleCallResult result{ TitleCallStatus::Returned, context.GPR[static_cast<std::size_t>(Register::EAX)], context.GPR[static_cast<std::size_t>(Register::EDX)] };
            std::copy(std::begin(saved), std::end(saved), context.GPR);
            context.EIP = savedEIP;
            context.EFLAGS = savedEFLAGS;
            return result;
        }
        case LoopEnd::Escaped:
            m_Escaped = true;
            return { TitleCallStatus::Escaped, 0, 0 };
        case LoopEnd::Stopped:
            break;
        }
        return { TitleCallStatus::Stopped, 0, 0 };
    }

    Result<const TranslatedBlock*> Dispatcher::blockAt(Address address) const
    {
        if (const TranslatedBlock* cached = m_Environment.Cache.find(address))
        {
            return cached;
        }
        TranslationOptions options;
        magnum::Optimizer* optimizer = m_Environment.Optimizer;
        switch (magnum::mode())
        {
        case magnum::Mode::AtTranslation:
            options.Optimize = true;
            break;
        case magnum::Mode::InBackground:
            if (optimizer)
            {
                options.Counter = optimizer->counter();
            }
            break;
        case magnum::Mode::Off:
            break;
        }
        auto translated = m_Environment.BlockTranslator.translate(address, options);
        if (!translated)
        {
            return std::unexpected(std::move(translated.error()));
        }
        if (!*translated)
        {
            return nullptr;
        }
        const std::uintptr_t hostStart = (*translated)->HostStart;
        const auto [cached, inserted] = m_Environment.Cache.insert(std::move(**translated), m_Environment.Watches);
        if (!inserted)
        {
            // Another thread translated the same block first.
            m_Environment.BlockTranslator.discard(hostStart);
            m_Environment.Diagnostics.print(LogCategory::Translation, "dropped a duplicate translation of 0x{:08X} · another thread finished it first", address);
        }
        else if (cached.CounterSlot && optimizer)
        {
            optimizer->track(cached);
        }
        return &cached;
    }

    void Dispatcher::stop(StopReason reason)
    {
        const ThreadContext& context = *m_Context;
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
        m_Stop = std::move(info);
    }
}

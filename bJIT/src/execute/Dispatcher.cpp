#include "execute/Dispatcher.hpp"

#include <bjit/Magnum.hpp>

#include <algorithm>
#include <cstring>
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

        constexpr std::size_t s_EAX = static_cast<std::size_t>(Register::EAX);
        constexpr std::size_t s_EDX = static_cast<std::size_t>(Register::EDX);
        constexpr std::size_t s_ESP = static_cast<std::size_t>(Register::ESP);

        // What a title call made from host code changes in the context, besides the
        // registers: kept so that the code that made it, a host function or an instruction
        // hook inside translated code, goes on as it was.
        struct CallerState
        {
            explicit CallerState(const ThreadContext& context) :
                EIP(context.EIP),
                EFLAGS(context.EFLAGS),
                MXCSR(context.MXCSR),
                FPUControl(context.FPUControl),
                HostRSP(context.HostRSP),
                Target(context.Target),
                ExitLink(context.ExitLink),
                IndirectTable(context.IndirectTable),
                IndirectMiss(context.IndirectMiss),
                Stop(context.Stop),
                Service(context.Service),
                HookNext(context.HookNext),
                HookResume(context.HookResume)
            {
                std::copy(std::begin(context.GPR), std::end(context.GPR), GPR);
                std::memcpy(XMM, context.XMM, sizeof(XMM));
            }

            // HostRSP is the frame of the enter stub that a hook leaves through, also when
            // the call does not return.
            void restoreHostStack(ThreadContext& context) const noexcept
            {
                context.HostRSP = HostRSP;
            }

            // Everything but EAX and EDX, which hold the call's result.
            void restore(ThreadContext& context) const noexcept
            {
                for (std::size_t i = 0; i < std::size(GPR); i++)
                {
                    if (i != s_EAX && i != s_EDX)
                    {
                        context.GPR[i] = GPR[i];
                    }
                }
                context.EIP = EIP;
                context.EFLAGS = EFLAGS;
                context.MXCSR = MXCSR;
                context.FPUControl = FPUControl;
                context.HostRSP = HostRSP;
                context.Target = Target;
                context.ExitLink = ExitLink;
                context.IndirectTable = IndirectTable;
                context.IndirectMiss = IndirectMiss;
                context.Stop = Stop;
                context.Service = Service;
                context.HookNext = HookNext;
                context.HookResume = HookResume;
                std::memcpy(context.XMM, XMM, sizeof(XMM));
            }

            std::uint32_t GPR[8];
            Address EIP;
            std::uint32_t EFLAGS;
            std::uint32_t MXCSR;
            std::uint16_t FPUControl;
            std::uint64_t HostRSP;
            std::uint64_t Target;
            std::uint64_t ExitLink;
            std::uint64_t IndirectTable;
            std::uint64_t IndirectMiss;
            StopReason Stop;
            ServiceRequest Service;
            Address HookNext;
            std::uint64_t HookResume;
            std::uint8_t XMM[8][16];
        };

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
        context.Owner = this;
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
            const bool bypass = m_Bypass == address;
            m_Bypass.reset();
            if (const BindingChain* chain = bypass ? nullptr : m_Environment.Bindings.find(address))
            {
                callHost(*chain);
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
            // A bound address's own code is reached only through callOriginal: nothing links
            // to it, and indirect branches to the address go through the dispatcher.
            if (bypass)
            {
            }
            else if (exitLink != 0)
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
            if (!bypass)
            {
                m_Environment.Links.remember(next);
            }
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

    void Dispatcher::callHost(const BindingChain& chain)
    {
        ThreadContext& context = *m_Context;
        const auto layer = static_cast<std::uint32_t>(chain.Layers.size() - 1);
        const HostBinding& binding = *chain.Layers[layer].Binding;
        CallFrame frame(std::span<std::uint32_t, 8>(context.GPR), m_Thread, binding.Convention, this, chain.Key, &chain, layer);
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
        const CallerState caller(context);
        const std::uint32_t savedEFLAGS = context.EFLAGS;

        const Address escapeESP = context.GPR[s_ESP];
        Address stackPointer = escapeESP;
        for (auto it = arguments.rbegin(); it != arguments.rend(); ++it)
        {
            stackPointer -= 4;
            store(stackPointer, *it);
        }
        stackPointer -= 4;
        store(stackPointer, NestedReturnAddress);
        context.GPR[s_ESP] = stackPointer;
        context.EIP = function;
        // Title functions expect the direction flag clear.
        context.EFLAGS = savedEFLAGS & ~s_DirectionFlag;

        const LoopEnd end = loop(escapeESP);
        caller.restoreHostStack(context);
        switch (end)
        {
        case LoopEnd::Returned: {
            const TitleCallResult result{ TitleCallStatus::Returned, context.GPR[s_EAX], context.GPR[s_EDX] };
            caller.restore(context);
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

    TitleCallResult Dispatcher::callOriginal(CallFrame& frame)
    {
        ThreadContext& context = *m_Context;
        if (m_Stop || frame.chain() == nullptr)
        {
            return { TitleCallStatus::Stopped, 0, 0 };
        }
        const auto& chain = *static_cast<const BindingChain*>(frame.chain());
        if (frame.layer() > 0)
        {
            // The host function hooked there before this one, on the same call.
            const std::uint32_t layer = frame.layer() - 1;
            const HostBinding& binding = *chain.Layers[layer].Binding;
            CallFrame inner(std::span<std::uint32_t, 8>(context.GPR), m_Thread, binding.Convention, this, chain.Key, &chain, layer);
            binding.Function(inner);
            if (m_Stop)
            {
                return { TitleCallStatus::Stopped, 0, 0 };
            }
            if (m_Escaped)
            {
                return { TitleCallStatus::Escaped, 0, 0 };
            }
            return { TitleCallStatus::Returned, context.GPR[s_EAX], context.GPR[s_EDX] };
        }

        // The title's own code, on the caller's stack: only the return address changes, to
        // come back here, and is put back afterwards.
        const Address stackPointer = context.GPR[s_ESP];
        const Address returnAddress = load<Address>(stackPointer);
        const Address savedEIP = context.EIP;
        store(stackPointer, NestedReturnAddress);
        context.EIP = chain.Key;
        m_Bypass = chain.Key;
        switch (loop(stackPointer))
        {
        case LoopEnd::Returned:
            store(stackPointer, returnAddress);
            context.GPR[s_ESP] = stackPointer;
            context.EIP = savedEIP;
            return { TitleCallStatus::Returned, context.GPR[s_EAX], context.GPR[s_EDX] };
        case LoopEnd::Escaped:
            m_Escaped = true;
            return { TitleCallStatus::Escaped, 0, 0 };
        case LoopEnd::Stopped:
            break;
        }
        return { TitleCallStatus::Stopped, 0, 0 };
    }

    std::uint32_t Dispatcher::runHooks(ThreadContext* context)
    {
        return static_cast<Dispatcher*>(context->Owner)->runInstructionHooks();
    }

    std::uint32_t Dispatcher::runInstructionHooks()
    {
        ThreadContext& context = *m_Context;
        const Address address = context.EIP;
        const InstructionHookSet* hooks = m_Environment.InstructionHooks.find(address);
        if (!hooks || m_Stop)
        {
            // Removed since the translation was made; it is dropped already.
            return 0;
        }
        InstructionContext state(address, context.HookNext, std::span<std::uint32_t, 8>(context.GPR), context.EFLAGS, std::span<XMMRegister, 8>(reinterpret_cast<XMMRegister*>(context.XMM), 8), m_Thread, this);
        for (const InstructionHookSet::Entry& entry : hooks->Hooks)
        {
            (*entry.Hook)(state);
            if (state.ended())
            {
                // The title went elsewhere, or the thread stopped: the loop goes on from
                // there, with nothing of translated code's pending.
                m_Escaped = false;
                context.Stop = StopReason::None;
                context.Service = ServiceRequest::None;
                context.ExitLink = 0;
                return 1;
            }
        }
        if (const std::optional<Address> target = state.continuation())
        {
            context.EIP = *target;
            context.Stop = StopReason::None;
            context.Service = ServiceRequest::None;
            context.ExitLink = 0;
            return 1;
        }
        return 0;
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

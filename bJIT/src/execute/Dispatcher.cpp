#include "execute/Dispatcher.hpp"

#include "execute/DirectComparison.hpp"

#include <bjit/Magnum.hpp>

#include <algorithm>
#include <csetjmp>
#include <cstring>
#include <format>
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

        // The dispatcher running on this host thread: see Dispatcher::active.
        thread_local Dispatcher* s_Active = nullptr;

        class ActiveDispatcher
        {
        public:
            explicit ActiveDispatcher(Dispatcher& dispatcher) noexcept :
                m_Outer(std::exchange(s_Active, &dispatcher))
            {
            }

            ~ActiveDispatcher()
            {
                s_Active = m_Outer;
            }

            ActiveDispatcher(const ActiveDispatcher&) = delete;
            ActiveDispatcher& operator=(const ActiveDispatcher&) = delete;

        private:
            Dispatcher* m_Outer;
        };

        constexpr std::size_t s_EAX = static_cast<std::size_t>(Register::EAX);
        constexpr std::size_t s_EDX = static_cast<std::size_t>(Register::EDX);
        constexpr std::size_t ESP = static_cast<std::size_t>(Register::ESP);

        // What a nested loop changes in the context besides the guest's state: kept so that
        // the stub that ran the host code making the call, inside translated code, goes on
        // as it was. HostRSP is the frame of the enter stub that the stub leaves through,
        // also when the call does not return; ReturnStack, where its return frames are.
        struct HostState
        {
            explicit HostState(const ThreadContext& context) :
                HostRSP(context.HostRSP),
                ReturnStack(context.ReturnStack),
                StackLimit(context.StackLimit),
                Target(context.Target),
                ExitLink(context.ExitLink),
                IndirectTable(context.IndirectTable),
                IndirectMiss(context.IndirectMiss),
                Stop(context.Stop),
                Service(context.Service),
                HookNext(context.HookNext),
                HookResume(context.HookResume)
            {
            }

            void restore(ThreadContext& context) const noexcept
            {
                context.HostRSP = HostRSP;
                context.ReturnStack = ReturnStack;
                context.StackLimit = StackLimit;
                context.Target = Target;
                context.ExitLink = ExitLink;
                context.IndirectTable = IndirectTable;
                context.IndirectMiss = IndirectMiss;
                context.Stop = Stop;
                context.Service = Service;
                context.HookNext = HookNext;
                context.HookResume = HookResume;
            }

            std::uint64_t HostRSP;
            std::uint64_t ReturnStack;
            std::uint64_t StackLimit;
            std::uint64_t Target;
            std::uint64_t ExitLink;
            std::uint64_t IndirectTable;
            std::uint64_t IndirectMiss;
            StopReason Stop;
            ServiceRequest Service;
            Address HookNext;
            std::uint64_t HookResume;
        };

        // The guest's state at a host call to guest code, which the call gives back but for
        // EAX and EDX, which hold its result.
        struct GuestState
        {
            explicit GuestState(const ThreadContext& context) :
                EIP(context.EIP),
                EFLAGS(context.EFLAGS),
                MXCSR(context.MXCSR),
                FPUControl(context.FPUControl)
            {
                std::copy(std::begin(context.GPR), std::end(context.GPR), GPR);
                std::memcpy(XMM, context.XMM, sizeof(XMM));
            }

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
                std::memcpy(context.XMM, XMM, sizeof(XMM));
            }

            std::uint32_t GPR[8];
            Address EIP;
            std::uint32_t EFLAGS;
            std::uint32_t MXCSR;
            std::uint16_t FPUControl;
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
        {
            const ActiveDispatcher active(*this);
            loop(std::nullopt);
        }
        return std::move(*m_Stop);
    }

    Dispatcher* Dispatcher::active() noexcept
    {
        return s_Active;
    }

    GuestCallResult Dispatcher::call(Address function, std::span<const std::uint32_t> stack, std::span<const RegisterValue> registers)
    {
        ThreadContext& context = *m_Context;
        const std::uint32_t eax = context.GPR[s_EAX];
        const std::uint32_t edx = context.GPR[s_EDX];
        // The call without registers gives back the rest as it finds it, so the register
        // arguments are set over a copy of the thread's registers taken first.
        std::uint32_t kept[8];
        std::copy(std::begin(context.GPR), std::end(context.GPR), kept);
        for (const RegisterValue& value : registers)
        {
            if (value.Register != Register::ESP)
            {
                context.GPR[static_cast<std::size_t>(value.Register)] = value.Value;
            }
        }
        const GuestCallResult result = call(function, stack);
        if (result.Status == GuestCallStatus::Returned)
        {
            std::copy(std::begin(kept), std::end(kept), context.GPR);
            context.GPR[s_EAX] = eax;
            context.GPR[s_EDX] = edx;
        }
        return result;
    }

    GuestCallResult Dispatcher::callAttached(ThreadContext& context, Address function, std::span<const std::uint32_t> stack, std::span<const RegisterValue> registers)
    {
        m_Context = &context;
        context.Owner = this;
        m_Stop.reset();
        m_Escaped = false;
        const ActiveDispatcher active(*this);
        const GuestCallResult result = call(function, stack, registers);
        m_Escaped = false;
        return result;
    }

    Dispatcher::LoopEnd Dispatcher::loop(std::optional<Address> escapeESP)
    {
        ThreadContext& context = *m_Context;

        struct Nesting
        {
            std::optional<Address>& Current;
            std::optional<Address> Outer;

            ~Nesting()
            {
                Current = Outer;
            }
        } nesting{ m_EscapeESP, std::exchange(m_EscapeESP, escapeESP) };

        // Every way out of the loop leaves the guest's x87 stack where the host call it is
        // nested in keeps it, or else in the context.
        struct Returning
        {
            Dispatcher& Owner;
            HostX87* Outer;

            ~Returning()
            {
                Owner.m_HostX87 = Outer;
                Owner.returnStack(Outer);
            }
        } returning{ *this, std::exchange(m_HostX87, nullptr) };

        resumeStack(returning.Outer);

        // Interpreted or lowered, a fault in guest memory that the interpreter or one of its
        // handlers took comes back here, from any block this loop runs; a nested loop's own
        // come back to it. Lowered code has stored the instruction's address in EIP.
        const bool interpreted = m_Environment.Mode == ExecutionMode::Interpreted;
        const bool lowered = m_Environment.Mode == ExecutionMode::Lowered;
        FaultRecovery recovery;
        const FaultRecovery::Scope recovering(recovery);
        if (interpreted || lowered)
        {
            if (setjmp(recovery.Point) != 0)
            {
                if (interpreted)
                {
                    context.EIP = m_Interpreter.source();
                }
                context.Fault = recovery.Kind;
                context.FaultAddress = recovery.FaultAddress;
                // A handler that lowered code called faulted. Handlers leave the x87 alone,
                // and the fault handler comes back here past the signal's return, which put
                // back the x87 as the handler had it: the guest's stack is where
                // FloatStackHome says.
                stop(StopReason::Fault);
                return LoopEnd::Stopped;
            }
        }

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
            if (m_Coherence)
            {
                homeStack();
                m_Coherence->verify(context, address);
            }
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
            if (address >= s_KernelOrdinalBase && address < s_KernelOrdinalEnd && !m_Environment.Bindings.contains(address))
            {
                stop(StopReason::KernelCall);
                return LoopEnd::Stopped;
            }
            if (interpreted)
            {
                if (!interpret(address, bypass, recovery))
                {
                    return LoopEnd::Stopped;
                }
                continue;
            }

            auto block = blockAt(address, bypass);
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
            // to it, and indirect branches to the address reach the call.
            if (bypass)
            {
            }
            // Checked, each block comes back here until it has been checked enough.
            else if (exitLink != 0 && (!m_Coherence || m_Coherence->linkable(address, next)))
            {
                // Once an exit, and not on the loop's path back.
                homeStack();
                const bool linked = m_Environment.Links.link(exitLink, next);
                if (linked)
                {
                    m_Environment.Diagnostics.print(LogCategory::Linking, "exit {:#x} → 0x{:08X}", exitLink, next.Entry);
                }
                else
                {
                    m_Environment.Diagnostics.print(LogCategory::Linking, "exit {:#x} → 0x{:08X} unlinked, via dispatcher", exitLink, next.Entry);
                }
                m_Environment.BlockTranslator.dumpLink(exitLink, next, linked);
            }
            if (!bypass && (!m_Coherence || m_Coherence->linkable(address, next)))
            {
                m_Environment.Links.remember(next);
            }
            // Host code runs where something is bound at the block or hooked in it.
            if (m_Coherence)
            {
                const bool hooked = std::ranges::any_of(next.Instructions, [&](const auto& instruction)
                {
                    return m_Environment.InstructionHooks.contains(instruction.second);
                });
                m_Coherence->prepare(context, address, next, !bypass && !m_Environment.Bindings.contains(address) && !hooked);
            }
            context.Target = next.HostStart;
            context.IndirectTable = m_Coherence ? m_Coherence->indirectTable() : m_Environment.Links.table();
            context.IndirectMiss = m_Environment.Links.missTarget();
            context.ExitStub = reinterpret_cast<std::uintptr_t>(m_Environment.Stubs.exitAddress());
            context.HookStub = reinterpret_cast<std::uintptr_t>(m_Environment.Stubs.hookAddress());
            context.CallStub = reinterpret_cast<std::uintptr_t>(m_Environment.Stubs.callAddress());
            context.Stop = StopReason::None;
            context.Service = ServiceRequest::None;
            if (!keptResidentStack())
            {
                return LoopEnd::Stopped;
            }
            recovery.Armed = lowered;
            m_Environment.Stubs.enter(context);
            recovery.Armed = false;
            noteResidentStack();
            if (context.Stop != StopReason::None)
            {
                stop(context.Stop);
                return LoopEnd::Stopped;
            }
            if (context.Service != ServiceRequest::None)
            {
                homeStack();
                serve(context.Service);
            }
        }
    }

    std::uint32_t Dispatcher::callHost(ThreadContext* context)
    {
        const FaultRecovery::Suspension suspended;
        return static_cast<Dispatcher*>(context->Owner)->callBound();
    }

    std::uint32_t Dispatcher::callBound()
    {
        const BindingChain* chain = m_Environment.Bindings.find(m_Context->EIP);
        if (chain && chain->Hooked)
        {
            return callHooked();
        }
        return callChain(chain);
    }

    std::uint32_t Dispatcher::callHooked()
    {
        // Marked, its chain looked up again, so that hooks removed meanwhile are not found.
        // Host bindings, which stay, run unmarked.
        const HookActivity::Scope marked(m_Hooks);
        return callChain(m_Environment.Bindings.find(m_Context->EIP));
    }

    std::uint32_t Dispatcher::callChain(const BindingChain* chain)
    {
        ThreadContext& context = *m_Context;
        // Unbound since the call was translated, which is dropped already: the loop
        // translates the address again.
        if (!chain || m_Stop || escaped() || m_Environment.StopRequested.load(std::memory_order_relaxed))
        {
            return leave();
        }
        // Kept from the guest's x87 stack as the layer that does most with the x87 needs:
        // callOriginal may run any of them.
        X87Use use = X87Use::Leaves;
        for (const BindingChain::Layer& layer : chain->Layers)
        {
            use = std::max(use, layer.Binding->Traits.X87);
        }
        HostX87 x87;
        if (!openHost(x87, use))
        {
            return leave();
        }
        const auto layer = static_cast<std::uint32_t>(chain->Layers.size() - 1);
        const HostBinding& binding = *chain->Layers[layer].Binding;
        CallFrame frame(std::span<std::uint32_t, 8>(context.GPR), m_Thread, binding.Convention, this, chain->Key, chain, layer);
        const Address returnAddress = frame.returnAddress();
        binding.Function(frame);
        if (!closeHost(x87))
        {
            return leave();
        }
        if (m_Stop)
        {
            return leave();
        }
        if (m_Escaped)
        {
            // The guest left the call by unwinding; it continues where it went.
            m_Escaped = false;
            return leave();
        }
        if (frame.exitsThread())
        {
            stop(StopReason::ThreadExit);
            return leave();
        }
        // Return as the called function would: pop the return address and, for callee
        // cleanup, the stack arguments.
        context.EIP = returnAddress;
        context.GPR[ESP] += 4 + calleeCleanupBytes(binding);
        return 0;
    }

    bool Dispatcher::escaped() const noexcept
    {
        return m_EscapeESP && m_Context->GPR[ESP] > *m_EscapeESP;
    }

    std::uint32_t Dispatcher::leave() noexcept
    {
        ThreadContext& context = *m_Context;
        context.Stop = StopReason::None;
        context.Service = ServiceRequest::None;
        context.ExitLink = 0;
        return 1;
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

    GuestCallResult Dispatcher::call(Address function, std::span<const std::uint32_t> arguments)
    {
        ThreadContext& context = *m_Context;
        if (m_Stop)
        {
            return { GuestCallStatus::Stopped, 0, 0 };
        }
        const HostState host(context);
        const GuestState guest(context);
        const std::uint32_t savedEFLAGS = context.EFLAGS;

        const Address escapeESP = context.GPR[ESP];
        Address stackPointer = escapeESP;
        for (auto it = arguments.rbegin(); it != arguments.rend(); ++it)
        {
            stackPointer -= 4;
            store(stackPointer, *it);
        }
        stackPointer -= 4;
        store(stackPointer, NestedReturnAddress);
        context.GPR[ESP] = stackPointer;
        context.EIP = function;
        // Guest functions expect the direction flag clear.
        context.EFLAGS = savedEFLAGS & ~s_DirectionFlag;

        const LoopEnd end = loop(escapeESP);
        host.restore(context);
        switch (end)
        {
        case LoopEnd::Returned: {
            const GuestCallResult result{ GuestCallStatus::Returned, context.GPR[s_EAX], context.GPR[s_EDX] };
            guest.restore(context);
            return result;
        }
        case LoopEnd::Escaped:
            m_Escaped = true;
            return { GuestCallStatus::Escaped, 0, 0 };
        case LoopEnd::Stopped:
            break;
        }
        return { GuestCallStatus::Stopped, 0, 0 };
    }

    GuestCallResult Dispatcher::callOriginal(CallFrame& frame)
    {
        ThreadContext& context = *m_Context;
        if (m_Stop || frame.chain() == nullptr)
        {
            return { GuestCallStatus::Stopped, 0, 0 };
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
                return { GuestCallStatus::Stopped, 0, 0 };
            }
            if (m_Escaped)
            {
                return { GuestCallStatus::Escaped, 0, 0 };
            }
            return { GuestCallStatus::Returned, context.GPR[s_EAX], context.GPR[s_EDX] };
        }

        // The guest's own code, on the caller's stack: only the return address changes, to
        // come back here, and is put back afterwards.
        const Address stackPointer = context.GPR[ESP];
        const Address returnAddress = load<Address>(stackPointer);
        const Address savedEIP = context.EIP;
        const HostState host(context);
        store(stackPointer, NestedReturnAddress);
        context.EIP = chain.Key;
        m_Bypass = chain.Key;
        const LoopEnd end = loop(stackPointer);
        host.restore(context);
        switch (end)
        {
        case LoopEnd::Returned:
            store(stackPointer, returnAddress);
            context.GPR[ESP] = stackPointer;
            context.EIP = savedEIP;
            return { GuestCallStatus::Returned, context.GPR[s_EAX], context.GPR[s_EDX] };
        case LoopEnd::Escaped:
            m_Escaped = true;
            return { GuestCallStatus::Escaped, 0, 0 };
        case LoopEnd::Stopped:
            break;
        }
        return { GuestCallStatus::Stopped, 0, 0 };
    }

    std::uint32_t Dispatcher::runHooks(ThreadContext* context)
    {
        const FaultRecovery::Suspension suspended;
        return static_cast<Dispatcher*>(context->Owner)->runInstructionHooks();
    }

    std::uint32_t Dispatcher::runInstructionHooks()
    {
        ThreadContext& context = *m_Context;
        const Address address = context.EIP;
        HookActivity::Scope marked(m_Hooks);
        const InstructionHookSet* hooks = m_Environment.InstructionHooks.find(address);
        if (m_Stop || escaped())
        {
            // The loop sees why, and the hooks run when the instruction is reached again.
            return leave();
        }
        if (!hooks)
        {
            // Removed since the translation was made; it is dropped already.
            return 0;
        }
        HostX87 x87;
        if (!openHost(x87, hooks->X87))
        {
            return leave();
        }
        InstructionContext state(address, context.HookNext, std::span<std::uint32_t, 8>(context.GPR), context.EFLAGS, std::span<XMMRegister, 8>(reinterpret_cast<XMMRegister*>(context.XMM), 8), m_Thread, this);
        bool ended = false;
        for (const InstructionHookSet::Entry& entry : hooks->Hooks)
        {
            (*entry.Hook)(state);
            if (state.ended())
            {
                ended = true;
                break;
            }
        }
        if (!closeHost(x87))
        {
            return leave();
        }
        if (ended)
        {
            // The guest went elsewhere, or the thread stopped: the loop goes on from there.
            m_Escaped = false;
            return leave();
        }
        if (const std::optional<Address> target = state.continuation())
        {
            context.EIP = *target;
            return leave();
        }
        return 0;
    }

    Result<const TranslatedBlock*> Dispatcher::blockAt(Address address, bool bypass)
    {
        if (const TranslatedBlock* cached = bypass ? m_Environment.Cache.findBypass(address) : m_Environment.Cache.find(address))
        {
            return cached;
        }
        homeStack();
        TranslationOptions options;
        options.Bypass = bypass;
        magnum::Optimizer* optimizer = m_Environment.Optimizer;
        const bool lowered = m_Environment.Mode == ExecutionMode::Lowered;
        // Magnum's rewrites of translations are the direct translator's: a lowered block
        // has Magnum's passes over its bIL, always.
        switch (lowered ? magnum::Mode::Off : magnum::mode())
        {
        case magnum::Mode::AtTranslation:
            options.Optimize = true;
            break;
        case magnum::Mode::InBackground:
            // The optimizer translates blocks again as plain ones.
            if (optimizer && !bypass && !m_Environment.Bindings.contains(address))
            {
                options.Counter = optimizer->counter();
            }
            break;
        case magnum::Mode::Off:
            break;
        }
        auto translated = lowered ? m_Environment.BlockTranslator.lower(address, bypass) : m_Environment.BlockTranslator.translate(address, options);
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
            m_Environment.Diagnostics.print(LogCategory::Translation, "duplicate 0x{:08X} discarded: translated by another thread", address);
        }
        else if (cached.CounterSlot && optimizer)
        {
            optimizer->track(cached);
        }
        if (inserted && lowered && m_Environment.Comparison == BlockComparison::Direct)
        {
            compareWithDirect(m_Environment, cached);
        }
        return &cached;
    }

    bool Dispatcher::interpret(Address address, bool bypass, FaultRecovery& recovery)
    {
        ThreadContext& context = *m_Context;
        // What is bound runs from here, as from the call stub; it returns to the loop at the
        // EIP it leaves.
        if (!bypass && m_Environment.Bindings.contains(address))
        {
            static_cast<void>(callBound());
            return !m_Stop;
        }
        auto found = liftedBlockAt(address, bypass);
        if (!found)
        {
            m_Stop = std::unexpected(std::move(found.error()));
            return false;
        }
        if (!*found)
        {
            stop(StopReason::InvalidTarget);
            return false;
        }
        const InterpretedBlock& block = *(*found)->Interpreted;
        // A hooked instruction starts its block, so that its hooks run before it.
        if (m_Environment.InstructionHooks.contains(address))
        {
            context.HookNext = block.FirstNext;
            if (runInstructionHooks() != 0)
            {
                return !m_Stop;
            }
        }
        context.Service = ServiceRequest::None;
        recovery.Armed = true;
        const bil::BlockExit exit = m_Interpreter.run(block.Code, &context);
        recovery.Armed = false;
        if (exit.Kind == bil::ExitKind::Stop)
        {
            context.EIP = exit.Source;
            context.Fault = exit.Fault;
            context.FaultAddress = 0;
            stop(exit.Reason);
            return false;
        }
        context.EIP = exit.Target;
        if (context.Service != ServiceRequest::None)
        {
            serve(std::exchange(context.Service, ServiceRequest::None));
        }
        return true;
    }

    Result<const TranslatedBlock*> Dispatcher::liftedBlockAt(Address address, bool bypass) const
    {
        if (const TranslatedBlock* cached = bypass ? m_Environment.Cache.findBypass(address) : m_Environment.Cache.find(address))
        {
            return cached;
        }
        auto lifted = m_Environment.BlockTranslator.lift(address, bypass);
        if (!lifted)
        {
            return std::unexpected(std::move(lifted.error()));
        }
        if (!*lifted)
        {
            return nullptr;
        }
        // Another thread's, where it lifted the same block first.
        return &m_Environment.Cache.insert(std::move(**lifted), m_Environment.Watches).first;
    }

    bool Dispatcher::openHost(HostX87& frame, X87Use use)
    {
        ThreadContext& context = *m_Context;
        frame.Use = use;
        frame.Outer = std::exchange(m_HostX87, &frame);
        switch (use)
        {
        case X87Use::Leaves:
            noteResidentStack();
            break;
        case X87Use::Arbitrary:
            if (stackInHost())
            {
                frame.Aside = m_Environment.Stubs.setAsideStack(frame.Guest);
                if (frame.Aside && context.FloatStackHome == StackHome::Host)
                {
                    context.FloatStackHome = StackHome::Aside;
                }
            }
            break;
        case X87Use::Guest:
            // The direct translators' code keeps the guest's x87 state in the host's alone,
            // its condition codes among it, which the context has no copy of.
            if (m_Environment.Mode == ExecutionMode::Translated)
            {
                m_HostX87 = frame.Outer;
                m_Stop = fail(ErrorCode::Unsupported, std::format("host code at 0x{:08X} reads the guest's x87 state, which directly translated code has in the host's alone", context.EIP));
                return false;
            }
            homeStack();
            break;
        }
        return true;
    }

    bool Dispatcher::closeHost(HostX87& frame)
    {
        ThreadContext& context = *m_Context;
        m_HostX87 = frame.Outer;
        switch (frame.Use)
        {
        case X87Use::Leaves:
            return keptResidentStack();
        case X87Use::Arbitrary:
            // Unless a stop stored it into the context meanwhile, which the stubs load it
            // from.
            if (frame.Aside)
            {
                m_Environment.Stubs.restoreStack(frame.Guest);
                frame.Aside = false;
                if (context.FloatStackHome == StackHome::Aside)
                {
                    context.FloatStackHome = StackHome::Host;
                }
            }
            return true;
        case X87Use::Guest:
            // The stubs load it from the context.
            return true;
        }
        return true;
    }

    void Dispatcher::resumeStack(HostX87* outer)
    {
        ThreadContext& context = *m_Context;
        if (outer == nullptr || outer->Use != X87Use::Arbitrary)
        {
            // Where it leaves the x87 alone, the stack is in the host's still; where it reads
            // the stack in the context, the stubs load it from there.
            return;
        }
        outer->Nested = m_Environment.Stubs.setAsideStack(outer->Host);
        if (outer->Aside)
        {
            m_Environment.Stubs.restoreStack(outer->Guest);
            outer->Aside = false;
            if (context.FloatStackHome == StackHome::Aside)
            {
                context.FloatStackHome = StackHome::Host;
            }
        }
    }

    void Dispatcher::returnStack(HostX87* outer)
    {
        ThreadContext& context = *m_Context;
        if (outer == nullptr || outer->Use == X87Use::Guest)
        {
            homeStack();
            return;
        }
        if (outer->Use == X87Use::Leaves)
        {
            return;
        }
        if (stackInHost())
        {
            outer->Aside = m_Environment.Stubs.setAsideStack(outer->Guest);
            if (outer->Aside && context.FloatStackHome == StackHome::Host)
            {
                context.FloatStackHome = StackHome::Aside;
            }
        }
        if (outer->Nested)
        {
            m_Environment.Stubs.restoreStack(outer->Host);
            outer->Nested = false;
        }
    }

    bool Dispatcher::stackInHost() const noexcept
    {
        if (m_Context->FloatStackHome == StackHome::Host)
        {
            return true;
        }
        const bool aside = m_HostX87 != nullptr && m_HostX87->Aside;
        return m_Environment.Mode == ExecutionMode::Translated && !aside;
    }

    void Dispatcher::homeStack()
    {
        ThreadContext& context = *m_Context;
        // Set aside by the host call running, at one of its calls, where its own x87 is
        // empty: back in the host's, and stored from there.
        if (context.FloatStackHome == StackHome::Aside && m_HostX87 != nullptr && m_HostX87->Aside)
        {
            m_Environment.Stubs.restoreStack(m_HostX87->Guest);
            m_HostX87->Aside = false;
            context.FloatStackHome = StackHome::Host;
            m_Environment.Stubs.homeStack(context);
            return;
        }
        if (context.FloatStackHome != StackHome::Host)
        {
            return;
        }
        if (keptResidentStack())
        {
            m_Environment.Stubs.homeStack(context);
        }
    }

    void Dispatcher::noteResidentStack()
    {
#ifndef NDEBUG
        if (stackInHost())
        {
            ExecutionStubTable::StackImage image;
            if (m_Environment.Stubs.snapshotStack(image))
            {
                m_ResidentStack = image;
            }
        }
#endif
    }

    bool Dispatcher::keptResidentStack()
    {
#ifndef NDEBUG
        // The control, status and tag words and the registers. Not the last instruction's
        // pointers (bytes 12 to 27: FIP, FCS, FOP, FDP, FDS): an operating system may
        // change them across a context switch, as Linux does on AMD, which loads a
        // dummy value before restoring the x87 so that FXSAVE leaks nothing.
        constexpr std::size_t PointersBegin = 12;
        constexpr std::size_t PointersEnd = 28;
        const std::optional<ExecutionStubTable::StackImage> noted = std::exchange(m_ResidentStack, std::nullopt);
        ExecutionStubTable::StackImage image;
        const auto same = [&]
        {
            return std::equal(image.begin(), image.begin() + PointersBegin, noted->begin()) && std::equal(image.begin() + PointersEnd, image.end(), noted->begin() + PointersEnd);
        };
        if (!noted || !stackInHost() || !m_Environment.Stubs.snapshotStack(image) || same())
        {
            return true;
        }
        // Stored anyway, so that the host's stack is empty again.
        m_Environment.Stubs.homeStack(*m_Context);
        m_Stop = fail(ErrorCode::InvalidArgument, std::format("x87 changed outside translated code with the guest's stack resident in it, before 0x{:08X}", m_Context->EIP));
        return false;
#else
        return true;
#endif
    }

    void Dispatcher::stop(StopReason reason)
    {
        homeStack();
        if (m_Stop && !*m_Stop)
        {
            // The stack's check failed.
            return;
        }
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

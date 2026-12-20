#include "execute/Dispatcher.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#if !defined(__aarch64__)
#include <immintrin.h>
#endif
#include <span>
#include <utility>

namespace bjit::execute
{
    namespace
    {
        /// The first address that stands for a kernel ordinal.
        ///
        /// The kernel thunk table holds 0x80000000 | ordinal until kernel exports are bound, so a
        /// call through it arrives here with the ordinal in the low bits.
        constexpr guest::Address KernelOrdinalBase = 0x80000000;
        /// The end of the addresses that stand for a kernel ordinal, exclusive.
        constexpr guest::Address KernelOrdinalEnd = 0x80000200;
        /// EFLAGS' direction flag, DF.
        constexpr std::uint32_t DirectionFlag = 0x400;

        /// The dispatcher running on this host thread: see Dispatcher::GetActive.
        thread_local Dispatcher* Active = nullptr;

        /// Makes a dispatcher the active one on this host thread for its lifetime, and restores
        /// the one that was active before when it ends, so that runs can nest.
        class ActiveDispatcher
        {
        public:
            /// Makes @p dispatcher the active one.
            ///
            /// @param dispatcher The dispatcher that runs.
            explicit ActiveDispatcher(Dispatcher& dispatcher) noexcept :
                outer(std::exchange(Active, &dispatcher))
            {
            }

            /// Makes the dispatcher active before this one the active one again.
            ~ActiveDispatcher()
            {
                Active = outer;
            }

            ActiveDispatcher(const ActiveDispatcher&) = delete;
            ActiveDispatcher& operator=(const ActiveDispatcher&) = delete;

        private:
            Dispatcher* outer; ///< The dispatcher that was active before, or null.
        };

        /// EAX's index in the context's GPR.
        constexpr std::size_t EAX = static_cast<std::size_t>(guest::Register::EAX);
        /// EDX's index in the context's GPR.
        constexpr std::size_t EDX = static_cast<std::size_t>(guest::Register::EDX);
        /// ESP's index in the context's GPR.
        constexpr std::size_t ESP = static_cast<std::size_t>(guest::Register::ESP);

        /// What a nested loop changes in the context besides the guest's state.
        ///
        /// It is kept so that the stub that ran the host code making the call, inside translated
        /// code, goes on as it was. HostRSP is the frame of the enter stub that the stub leaves
        /// through, also when the call does not return; ReturnStack, where its return frames are.
        struct HostState
        {
            /// Copies the state from a context.
            ///
            /// @param context The context to copy from.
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

            /// Puts the state back into a context.
            ///
            /// @param context The context to restore.
            void Restore(ThreadContext& context) const noexcept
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

            std::uint64_t HostRSP;       ///< The enter stub's frame.
            std::uint64_t ReturnStack;   ///< Translated code's RSP while host code runs.
            std::uint64_t StackLimit;    ///< How far the return frames may grow.
            std::uint64_t Target;        ///< The translated code the enter stub jumps to.
            std::uint64_t ExitLink;      ///< The linkable jump the last exit left through.
            std::uint64_t IndirectTable; ///< The indirect branch table.
            std::uint64_t IndirectMiss;  ///< Where a target not in the indirect branch table goes.
            guest::StopReason Stop;      ///< Why the loop stopped.
            ServiceRequest Service;      ///< The service translated code asked for.
            guest::Address HookNext;     ///< The instruction after a hooked one.
            std::uint64_t HookResume;    ///< Where translated code goes on once the hooks return.
        };

        /// The guest's state at a host call to guest code, which the call gives back but for EAX
        /// and EDX, which hold its result.
        struct GuestState
        {
            /// Copies the state from a context.
            ///
            /// @param context The context to copy from.
            explicit GuestState(const ThreadContext& context) :
                EIP(context.EIP),
                EFLAGS(context.EFLAGS),
                MXCSR(context.MXCSR),
                FPUControl(context.FPUControl)
            {
                std::copy(std::begin(context.GPR), std::end(context.GPR), GPR);
                std::memcpy(XMM, context.XMM, sizeof(XMM));
            }

            /// Puts the state back into a context, but for EAX and EDX.
            ///
            /// @param context The context to restore.
            void Restore(ThreadContext& context) const noexcept
            {
                for (std::size_t i = 0; i < std::size(GPR); i++)
                {
                    if (i != EAX && i != EDX)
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

            std::uint32_t GPR[8];     ///< The general purpose registers.
            guest::Address EIP;       ///< The instruction pointer.
            std::uint32_t EFLAGS;     ///< The flags.
            std::uint32_t MXCSR;      ///< The SSE control and status register.
            std::uint16_t FPUControl; ///< The x87 control word.
            std::uint8_t XMM[8][16];  ///< The XMM registers.
        };

        /// How many argument bytes a function pops from the stack on return, by its calling
        /// convention: all of them for stdcall, all but the two in ECX and EDX for fastcall, and
        /// none for cdecl.
        ///
        /// @param binding The host function's binding, with its convention and argument count.
        /// @return The bytes, at 4 per argument.
        std::uint32_t GetCalleeCleanupBytes(const HostBinding& binding)
        {
            switch (binding.Convention)
            {
            case guest::CallingConvention::Stdcall:
                return binding.ArgumentCount * 4;
            case guest::CallingConvention::Fastcall:
                return binding.ArgumentCount > 2 ? (binding.ArgumentCount - 2) * 4 : 0;
            case guest::CallingConvention::Cdecl:
                return 0;
            }
            return 0;
        }
    }

    Result<guest::StopInfo> Dispatcher::Run(ThreadContext& context)
    {
        runningContext = &context;
        context.Owner = this;
        context.DebugProbes = probes;
        stop.reset();
        {
            const ActiveDispatcher active(*this);
            Loop(nullptr);
        }
        return std::move(*stop);
    }

    Dispatcher* Dispatcher::GetActive() noexcept
    {
        return Active;
    }

    guest::CallResult Dispatcher::Call(guest::Address function, std::span<const std::uint32_t> stack, std::span<const guest::RegisterValue> registers)
    {
        ThreadContext& context = *runningContext;
        const std::uint32_t eax = context.GPR[EAX];
        const std::uint32_t edx = context.GPR[EDX];
        // The call without registers gives back the rest as it finds it, so the register
        // arguments are set over a copy of the thread's registers taken first.
        std::uint32_t kept[8];
        std::copy(std::begin(context.GPR), std::end(context.GPR), kept);
        for (const guest::RegisterValue& value : registers)
        {
            if (value.Register != guest::Register::ESP)
            {
                context.GPR[static_cast<std::size_t>(value.Register)] = value.Value;
            }
        }
        const guest::CallResult result = Call(function, stack);
        if (result.Status == guest::CallStatus::Returned)
        {
            std::copy(std::begin(kept), std::end(kept), context.GPR);
            context.GPR[EAX] = eax;
            context.GPR[EDX] = edx;
        }
        return result;
    }

    guest::CallResult Dispatcher::CallAttached(ThreadContext& context, guest::Address function, std::span<const std::uint32_t> stack, std::span<const guest::RegisterValue> registers)
    {
        runningContext = &context;
        context.Owner = this;
        context.DebugProbes = probes;
        stop.reset();
        escaped = false;
        const ActiveDispatcher active(*this);
        const guest::CallResult result = Call(function, stack, registers);
        escaped = false;
        return result;
    }

    Dispatcher::LoopEnd Dispatcher::Loop(const guest::Address* escapeESP)
    {
        ThreadContext& context = *runningContext;

        struct Nesting
        {
            std::atomic<guest::Address>* Binding;
            guest::Address Saved;
            const guest::Address*& Current;
            const guest::Address* Outer;

            ~Nesting()
            {
                if (Binding)
                {
                    Binding->store(Saved, std::memory_order_relaxed);
                }
                Current = Outer;
            }
        } nesting{ probes ? &currentBinding : nullptr, probes ? currentBinding.load(std::memory_order_relaxed) : 0, innermostEscapeESP, std::exchange(innermostEscapeESP, escapeESP) };

        if (probes)
        {
            currentBinding.store(0, std::memory_order_relaxed);
        }

        for (;;)
        {
            if (stop)
            {
                return LoopEnd::Stopped;
            }
            // A stop request unlinks every block, so that each thread comes back here.
            if (sharedEnvironment.StopRequested.load(std::memory_order_relaxed))
            {
                Stop(guest::StopReason::Terminated);
                return LoopEnd::Stopped;
            }
            const guest::Address address = context.EIP;
            const std::uintptr_t exitLink = std::exchange(context.ExitLink, 0);
            if (escapeESP)
            {
                if (address == NestedReturnAddress)
                {
                    return LoopEnd::Returned;
                }
                if (context.GPR[static_cast<std::size_t>(guest::Register::ESP)] > *escapeESP)
                {
                    return LoopEnd::Escaped;
                }
            }
            if (address == guest::ThreadExitAddress)
            {
                Stop(guest::StopReason::ThreadExit);
                return LoopEnd::Stopped;
            }
            const bool bypass = bypassAddress == address;
            bypassAddress.reset();
            if (address >= KernelOrdinalBase && address < KernelOrdinalEnd && !sharedEnvironment.Bindings.Contains(address))
            {
                Stop(guest::StopReason::KernelCall);
                return LoopEnd::Stopped;
            }

            auto block = GetBlockAt(address, bypass);
            if (!block)
            {
                stop = std::unexpected(std::move(block.error()));
                return LoopEnd::Stopped;
            }
            if (!*block)
            {
                Stop(guest::StopReason::InvalidTarget);
                return LoopEnd::Stopped;
            }
            const translate::Block& next = **block;
            // A bound address's own code is reached only through callOriginal: nothing links
            // to it, and indirect branches to the address reach the call.
            if (bypass)
            {
            }
            else if (exitLink != 0)
            {
                const bool linked = sharedEnvironment.Links.Link(exitLink, next);
                if (linked)
                {
                    sharedEnvironment.Diagnostics.Print(LogCategory::Linking, "Link exit {:#x} → 0x{:08X}", exitLink, next.Entry);
                }
                else
                {
                    sharedEnvironment.Diagnostics.Print(LogCategory::Linking, "Link exit {:#x} → 0x{:08X} unlinked, via dispatcher", exitLink, next.Entry);
                }
                sharedEnvironment.BlockTranslator.DumpLink(exitLink, next, linked);
            }
            if (!bypass)
            {
                sharedEnvironment.Links.Remember(next);
            }
            context.Target = next.HostStart;
            context.IndirectTable = sharedEnvironment.Links.GetTable();
            context.IndirectMiss = sharedEnvironment.Links.GetMissTarget();
            context.Stop = guest::StopReason::None;
            context.Service = ServiceRequest::None;
            sharedEnvironment.Stubs.Enter(context);
            if (context.Stop != guest::StopReason::None)
            {
                Stop(context.Stop);
                return LoopEnd::Stopped;
            }
            if (context.Service != ServiceRequest::None)
            {
                Serve(context.Service);
            }
        }
    }

    std::uint32_t Dispatcher::CallHost(ThreadContext* context)
    {
        return static_cast<Dispatcher*>(context->Owner)->CallBound();
    }

    std::uint32_t Dispatcher::CallBound()
    {
        const BindingChain* chain = sharedEnvironment.Bindings.Find(runningContext->EIP);
        if (chain && chain->Hooked)
        {
            return CallHooked();
        }
        return CallChain(chain);
    }

    std::uint32_t Dispatcher::CallHooked()
    {
        // Marked, its chain looked up again, so that hooks removed meanwhile are not found.
        // Host bindings, which stay, run unmarked.
        const hook::Activity::Scope marked(hookMark);
        return CallChain(sharedEnvironment.Bindings.Find(runningContext->EIP));
    }

    std::uint32_t Dispatcher::CallChain(const BindingChain* chain)
    {
        ThreadContext& context = *runningContext;
        // Unbound since the call was translated, which is dropped already: the loop
        // translates the address again.
        if (!chain || stop || HasEscaped() || sharedEnvironment.StopRequested.load(std::memory_order_relaxed))
        {
            return Leave();
        }
        const auto layer = static_cast<std::uint32_t>(chain->Layers.size() - 1);
        const HostBinding& binding = *chain->Layers[layer].Binding;
        guest::CallFrame frame(std::span<std::uint32_t, 8>(context.GPR), threadID, binding.Convention, this, chain->Key, chain, layer);
        if (probes)
        {
            currentBinding.store(chain->Key, std::memory_order_relaxed);
        }
        binding.Function(frame);
        if (probes)
        {
            currentBinding.store(0, std::memory_order_relaxed);
        }
        if (stop)
        {
            return Leave();
        }
        if (escaped)
        {
            // The guest left the call by unwinding; it continues where it went.
            escaped = false;
            return Leave();
        }
        if (frame.IsExitingThread())
        {
            Stop(guest::StopReason::ThreadExit);
            return Leave();
        }
        // RET takes the address from the stack the callee leaves. A binding that
        // follows a translated prologue first unwinds that prologue's frame.
        context.EIP = frame.GetReturnAddress();
        context.GPR[ESP] += 4 + GetCalleeCleanupBytes(binding);
        return 0;
    }

    bool Dispatcher::HasEscaped() const noexcept
    {
        return innermostEscapeESP && runningContext->GPR[ESP] > *innermostEscapeESP;
    }

    std::uint32_t Dispatcher::Leave() noexcept
    {
        ThreadContext& context = *runningContext;
        context.Stop = guest::StopReason::None;
        context.Service = ServiceRequest::None;
        context.ExitLink = 0;
        return 1;
    }

    void Dispatcher::Serve(ServiceRequest request)
    {
        ThreadContext& context = *runningContext;
        switch (request)
        {
        case ServiceRequest::ReadTimeStampCounter: {
            const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - sharedEnvironment.TimeStampEpoch).count();
            // In whole seconds and the rest, so that the product cannot overflow.
            constexpr std::uint64_t Second = 1'000'000'000;
            const auto nanoseconds = static_cast<std::uint64_t>(std::max<std::int64_t>(elapsed, 0));
            const std::uint64_t ticks = nanoseconds / Second * guest::TimeStampFrequency + nanoseconds % Second * guest::TimeStampFrequency / Second;
            context.GPR[static_cast<std::size_t>(guest::Register::EAX)] = static_cast<std::uint32_t>(ticks);
            context.GPR[static_cast<std::size_t>(guest::Register::EDX)] = static_cast<std::uint32_t>(ticks >> 32);
            break;
        }
        case ServiceRequest::None:
            break;
        }
    }

    guest::CallResult Dispatcher::Call(guest::Address function, std::span<const std::uint32_t> arguments)
    {
        ThreadContext& context = *runningContext;
        if (stop)
        {
            return { guest::CallStatus::Stopped, 0, 0 };
        }
        const HostState host(context);
        const GuestState guest(context);
        const std::uint32_t savedEFLAGS = context.EFLAGS;

        const guest::Address escapeESP = context.GPR[ESP];
        guest::Address stackPointer = escapeESP;
        for (auto it = arguments.rbegin(); it != arguments.rend(); ++it)
        {
            stackPointer -= 4;
            guest::Store(stackPointer, *it);
        }
        stackPointer -= 4;
        guest::Store(stackPointer, NestedReturnAddress);
        context.GPR[ESP] = stackPointer;
        context.EIP = function;
        // Guest functions expect the direction flag clear.
        context.EFLAGS = savedEFLAGS & ~DirectionFlag;

        const LoopEnd end = Loop(&escapeESP);
        host.Restore(context);
        switch (end)
        {
        case LoopEnd::Returned: {
            const guest::CallResult result{ guest::CallStatus::Returned, context.GPR[EAX], context.GPR[EDX] };
            guest.Restore(context);
            return result;
        }
        case LoopEnd::Escaped:
            escaped = true;
            return { guest::CallStatus::Escaped, 0, 0 };
        case LoopEnd::Stopped:
            break;
        }
        return { guest::CallStatus::Stopped, 0, 0 };
    }

    guest::CallResult Dispatcher::CallOriginal(guest::CallFrame& frame)
    {
        ThreadContext& context = *runningContext;
        if (stop || frame.GetChain() == nullptr)
        {
            return { guest::CallStatus::Stopped, 0, 0 };
        }
        const auto& chain = *static_cast<const BindingChain*>(frame.GetChain());
        if (frame.GetLayer() > 0)
        {
            // The host function hooked there before this one, on the same call.
            const std::uint32_t layer = frame.GetLayer() - 1;
            const HostBinding& binding = *chain.Layers[layer].Binding;
            guest::CallFrame inner(std::span<std::uint32_t, 8>(context.GPR), threadID, binding.Convention, this, chain.Key, &chain, layer);
            binding.Function(inner);
            if (stop)
            {
                return { guest::CallStatus::Stopped, 0, 0 };
            }
            if (escaped)
            {
                return { guest::CallStatus::Escaped, 0, 0 };
            }
            return { guest::CallStatus::Returned, context.GPR[EAX], context.GPR[EDX] };
        }

        // The guest's own code, on the caller's stack: only the return address changes, to
        // come back here, and is put back afterwards.
        const guest::Address stackPointer = context.GPR[ESP];
        const guest::Address returnAddress = guest::Load<guest::Address>(stackPointer);
        const guest::Address savedEIP = context.EIP;
        const HostState host(context);
        guest::Store(stackPointer, NestedReturnAddress);
        context.EIP = chain.Key;
        bypassAddress = chain.Key;
        const LoopEnd end = Loop(&stackPointer);
        host.Restore(context);
        switch (end)
        {
        case LoopEnd::Returned:
            guest::Store(stackPointer, returnAddress);
            context.GPR[ESP] = stackPointer;
            context.EIP = savedEIP;
            return { guest::CallStatus::Returned, context.GPR[EAX], context.GPR[EDX] };
        case LoopEnd::Escaped:
            escaped = true;
            return { guest::CallStatus::Escaped, 0, 0 };
        case LoopEnd::Stopped:
            break;
        }
        return { guest::CallStatus::Stopped, 0, 0 };
    }

    std::uint32_t Dispatcher::RunHooks(ThreadContext* context)
    {
        return static_cast<Dispatcher*>(context->Owner)->RunInstructionHooks();
    }

    std::uint32_t Dispatcher::RunInstructionHooks()
    {
        ThreadContext& context = *runningContext;
        if (sharedEnvironment.Debug && !sharedEnvironment.Debug->Check(threadID, context))
        {
            return Leave();
        }
        const guest::Address address = context.EIP;
        hook::Activity::Scope marked(hookMark);
        const translate::InstructionHookSet* hooks = sharedEnvironment.InstructionHooks.Find(address);
        if (stop || HasEscaped())
        {
            // The loop sees why, and the hooks run when the instruction is reached again.
            return Leave();
        }
        if (!hooks)
        {
            // Removed since the translation was made; it is dropped already.
            return 0;
        }
        if (sharedEnvironment.Diagnostics.IsEnabled(LogCategory::Hooks))
        {
            ReportFloatingState(address);
        }
        hook::InstructionContext state(address, context.HookNext, std::span<std::uint32_t, 8>(context.GPR), context.EFLAGS, std::span<guest::XMMRegister, 8>(reinterpret_cast<guest::XMMRegister*>(context.XMM), 8), threadID, this, context.FPUControl);
        for (const translate::InstructionHookSet::Entry& entry : hooks->Hooks)
        {
            (*entry.Hook)(state);
            if (state.HasEnded())
            {
                // The guest went elsewhere, or the thread stopped: the loop goes on from
                // there.
                escaped = false;
                return Leave();
            }
        }
        if (const std::optional<guest::Address> target = state.GetContinuation())
        {
            context.EIP = *target;
            return Leave();
        }
        return 0;
    }

    void Dispatcher::ReportFloatingState(guest::Address address)
    {
#if defined(__aarch64__)
        // Host functions cannot disturb an x87 register file here.
        static_cast<void>(address);
#else
        // Nothing between the hook stub and here uses the x87, so it is as the guest left it.
        alignas(16) std::array<std::uint8_t, 512> area{};
        _fxsave64(area.data());
        const std::uint8_t used = area[4];
        if (used == 0 || !floatingStateReported.insert(address).second)
        {
            return;
        }
        std::uint16_t status = 0;
        std::memcpy(&status, area.data() + 2, sizeof(status));
        const std::uint32_t top = (status >> 11) & 7;
        // MMX's instructions tag every register as holding a value and set TOP to 0.
        const bool mmx = used == 0xFF && top == 0;
        sharedEnvironment.Diagnostics.Print(LogCategory::Hooks, "Hook 0x{:08X}: the x87 in use, registers {:08b} hold values, TOP {}{}", address, used, top, mmx ? ", as MMX leaves it" : "");
#endif
    }

    Result<const translate::Block*> Dispatcher::GetBlockAt(guest::Address address, bool bypass) const
    {
        TranslationWorkers* workers = sharedEnvironment.Workers;
        const translate::Block* cached = bypass ? sharedEnvironment.Cache.FindBypass(address) : sharedEnvironment.Cache.Find(address);
        if (!cached)
        {
            Result<const translate::Block*> translated = workers && !bypass ? workers->GetBlockAt(address) : TranslateBlock(sharedEnvironment, address, bypass);
            if (!translated || !*translated)
            {
                return translated;
            }
            cached = *translated;
        }
        if (workers && !bypass)
        {
            workers->Reached(*cached);
        }
        return cached;
    }

    void Dispatcher::Stop(guest::StopReason reason)
    {
        const ThreadContext& context = *runningContext;
        guest::StopInfo info{};
        info.Reason = reason;
        info.Thread = threadID;
        info.Registers = context.GetRegisters();
        info.Fault = context.Fault;
        info.FaultAddress = context.FaultAddress;
        if (reason == guest::StopReason::KernelCall)
        {
            info.KernelOrdinal = context.EIP - KernelOrdinalBase;
        }
        info.Instruction = sharedEnvironment.BlockTranslator.Describe(context.EIP);
        stop = std::move(info);
    }
}

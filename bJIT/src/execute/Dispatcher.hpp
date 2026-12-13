#pragma once

#include "execute/BindingTable.hpp"
#include "execute/StubTable.hpp"
#include "execute/ThreadContext.hpp"
#include "execute/TranslationWorkers.hpp"
#include "hook/Activity.hpp"
#include "support/Log.hpp"
#include "translate/BlockLinker.hpp"
#include "translate/CodeCache.hpp"
#include "translate/InstructionHookTable.hpp"
#include "translate/Translator.hpp"
#include "translate/WatchTable.hpp"

#include <bjit/guest/Debugger.hpp>
#include <bjit/guest/Execution.hpp>
#include <bjit/guest/HostCall.hpp>

#include <atomic>
#include <chrono>
#include <optional>
#include <unordered_set>

namespace bjit::execute
{
    /// What a dispatcher runs guest code with. Shared by all guest threads.
    struct Environment
    {
        const translate::Translator& BlockTranslator;            ///< Translates blocks the cache lacks.
        translate::CodeCache& Cache;                             ///< The translated blocks.
        translate::BlockLinker& Links;                           ///< Links exits and indirect branches to blocks.
        const StubTable& Stubs;                                  ///< Enters translated code.
        const BindingTable& Bindings;                            ///< The host functions bound at guest addresses.
        const translate::WatchTable& Watches;                    ///< The watched instructions, for the cache.
        const translate::InstructionHookTable& InstructionHooks; ///< The hooks on instructions.
        const Log& Diagnostics;                                  ///< Where linking and translation are logged.
        const std::atomic<bool>& StopRequested;                  ///< Set once a stop is requested.
        hook::Activity& Hooks;                                   ///< Which threads run hooks.
        TranslationWorkers* Workers;                             ///< Translate blocks ahead of the guest, where there are any.
        std::chrono::steady_clock::time_point TimeStampEpoch;    ///< When the guest's time-stamp counter was zero, for all its threads.
        guest::Debugger* Debug = nullptr;                        ///< Receives stops from instrumented translations.
    };

    /// Runs one guest thread: finds or translates the block at its EIP and enters it, and
    /// repeats until the thread stops. Host functions bound to guest addresses and hooks on
    /// instructions run from translated code, through StubTable's call and hook stubs, and
    /// may call guest code in turn, which runs a nested loop on the same thread.
    ///
    /// Translated code comes back only when it reaches something not linked yet: each time
    /// it does, the dispatcher links the exit it took to the block it found and remembers
    /// that block for indirect branches, so that the next pass stays in translated code.
    /// A nested call normally returns through the sentinel directly to its dispatcher.
    ///
    /// The guest escapes a nested call when it unwinds its stack above the call's frame. That
    /// is seen when it next leaves translated code, for the dispatcher or host code: until
    /// then it runs as it would, on its own stack.
    class Dispatcher final : public guest::Caller
    {
    public:
        /// Makes the dispatcher of a guest thread.
        ///
        /// @param environment What it runs guest code with, which must outlive it.
        /// @param thread The guest thread's ID.
        Dispatcher(const Environment& environment, guest::ThreadID thread) :
            sharedEnvironment(environment),
            threadID(thread),
            hookMark(environment.Hooks)
        {
            if (environment.Debug)
            {
                probes = environment.Debug->Attach(thread, currentBinding);
            }
        }

        /// Retires the probe table once translated code has stopped using it.
        ~Dispatcher()
        {
            if (sharedEnvironment.Debug)
            {
                sharedEnvironment.Debug->Detach(threadID);
            }
        }

        /// Runs the thread until it stops, with the dispatcher active on the calling host
        /// thread.
        ///
        /// @param context The thread's state, which the dispatcher owns while it runs.
        /// @return How the thread stopped, or the error that stopped it, such as a block
        ///         that failed to translate.
        Result<guest::StopInfo> Run(ThreadContext& context);

        /// @return The dispatcher running on the calling host thread, in the guest thread's
        ///         host functions and hooks, or in a call on an attached thread; else null.
        static Dispatcher* GetActive() noexcept;

        /// @return The thread's mark while it runs hooks.
        const hook::Activity::Thread& GetHooks() const noexcept
        {
            return hookMark;
        }

        /// Calls a guest function from host code on this dispatcher's thread, with stack and
        /// register arguments, and gives the thread's registers back as they were, EAX and
        /// EDX among them, where it returns.
        ///
        /// @param function The guest function's address.
        /// @param stack Its stack arguments, first argument first.
        /// @param registers Its register arguments; one for ESP is ignored.
        /// @return How the call ended, and EAX and EDX where it returned.
        guest::CallResult Call(guest::Address function, std::span<const std::uint32_t> stack, std::span<const guest::RegisterValue> registers);

        /// Runs a call on an attached thread, whose context is not running guest code: as
        /// Call, with the dispatcher active for the call's host functions and hooks. An
        /// abnormal stop is in GetStopInfo afterwards.
        ///
        /// @param context The attached thread's state.
        /// @param function The guest function's address.
        /// @param stack Its stack arguments, first argument first.
        /// @param registers Its register arguments; one for ESP is ignored.
        /// @return How the call ended, and EAX and EDX where it returned.
        guest::CallResult CallAttached(ThreadContext& context, guest::Address function, std::span<const std::uint32_t> stack, std::span<const guest::RegisterValue> registers);

        /// @return How the thread stopped in the last call, where it did.
        const std::optional<Result<guest::StopInfo>>& GetStopInfo() const noexcept
        {
            return stop;
        }

        /// Calls a guest function in a nested loop, from a host function or hook on this
        /// thread. The direction flag is cleared for it, and the guest's state but EAX and
        /// EDX given back once it returns.
        ///
        /// @param function The guest function's address.
        /// @param arguments Its stack arguments, first argument first.
        /// @return How the call ended, and EAX and EDX where it returned. Stopped where the
        ///         thread has stopped already.
        guest::CallResult Call(guest::Address function, std::span<const std::uint32_t> arguments) override;

        /// Runs the layer below the frame's: the hook before it, or the guest's own code at
        /// the bound address in a nested loop, on the caller's stack, with only the return
        /// address changed while it runs.
        ///
        /// @param frame The frame of the host function, which bJIT made.
        /// @return How the call ended, and EAX and EDX where it returned. Stopped where the
        ///         thread has stopped already or the frame has no chain.
        guest::CallResult CallOriginal(guest::CallFrame& frame) override;

        /// StubTable's hook runner: runs the hooks of the instruction at the context's EIP on
        /// the dispatcher that owns the context.
        ///
        /// @param context The thread's state.
        /// @return 0 to go on in translated code at HookResume, 1 to leave it for the loop.
        static std::uint32_t RunHooks(ThreadContext* context);

        /// StubTable's call runner: calls what is bound at the context's EIP and returns as
        /// the guest function would.
        ///
        /// @param context The thread's state.
        /// @return 0 to go on in translated code at the EIP it returned to, 1 to leave it for
        ///         the loop.
        static std::uint32_t CallHost(ThreadContext* context);

    private:
        /// How a loop ended.
        enum class LoopEnd
        {
            Stopped,  ///< The thread stopped.
            Returned, ///< The guest returned to NestedReturnAddress.
            Escaped   ///< The guest unwound its stack above the nested call.
        };

        /// Runs until the thread stops, or, nested, until the guest returns to
        /// NestedReturnAddress or unwinds its stack above @p escapeESP.
        ///
        /// @param escapeESP The guest's ESP above the nested call's frame, or null for the
        ///        outermost loop.
        /// @return How the loop ended.
        LoopEnd Loop(const guest::Address* escapeESP);

        /// Runs the hooks at EIP.
        ///
        /// @return 0 to go on in translated code at HookResume, 1 to leave it for the loop.
        std::uint32_t RunInstructionHooks();

        /// Logs, under LogCategory::Hooks, the guest's x87 as the instruction hook at
        /// @p address finds it, where it is in use: registers that hold values, or MMX's
        /// state. Once per address on this thread.
        ///
        /// @param address The hooked instruction's address.
        void ReportFloatingState(guest::Address address);

        /// Calls the chain bound at EIP.
        ///
        /// @return 0 to go on in translated code at the EIP it returned to, 1 to leave it for
        ///         the loop.
        std::uint32_t CallBound();

        /// CallBound's for a chain with hooks, which runs with the thread marked.
        ///
        /// @return As for CallBound.
        std::uint32_t CallHooked();

        /// Calls the top layer of a chain, and returns as the guest function would.
        ///
        /// @param chain The chain, null where nothing is bound.
        /// @return As for CallBound.
        std::uint32_t CallChain(const BindingChain* chain);

        /// @return Whether the guest has unwound its stack past the innermost nested call.
        bool HasEscaped() const noexcept;

        /// Clears what translated code left pending, for the loop to go on at EIP.
        ///
        /// @return 1, to leave translated code for the loop.
        std::uint32_t Leave() noexcept;

        /// Does work translated code left to the dispatcher.
        ///
        /// @param request The work.
        void Serve(ServiceRequest request);

        /// Finds the block at an address in the cache, or translates and caches it.
        ///
        /// @param address The block's guest address.
        /// @param bypass Whether to take the guest's own code at a bound address, for
        ///        CallOriginal.
        /// @return The block, null where the address is not loaded guest code, or the error
        ///         of the translation.
        Result<const translate::Block*> GetBlockAt(guest::Address address, bool bypass) const;

        /// Records how the thread stopped, with its registers and the instruction at EIP.
        ///
        /// @param reason Why it stopped.
        void Stop(guest::StopReason reason);

        const Environment& sharedEnvironment;        ///< What the thread runs with.
        guest::ThreadID threadID;                    ///< The thread's ID.
        ThreadContext* runningContext = nullptr;     ///< The thread's state, while it runs.
        std::optional<Result<guest::StopInfo>> stop; ///< How the thread ended, once it has.
        /// Set by a nested loop that the guest escaped, for the host call it escaped from.
        bool escaped = false;
        std::atomic<guest::Address> currentBinding = 0;    ///< Host target visible during a debugged call.
        const std::atomic<std::uint8_t>* probes = nullptr; ///< This thread's probe table in debugger mode.
        hook::Activity::Thread hookMark;                   ///< See GetHooks.
        /// The hooks' addresses this thread logged the x87 in use at, see ReportFloatingState.
        std::unordered_set<guest::Address> floatingStateReported;
        /// The bound address the loop's next pass runs the guest's code at, for CallOriginal.
        std::optional<guest::Address> bypassAddress;
        const guest::Address* innermostEscapeESP = nullptr; ///< Points into the active caller's frame until its loop returns.
    };
}

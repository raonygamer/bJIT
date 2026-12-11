#pragma once

#include "bil/Interpreter.hpp"
#include "execute/BindingTable.hpp"
#include "execute/CoherenceCheck.hpp"
#include "execute/ExecutionStubTable.hpp"
#include "execute/FaultHandler.hpp"
#include "execute/ThreadContext.hpp"
#include "hook/HookActivity.hpp"
#include "magnum/Optimizer.hpp"
#include "support/Log.hpp"
#include "translate/BlockLinker.hpp"
#include "translate/CodeCache.hpp"
#include "translate/InstructionHookTable.hpp"
#include "translate/Translator.hpp"
#include "translate/WatchTable.hpp"

#include <bjit/Execution.hpp>
#include <bjit/HostCall.hpp>

#include <atomic>
#include <chrono>
#include <optional>

namespace bjit
{
    // Guest calls from host functions return here. bJIT reserves 0xFFFFFFF0 and up.
    constexpr Address NestedReturnAddress = 0xFFFFFFF4;

    // What a dispatcher runs guest code with. Shared by all guest threads.
    struct ExecutionEnvironment
    {
        const Translator& BlockTranslator;
        CodeCache& Cache;
        BlockLinker& Links;
        const ExecutionStubTable& Stubs;
        const BindingTable& Bindings;
        const WatchTable& Watches;
        const InstructionHookTable& InstructionHooks;
        const Log& Diagnostics;
        const std::atomic<bool>& StopRequested;
        // Which threads run hooks.
        HookActivity& Hooks;
        // Magnum's optimizer, where blocks are optimized in the background.
        magnum::Optimizer* Optimizer;
        // When the guest's time-stamp counter was zero, for all its threads.
        std::chrono::steady_clock::time_point TimeStampEpoch;
        // Whether blocks are translated or interpreted.
        ExecutionMode Mode;
        // What blocks are checked against, if anything.
        CoherenceReference Coherence;
        // Where blocks that differ from it are captured, if anywhere.
        std::filesystem::path CoherenceCapture;
        // What blocks are compared with as they are translated, if anything.
        BlockComparison Comparison;
        // Whether host code runs with the guest's x87 state left where it is: see
        // setUnsafeX87.
        bool UnsafeX87 = false;
    };

    // Runs one guest thread: finds or translates the block at its EIP and enters it, and
    // repeats until the thread stops. Interpreted, it finds or lifts the block and
    // interprets it, and calls what is bound and runs hooks itself, before the block. Host functions bound to guest addresses and hooks on
    // instructions run from translated code, through ExecutionStubTable's call and hook stubs,
    // and may call guest code in turn, which runs a nested loop on the same thread.
    //
    // Translated code comes back only when it reaches something not linked yet: each time
    // it does, the dispatcher links the exit it took to the block it found and remembers
    // that block for indirect branches, so that the next pass stays in translated code.
    // Nested loops link and look up as the outermost does; the guest's return from a
    // nested call misses, as nothing is at NestedReturnAddress.
    //
    // Lowered code keeps the top entries of the guest's x87 stack in the host's within it,
    // and links its exits to blocks keyed by how many: where an exit is not linked yet, it
    // stores them into the context, and leaves their count in ExitDepth, for the exit to
    // be linked to the block of that depth. The dispatcher enters blocks of none.
    //
    // The guest escapes a nested call when it unwinds its stack above the call's frame. That
    // is seen when it next leaves translated code, for the dispatcher or host code: until
    // then it runs as it would, on its own stack.
    class Dispatcher final : public GuestCaller
    {
    public:
        Dispatcher(const ExecutionEnvironment& environment, ThreadID thread) :
            m_Environment(environment),
            m_Thread(thread),
            m_Hooks(environment.Hooks)
        {
            if (environment.Coherence == CoherenceReference::Interpreted)
            {
                m_Coherence.emplace(environment);
            }
        }

        Result<StopInfo> run(ThreadContext& context);

        // The dispatcher running on the calling host thread, in the guest thread's host
        // functions and hooks, or in a call on an attached thread; else null.
        static Dispatcher* active() noexcept;

        // The thread's mark while it runs hooks.
        const HookActivity::Thread& hooks() const noexcept
        {
            return m_Hooks;
        }

        // Calls function with the stack and register arguments from host code on this
        // dispatcher's thread, and gives the thread's registers back as they were, EAX and
        // EDX among them.
        GuestCallResult call(Address function, std::span<const std::uint32_t> stack, std::span<const RegisterValue> registers);

        // Runs a call on an attached thread, whose context is not running guest code: as
        // call, with the dispatcher active for the call's host functions and hooks. An
        // abnormal stop is in stopInfo afterwards.
        GuestCallResult callAttached(ThreadContext& context, Address function, std::span<const std::uint32_t> stack, std::span<const RegisterValue> registers);

        // How the thread stopped in the last call, where it did.
        const std::optional<Result<StopInfo>>& stopInfo() const noexcept
        {
            return m_Stop;
        }

        GuestCallResult call(Address function, std::span<const std::uint32_t> arguments) override;
        GuestCallResult callOriginal(CallFrame& frame) override;

        // ExecutionStubTable's hook runner: runs the hooks of the instruction at the context's EIP
        // on the dispatcher that owns the context.
        static std::uint32_t runHooks(ThreadContext* context);
        // ExecutionStubTable's call runner: calls what is bound at the context's EIP and returns
        // as the guest function would.
        static std::uint32_t callHost(ThreadContext* context);

    private:
        enum class LoopEnd
        {
            Stopped,
            Returned,
            Escaped
        };

        // Runs until the thread stops, or, nested with escapeESP, until the guest returns to
        // NestedReturnAddress or unwinds its stack above escapeESP.
        LoopEnd loop(std::optional<Address> escapeESP);
        // Runs the hooks at EIP; returns 0 to go on in translated code at HookResume, 1 to
        // leave it for the loop.
        std::uint32_t runInstructionHooks();
        // Calls the chain bound at EIP; returns 0 to go on in translated code at the EIP it
        // returned to, 1 to leave it for the loop.
        std::uint32_t callBound();
        // callBound's for a chain with hooks, which runs with the thread marked.
        std::uint32_t callHooked();
        // Calls the top layer of chain, null where nothing is bound.
        std::uint32_t callChain(const BindingChain* chain);
        // Whether the guest has unwound its stack past the innermost nested call.
        bool escaped() const noexcept;
        // Clears what translated code left pending, for the loop to go on at EIP.
        std::uint32_t leave() noexcept;
        void serve(ServiceRequest request);

        // The direct translators' code keeps the guest's x87 state in the host's throughout,
        // its condition codes among it, which the context has no copy of: host code, which
        // may use the x87, runs with it set aside raw, in Guest, and put back after. A loop
        // nested in the call brings it back into the host's for the guest's code, with the
        // host code's own state aside meanwhile, in Host, raw both ways. Lowered code leaves
        // none of the guest's stack in the host's where host code runs, and the interpreter
        // never has any there: nothing is set aside for them.
        struct HostX87
        {
            // The host call that was running before, which only a loop nested in it can be.
            HostX87* Outer = nullptr;
            // Whether the guest's state is in Guest.
            bool Aside = false;
            // Whether a nested loop has the host code's own state in Host.
            bool Nested = false;
            ExecutionStubTable::StackImage Guest;
            ExecutionStubTable::StackImage Host;
        };

        // Opens frame for host code, and closes it once that returned.
        void openHost(HostX87& frame);
        void closeHost(HostX87& frame);
        // For a loop nested in the host call outer: the guest's state back in the host's
        // where outer set it aside, the host code's own aside meanwhile; and the other way
        // once the loop ends.
        void resumeStack(HostX87* outer);
        void returnStack(HostX87* outer);
        // The block at address entered with depth of the guest's stack entries in the
        // host's, see TranslatedBlock::StackDepth, translated where there is none yet.
        Result<const TranslatedBlock*> blockAt(Address address, bool bypass, std::uint8_t depth = 0);
        // Interpreted: runs what is bound at address, its hooks and its block, with recovery
        // armed around the block. Returns whether the thread goes on.
        bool interpret(Address address, bool bypass, FaultRecovery& recovery);
        Result<const TranslatedBlock*> liftedBlockAt(Address address, bool bypass) const;
        void stop(StopReason reason);

        const ExecutionEnvironment& m_Environment;
        ThreadID m_Thread;
        ThreadContext* m_Context = nullptr;
        // How the thread ended, once it has.
        std::optional<Result<StopInfo>> m_Stop;
        // Set by a nested loop that the guest escaped, for the host call it escaped from.
        bool m_Escaped = false;
        HookActivity::Thread m_Hooks;
        // The bound address the loop's next pass runs the guest's code at, for callOriginal.
        std::optional<Address> m_Bypass;
        // The innermost nested loop's escapeESP.
        std::optional<Address> m_EscapeESP;
        // The innermost host call running, which a loop nested in it gives the guest's x87
        // state back to as it found it: null in the outermost loop, and in a loop nested in
        // no host call.
        HostX87* m_HostX87 = nullptr;
        bil::Interpreter m_Interpreter;
        // Where blocks are checked against a reference.
        std::optional<CoherenceCheck> m_Coherence;
    };
}

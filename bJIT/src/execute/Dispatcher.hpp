#pragma once

#include "execute/BindingTable.hpp"
#include "execute/ExecutionStubs.hpp"
#include "execute/ThreadContext.hpp"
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
    // Title calls from host functions return here. bJIT reserves 0xFFFFFFF0 and up.
    constexpr Address NestedReturnAddress = 0xFFFFFFF4;

    // What a dispatcher runs title code with. Shared by all title threads.
    struct ExecutionEnvironment
    {
        const Translator& BlockTranslator;
        CodeCache& Cache;
        BlockLinker& Links;
        const ExecutionStubs& Stubs;
        const BindingTable& Bindings;
        const WatchTable& Watches;
        const InstructionHookTable& InstructionHooks;
        const Log& Diagnostics;
        const std::atomic<bool>& StopRequested;
        // Magnum's optimizer, where blocks are optimized in the background.
        magnum::Optimizer* Optimizer;
        // When the title's time-stamp counter was zero, for all its threads.
        std::chrono::steady_clock::time_point TimeStampEpoch;
    };

    // Runs one title thread: calls the host function bound at its EIP, or finds or translates
    // the block there and enters it, and repeats until the thread stops. Host functions can
    // call title code in turn, which runs a nested loop on the same thread.
    //
    // Translated code comes back only when it reaches something not linked yet: each time
    // it does, the dispatcher links the exit it took to the block it found and remembers
    // that block for indirect branches, so that the next pass stays in translated code.
    class Dispatcher final : public TitleCaller
    {
    public:
        Dispatcher(const ExecutionEnvironment& environment, ThreadID thread) :
            m_Environment(environment),
            m_Thread(thread)
        {
        }

        Result<StopInfo> run(ThreadContext& context);

        TitleCallResult callTitle(Address function, std::span<const std::uint32_t> arguments) override;
        TitleCallResult callOriginal(CallFrame& frame) override;

        // ExecutionStubs' hook runner: runs the hooks of the instruction at the context's EIP
        // on the dispatcher that owns the context.
        static std::uint32_t runHooks(ThreadContext* context);

    private:
        enum class LoopEnd
        {
            Stopped,
            Returned,
            Escaped
        };

        // Runs until the thread stops, or, nested with escapeESP, until the title returns to
        // NestedReturnAddress or unwinds its stack above escapeESP.
        LoopEnd loop(std::optional<Address> escapeESP);
        void callHost(const BindingChain& chain);
        // Runs the hooks at EIP; returns 0 to go on in translated code at HookResume, 1 to
        // leave it for the loop.
        std::uint32_t runInstructionHooks();
        void serve(ServiceRequest request);
        Result<const TranslatedBlock*> blockAt(Address address) const;
        void stop(StopReason reason);

        const ExecutionEnvironment& m_Environment;
        ThreadID m_Thread;
        ThreadContext* m_Context = nullptr;
        // How the thread ended, once it has.
        std::optional<Result<StopInfo>> m_Stop;
        // Set by a nested loop that the title escaped, for the host call it escaped from.
        bool m_Escaped = false;
        // The bound address the loop's next pass runs the title's code at, for callOriginal.
        std::optional<Address> m_Bypass;
    };
}

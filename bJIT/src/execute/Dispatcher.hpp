#pragma once

#include "execute/ExecutionStubs.hpp"
#include "execute/HostBindings.hpp"
#include "execute/ThreadContext.hpp"
#include "translate/CodeCache.hpp"
#include "translate/Translator.hpp"

#include <bjit/Execution.hpp>

#include <atomic>

namespace bjit
{
    // What a dispatcher runs title code with. Shared by all title threads.
    struct ExecutionEnvironment
    {
        const Translator& BlockTranslator;
        CodeCache& Cache;
        const ExecutionStubs& Stubs;
        const HostBindings& Bindings;
        const std::atomic<bool>& StopRequested;
    };

    // Runs one title thread: calls the host function bound at its EIP, or finds or translates
    // the block there and enters it, and repeats until the thread stops.
    class Dispatcher
    {
    public:
        Dispatcher(const ExecutionEnvironment& environment, ThreadID thread) :
            m_Environment(environment),
            m_Thread(thread)
        {
        }

        Result<StopInfo> run(ThreadContext& context);

    private:
        // Returns false when the call ended the thread.
        bool callHost(ThreadContext& context, const HostBinding& binding) const;
        Result<const TranslatedBlock*> blockAt(Address address) const;
        StopInfo stopInfo(const ThreadContext& context, StopReason reason) const;

        const ExecutionEnvironment& m_Environment;
        ThreadID m_Thread;
    };
}

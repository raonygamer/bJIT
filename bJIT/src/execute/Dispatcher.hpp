#pragma once

#include "execute/ExecutionStubs.hpp"
#include "execute/ThreadContext.hpp"
#include "translate/CodeCache.hpp"
#include "translate/Translator.hpp"

#include <bjit/Execution.hpp>

namespace bjit
{
    // Runs a title thread: finds or translates the block at its EIP, enters it, and repeats
    // until the thread stops.
    class Dispatcher
    {
    public:
        Dispatcher(Translator& translator, CodeCache& cache, const ExecutionStubs& stubs) :
            m_Translator(translator),
            m_Cache(cache),
            m_Stubs(stubs)
        {
        }

        Result<StopInfo> run(ThreadContext& context);

    private:
        StopInfo stopInfo(const ThreadContext& context, StopReason reason) const;

        Translator& m_Translator;
        CodeCache& m_Cache;
        const ExecutionStubs& m_Stubs;
    };
}

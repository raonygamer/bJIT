#pragma once

#include "magnum/EntryCounts.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <optional>
#include <stop_token>
#include <thread>
#include <vector>

namespace bjit
{
    class BlockLinker;
    class CodeCache;
    class InstructionWatches;
    class Log;
    class Translator;
    struct TranslatedBlock;
}

namespace bjit::magnum
{
    // Optimizes hot blocks on a thread of its own, for Mode::InBackground.
    //
    // Blocks are first translated as they are, counting their entries (see EntryCounts).
    // Every ScanInterval the optimizer reads the counters, queues the blocks entered
    // HotEntries times or more, and translates each again with Magnum's rewrites and
    // without a counter. The new block takes the old one's place in the cache, and the
    // old one's incoming links and indirect branch entry are forgotten, so that threads
    // reach the new one at their next dispatch. Threads still in the old block finish
    // there: its code stays. A block invalidated or replaced meanwhile is not optimized.
    //
    // Destroying the optimizer stops its thread; title threads must have stopped first,
    // as they tell it of the blocks they translate.
    class Optimizer
    {
    public:
        static constexpr std::chrono::milliseconds ScanInterval{ 10 };
        static constexpr std::uint32_t HotEntries = 4096;
        // How often a scan also drops the blocks threads no longer find.
        static constexpr std::uint32_t PruneScans = 100;

        Optimizer(const Translator& translator, CodeCache& cache, BlockLinker& links, const InstructionWatches& watches, const Log& log, const std::atomic<bool>& stopRequested);
        ~Optimizer();
        Optimizer(const Optimizer&) = delete;
        Optimizer& operator=(const Optimizer&) = delete;

        // A counter for a block about to be translated, or none once all are taken.
        std::optional<EntryCounter> counter() noexcept;

        // Watches a block that counts its entries, once the cache has it. Thread-safe.
        void track(const TranslatedBlock& block);

    private:
        void run(std::stop_token stop);
        // Translates block again with Magnum's rewrites and puts it in the old one's place.
        void optimize(const TranslatedBlock& block);

        const Translator& m_Translator;
        CodeCache& m_Cache;
        BlockLinker& m_Links;
        const InstructionWatches& m_Watches;
        const Log& m_Log;
        const std::atomic<bool>& m_StopRequested;

        // Blocks title threads translated since the last scan.
        std::mutex m_Mutex;
        std::vector<const TranslatedBlock*> m_Arrived;

        // Blocks whose counters the scans read, with their slots, so that a scan reads no
        // block. Only the optimizer's thread uses it.
        struct Counted
        {
            const TranslatedBlock* Block;
            std::uint32_t Slot;
        };

        std::vector<Counted> m_Counting;
        std::condition_variable_any m_Wake;
        // Last, so that it starts once the rest is ready and stops before the rest goes.
        std::jthread m_Thread;
    };
}

#pragma once

#include "magnum/EntryCounterTable.hpp"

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
    class Log;
}

namespace bjit::translate
{
    class WatchTable;
    class BlockLinker;
    class CodeCache;
    class Translator;
    struct Block;
}

namespace bjit::magnum
{
    /// Optimizes hot blocks on a thread of its own, for Mode::InBackground; the log names it
    /// Magnum background.
    ///
    /// Blocks are first translated as they are, counting their entries (see
    /// EntryCounterTable). Every ScanInterval the optimizer reads the counters, queues the
    /// blocks entered HotEntries times or more, and translates each again with both of
    /// Magnum's stages, T1 and T2, and without a counter. The new block takes the old one's
    /// place in the cache, and the old one's incoming links and indirect branch entry are
    /// forgotten, so that threads reach the new one at their next dispatch. Threads still in
    /// the old block finish there: its code stays. A block invalidated or replaced meanwhile is
    /// not optimized.
    ///
    /// @note Destroying the optimizer stops its thread; guest threads must have stopped
    ///       first, as they tell it of the blocks they translate.
    class Optimizer
    {
    public:
        static constexpr std::chrono::milliseconds ScanInterval{ 10 }; ///< Time between scans.
        static constexpr std::uint32_t HotEntries = 4096;              ///< Entries that make a block hot.
        /// How often a scan also drops the blocks threads no longer find: every this many.
        static constexpr std::uint32_t PruneScans = 100;

        /// Clears the EntryCounterTable and starts the optimizer's thread.
        ///
        /// @param translator Translates the hot blocks again.
        /// @param cache The cache the blocks are found in and replaced in.
        /// @param links Forgets the links into the blocks replaced.
        /// @param watches The watched instructions, which the cache is given with a
        ///                replacement.
        /// @param log Where the optimizer reports what it queued, kept or discarded.
        /// @param stopRequested Set when the guest stops, after which no block is optimized.
        Optimizer(const translate::Translator& translator, translate::CodeCache& cache, translate::BlockLinker& links, const translate::WatchTable& watches, const Log& log, const std::atomic<bool>& stopRequested);
        /// Stops the optimizer's thread and waits for it.
        ~Optimizer();
        Optimizer(const Optimizer&) = delete;
        Optimizer& operator=(const Optimizer&) = delete;

        /// @return A counter for a block about to be translated, or none once all are taken.
        std::optional<EntryCounter> GetCounter() noexcept;

        /// Watches a block that counts its entries, once the cache has it. Thread-safe.
        ///
        /// @param block The block, translated with a counter.
        void Track(const translate::Block& block);

    private:
        /// The optimizer's thread: scans the counters every ScanInterval and optimizes the
        /// hot blocks, until @p stop is requested.
        ///
        /// @param stop Requested when the optimizer is destroyed.
        void Run(std::stop_token stop);
        /// Translates a block again with both of Magnum's stages and puts it in the old one's
        /// place, and logs why where it does not.
        ///
        /// @param block The hot block to replace.
        void Optimize(const translate::Block& block);

        const translate::Translator& translator; ///< Translates the hot blocks again.
        translate::CodeCache& cache;             ///< Where the blocks are found and replaced.
        translate::BlockLinker& links;           ///< Forgets the links into replaced blocks.
        const translate::WatchTable& watches;    ///< The watched instructions.
        const Log& log;                          ///< Where the optimizer reports.
        const std::atomic<bool>& stopRequested;  ///< Set when the guest stops.

        std::mutex mutex; ///< Guards arrived.
        /// Blocks guest threads translated since the last scan.
        std::vector<const translate::Block*> arrived;

        /// A block whose counter the scans read, with its slot, so that a scan reads no block.
        struct Counted
        {
            const translate::Block* Block; ///< The block counting its entries.
            std::uint32_t Slot;            ///< Its counter's slot in the EntryCounterTable.
        };

        /// Blocks whose counters the scans read. Only the optimizer's thread uses it.
        std::vector<Counted> counting;
        /// Wakes the optimizer's thread when it is to stop.
        std::condition_variable_any wake;
        /// The optimizer's thread. Last, so that it starts once the rest is ready and stops
        /// before the rest goes.
        std::jthread thread;
    };
}

#pragma once

#include "translate/CodeCache.hpp"
#include "translate/Translator.hpp"

#include <bjit/Error.hpp>
#include <bjit/guest/Memory.hpp>

#include <array>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

/// @file
/// Translation off the guest's threads: blocks the guest is about to reach are translated
/// ahead, by worker threads, so that the guest finds them cached.

namespace bjit::execute
{
    struct Environment;

    /// A block assembled, with the code cache's generation from before: placed and cached
    /// only where no code was invalidated since, see translate::CodeCache::GetGeneration.
    struct PendingBlock
    {
        translate::Assembled Block; ///< The block.
        std::uint64_t Generation;   ///< The code cache's generation before it was assembled.
    };

    /// Assembles the block at @p address, optimized where Magnum's mode says so.
    ///
    /// @param environment What guest threads run with.
    /// @param address The block's guest address.
    /// @param bypass Whether to take the guest's own code at a bound address, for
    ///        guest::CallFrame::CallOriginal.
    /// @param ahead Whether a worker assembles it ahead of the guest.
    /// @return The block, none where the address is not loaded guest code, or the error of the
    ///         translation.
    Result<std::optional<PendingBlock>> AssembleBlock(const Environment& environment, guest::Address address, bool bypass, bool ahead);

    /// Places an assembled block and caches it.
    ///
    /// @param environment What guest threads run with.
    /// @param pending The block.
    /// @return The cached block, which another thread may have cached first; null where code
    ///         was invalidated since the block was assembled, so that it may be stale; or the
    ///         error of the placement.
    Result<const translate::Block*> PlaceBlock(const Environment& environment, PendingBlock pending);

    /// Translates the block at @p address and caches it, for a guest thread that misses it in
    /// the cache; translates it again where code was invalidated meanwhile.
    ///
    /// @param environment What guest threads run with.
    /// @param address The block's guest address.
    /// @param bypass Whether to take the guest's own code at a bound address, for
    ///        guest::CallFrame::CallOriginal.
    /// @return The cached block, null where the address is not loaded guest code, or the error
    ///         of the translation.
    Result<const translate::Block*> TranslateBlock(const Environment& environment, guest::Address address, bool bypass);

    /// Worker threads that translate blocks before the guest reaches them.
    ///
    /// Each block a guest thread reaches through the dispatcher has its successors queued:
    /// where its exits and direct calls go, see translate::Block::Successors. A worker takes
    /// the most recently queued and assembles it. Workers go MaxDepth blocks past where the
    /// guest is, one by default: nothing of the image is scanned or translated past the blocks
    /// the guest can go to next. A block is placed only once a guest thread reaches
    /// it, so that translated code lies in the order the guest first runs it, as without
    /// workers: the order its hot paths are compact in. A guest thread that misses a block a
    /// worker is assembling waits for it, rather than translating it twice.
    ///
    /// @note Thread-safe.
    class TranslationWorkers
    {
    public:
        /// How many blocks past one a guest thread reached workers translate: one, only those
        /// it goes to directly, which assembled as fast as three deep in the benchmark.
        static constexpr std::uint32_t MaxDepth = 1;

        /// How many blocks each depth's queue holds; past it, the oldest are dropped.
        static constexpr std::size_t MaxQueued = 4096;

        /// How many assembled blocks wait for the guest; past it, the oldest are dropped.
        static constexpr std::size_t MaxReady = 2048;

        /// Starts the workers.
        ///
        /// @param environment What guest threads run with: outlives the workers.
        /// @param count How many worker threads to start; at least one.
        TranslationWorkers(const Environment& environment, std::uint32_t count);

        /// Stops the workers once each is done with its block.
        ~TranslationWorkers();

        TranslationWorkers(const TranslationWorkers&) = delete;
        TranslationWorkers& operator=(const TranslationWorkers&) = delete;

        /// The block at @p address for a guest thread that missed it in the cache: waits where
        /// a worker translates it, else translates it.
        ///
        /// @param address The block's guest address.
        /// @return As TranslateBlock.
        Result<const translate::Block*> GetBlockAt(guest::Address address);

        /// @param address A guest address.
        /// @return Whether the block there is cached, assembled, or being assembled. Holds
        ///         mutex.
        bool IsTaken(guest::Address address) const;

        /// Queues the successors of a block a guest thread reached, first of all; only the
        /// first time, see translate::Block::SuccessorsQueued.
        ///
        /// @param block The block.
        void Reached(const translate::Block& block);

    private:
        /// What a worker thread runs until the workers stop.
        void Work();

        /// Queues the successors not taken yet, see IsTaken. Holds mutex.
        ///
        /// @param successors The blocks' guest addresses.
        /// @param depth How many blocks past the guest they are, below MaxDepth.
        void Queue(const std::vector<guest::Address>& successors, std::uint32_t depth);

        const Environment& sharedEnvironment; ///< What guest threads run with.
        std::mutex mutex;                     ///< Guards what follows, up to threads.
        std::condition_variable queued;       ///< Notified when a block is queued, or to stop.
        std::condition_variable translated;   ///< Notified when a block leaves inFlight.
        /// The blocks to translate, by depth: taken from the shallowest, most recent first.
        std::array<std::deque<guest::Address>, MaxDepth> waiting;
        std::unordered_set<guest::Address> inFlight; ///< The blocks being translated.
        /// The blocks assembled ahead, waiting for a guest thread to reach them.
        std::unordered_map<guest::Address, PendingBlock> ready;
        std::deque<guest::Address> readyOrder; ///< The blocks in ready, oldest first.
        bool stopping = false;                 ///< Set once the workers stop.
        std::vector<std::jthread> threads;     ///< The workers.
    };
}

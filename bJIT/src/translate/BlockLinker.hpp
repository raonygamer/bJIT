#pragma once

#include "translate/CodeCache.hpp"

#include <bjit/Memory.hpp>

#include <asmjit/core.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <span>
#include <unordered_map>
#include <vector>

namespace bjit
{
    // Every translated block starts with its indirect entry, this many bytes before its
    // HostStart, where indirect branches enter it: code that checks the title address in
    // R14D against the block's, and goes on to HostStart where they match or leaves through
    // the context's IndirectMiss where they do not.
    constexpr std::size_t IndirectEntrySize = 32;

    // Lets translated code go on to the next block without returning to the dispatcher.
    //
    // A direct exit is a linkable jump: E9 and a 32-bit displacement, aligned so that one
    // atomic store replaces it, which first leads to the code after it that leaves for the
    // dispatcher. Once the dispatcher has found the block it leads to, link points the jump
    // at that block's code. Indirect branches look their target up in a table of indirect
    // entries by the target's low address bits, and jump there; the entry checks that it
    // is the target's. A miss leaves for the dispatcher, which remembers the block it then
    // finds.
    //
    // A stop request unlinks every jump and empties the table, so that threads come back
    // to the dispatcher at their next block's end; links resume once no stop is requested.
    // Invalidated blocks are forgotten the same way.
    //
    // Thread-safe. Linking takes a mutex, which only the first pass over an edge reaches.
    class BlockLinker
    {
    public:
        static constexpr std::uint32_t IndirectIndexBits = 16;
        static constexpr std::size_t IndirectEntries = std::size_t(1) << IndirectIndexBits;
        static constexpr std::size_t JumpSize = 5;

        BlockLinker(asmjit::JitAllocator& allocator, const CodeCache& cache, const std::atomic<bool>& stopRequested);
        BlockLinker(const BlockLinker&) = delete;
        BlockLinker& operator=(const BlockLinker&) = delete;

        // Sets where indirect branches go when their target is not in the table: code that
        // leaves for the dispatcher. Called once, before any title code runs.
        void setMissTarget(std::uintptr_t missTarget);

        std::uintptr_t missTarget() const noexcept
        {
            return m_MissTarget;
        }

        // The table indirect branches use, and one in which every lookup misses, for threads
        // that must see each indirect branch in the dispatcher.
        std::uintptr_t table() const noexcept
        {
            return reinterpret_cast<std::uintptr_t>(m_Table.get());
        }

        std::uintptr_t missTable() const noexcept
        {
            return reinterpret_cast<std::uintptr_t>(m_MissTable.get());
        }

        // Points the linkable jump at host address jump to target's code. Fails where the
        // title is stopping, target was invalidated, or its code is out of the jump's reach.
        bool link(std::uintptr_t jump, const TranslatedBlock& target);
        // Adds block to the indirect branch table.
        void remember(const TranslatedBlock& block) noexcept;
        // Unlinks every jump and empties the table. Called once a stop is requested.
        void unlinkAll();
        // Unlinks the jumps into blocks and removes them from the table. Called once the
        // cache no longer finds them.
        void forget(std::span<const TranslatedBlock* const> blocks);

    private:
        static std::size_t indexOf(Address address) noexcept
        {
            return address & (IndirectEntries - 1);
        }

        // Points the jump at destination, when it is within reach.
        bool patch(std::uintptr_t jump, std::uintptr_t destination);

        void clear(std::uintptr_t jump)
        {
            patch(jump, jump + JumpSize);
        }

        asmjit::JitAllocator& m_Allocator;
        const CodeCache& m_Cache;
        const std::atomic<bool>& m_StopRequested;
        std::uintptr_t m_MissTarget = 0;
        std::unique_ptr<std::atomic<std::uint64_t>[]> m_Table;
        std::unique_ptr<std::uint64_t[]> m_MissTable;

        std::mutex m_Mutex;
        // The linked jumps, by the host code they lead to.
        std::unordered_map<std::uintptr_t, std::vector<std::uintptr_t>> m_Incoming;
    };
}

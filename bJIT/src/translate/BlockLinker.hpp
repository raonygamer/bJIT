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
    // Every translated block's code comes this many bytes after the start of its own, which
    // ends with its indirect entry, at IndirectStart, where indirect branches enter it: code
    // that checks the guest address in R14D, or W15 on aarch64, against the block's, and falls
    // through to HostStart where they match, or leaves through the context's IndirectMiss
    // where they do not.
    constexpr std::size_t IndirectEntrySize = 32;

    // Lets translated code go on to the next block without returning to the dispatcher.
    //
    // A direct exit is a linkable jump, which first leads to code that leaves for the
    // dispatcher, right after it. On amd64 it is E9, or E8 for a call, and a 32-bit
    // displacement, aligned so that one atomic store replaces it; on aarch64 it is a B, which
    // one store replaces whole, the instruction cache made to see it after, followed by a far
    // form for targets out of its 128 MB reach: an LDR of a literal, and a BR. Once the
    // dispatcher has found the block it leads to, link points the jump at that block's code;
    // unlinking points it back. Indirect branches look their target up in a table of indirect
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
#if defined(__aarch64__) || defined(_M_ARM64)
        static constexpr std::size_t JumpSize = 4;
        // A jump's far form, and the literal it loads its target from, after the jump.
        static constexpr std::size_t FarJumpOffset = 4;
        static constexpr std::size_t FarTargetOffset = 12;
#else
        static constexpr std::size_t JumpSize = 5;
#endif

        BlockLinker(asmjit::JitAllocator& allocator, const CodeCache& cache, const std::atomic<bool>& stopRequested);
        BlockLinker(const BlockLinker&) = delete;
        BlockLinker& operator=(const BlockLinker&) = delete;

        // Sets where indirect branches go when their target is not in the table: code that
        // leaves for the dispatcher. Called once, before any guest code runs.
        void setMissTarget(std::uintptr_t missTarget);

        std::uintptr_t missTarget() const noexcept
        {
            return m_MissTarget;
        }

        // The table indirect branches use.
        std::uintptr_t table() const noexcept
        {
            return reinterpret_cast<std::uintptr_t>(m_Table.get());
        }

        // Points the linkable jump at host address jump to target's code. Fails where the
        // guest is stopping, target was invalidated, or, on amd64, its code is out of the
        // jump's reach; on aarch64, a target out of the B's reach is reached through the jump's
        // far form.
        bool link(std::uintptr_t jump, const TranslatedBlock& target);
        // Adds block to the indirect branch table.
        void remember(const TranslatedBlock& block) noexcept;
        // Unlinks every jump and empties the table. Called once a stop is requested.
        void unlinkAll();
        // Unlinks the jumps into blocks, removes them from the table and fails their return
        // checks. Called once the cache no longer finds them.
        void forget(std::span<const TranslatedBlock* const> blocks);

    private:
        static std::size_t indexOf(Address address) noexcept
        {
            return address & (IndirectEntries - 1);
        }

        // A linked jump, and where it led before it was linked.
        struct Link
        {
            std::uintptr_t Jump;
            std::uintptr_t Unlinked;
        };

        // Where the linkable jump at host address jump leads.
        static std::uintptr_t destinationOf(std::uintptr_t jump) noexcept;
        // Points the jump at destination, when it is within reach.
        bool patch(std::uintptr_t jump, std::uintptr_t destination);
        // Stores the aligned value, 32 or 64 bits, at host address code through the code's
        // writable view, so that threads running it see the old or the new one whole: code
        // or data that translated code reads.
        template <typename Value>
        bool store(std::uintptr_t code, Value value);

        void clear(const Link& link)
        {
            patch(link.Jump, link.Unlinked);
        }

        asmjit::JitAllocator& m_Allocator;
        const CodeCache& m_Cache;
        const std::atomic<bool>& m_StopRequested;
        std::uintptr_t m_MissTarget = 0;
        std::unique_ptr<std::atomic<std::uint64_t>[]> m_Table;

        std::mutex m_Mutex;
        // The linked jumps, by the host code they lead to.
        std::unordered_map<std::uintptr_t, std::vector<Link>> m_Incoming;
    };
}

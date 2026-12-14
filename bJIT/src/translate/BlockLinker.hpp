#pragma once

#include "translate/CodeCache.hpp"

#include <bjit/guest/Memory.hpp>

#include <asmjit/core.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <span>
#include <unordered_map>
#include <vector>

namespace bjit::translate
{
    /// How many bytes every translated block's code comes after the start of its own, which
    /// ends with its indirect entry, at IndirectStart, where indirect branches enter it.
    ///
    /// The indirect entry is code that checks the guest address in R14D against the block's,
    /// and falls through to HostStart where they match, or leaves through the context's
    /// IndirectMiss where they do not.
    constexpr std::size_t IndirectEntrySize = 32;

    /// Lets translated code go on to the next block without returning to the dispatcher.
    ///
    /// A direct exit is a linkable jump, which first leads to code that leaves for the
    /// dispatcher, right after it: E9, or E8 for a call, and a 32-bit displacement, aligned so
    /// that one atomic store replaces it. Once the dispatcher has found the block it leads to,
    /// Link points the jump at that block's code; unlinking points it back. Indirect branches
    /// look their target up in a table of indirect entries by the target's low address bits,
    /// and jump there; the entry checks that it is the target's. A miss leaves for the
    /// dispatcher, which remembers the block it then finds.
    ///
    /// A stop request unlinks every jump and empties the table, so that threads come back to
    /// the dispatcher at their next block's end; links resume once no stop is requested.
    /// Invalidated blocks are forgotten the same way.
    ///
    /// @note Thread-safe. Linking takes a mutex, which only the first pass over an edge
    ///       reaches.
    class BlockLinker
    {
    public:
        /// How many low bits of a guest address index the indirect branch table.
        static constexpr std::uint32_t IndirectIndexBits = 16;
        /// How many entries the indirect branch table has.
        static constexpr std::size_t IndirectEntries = std::size_t(1) << IndirectIndexBits;
        /// The size of a linkable jump: the opcode and a 32-bit displacement.
        static constexpr std::size_t JumpSize = 5;

        /// Makes a linker with an empty table; SetMissTarget fills it.
        ///
        /// @param allocator The allocator translated code is in, whose writable view patches go
        ///        through.
        /// @param cache The translated blocks, which tell whether a block was invalidated.
        /// @param stopRequested Set once a stop is requested; no links are made while it is.
        BlockLinker(asmjit::JitAllocator& allocator, const CodeCache& cache, const std::atomic<bool>& stopRequested);
        BlockLinker(const BlockLinker&) = delete;
        BlockLinker& operator=(const BlockLinker&) = delete;

        /// Reads translated bytes without racing link and return check updates.
        /// @param block Translation retained by the cache.
        /// @return Owned copy of the directly entered code.
        std::vector<std::uint8_t> CopyCode(const Block& block);

        /// Sets where indirect branches go when their target is not in the table: code that
        /// leaves for the dispatcher. Called once, before any guest code runs.
        ///
        /// @param missTarget The miss code's host address, stored in every entry.
        void SetMissTarget(std::uintptr_t missTarget);

        /// @return Where indirect branches go when their target is not in the table.
        std::uintptr_t GetMissTarget() const noexcept
        {
            return missTarget;
        }

        /// @return The host address of the table indirect branches use.
        std::uintptr_t GetTable() const noexcept
        {
            return reinterpret_cast<std::uintptr_t>(table.get());
        }

        /// Points a linkable jump at a block's code.
        ///
        /// @param jump The jump's host address.
        /// @param target The block it leads to.
        /// @return Whether it leads there now. Fails where the guest is stopping, @p target was
        ///         invalidated, or its code is out of the jump's reach.
        bool Link(std::uintptr_t jump, const Block& target);

        /// Adds a block to the indirect branch table, in place of the entry's earlier one.
        ///
        /// @param block The block. Left out where the guest is stopping or it was invalidated.
        void Remember(const Block& block) noexcept;

        /// Unlinks every jump and empties the table. Called once a stop is requested.
        void UnlinkAll();

        /// Unlinks the jumps into blocks, removes them from the table and fails their return
        /// checks. Called once the cache no longer finds them.
        ///
        /// @param blocks The blocks invalidated.
        void Forget(std::span<const Block* const> blocks);

    private:
        /// @param address A guest address.
        /// @return Its entry's index in the indirect branch table: its low bits.
        static std::size_t GetIndex(guest::Address address) noexcept
        {
            return address & (IndirectEntries - 1);
        }

        /// A linked jump, and where it led before it was linked.
        struct IncomingJump
        {
            std::uintptr_t Jump;     ///< The jump's host address.
            std::uintptr_t Unlinked; ///< Where it led before it was linked.
        };

        /// @param jump A linkable jump's host address.
        /// @return Where the jump leads.
        static std::uintptr_t GetDestination(std::uintptr_t jump) noexcept;

        /// Points a jump at @p destination, when it is within reach.
        ///
        /// @param jump The jump's host address.
        /// @param destination The host address it is to lead to.
        /// @return Whether it was patched: false where @p destination is out of a 32-bit
        ///         displacement's reach, or the jump is not in the allocator's code.
        bool Patch(std::uintptr_t jump, std::uintptr_t destination);

        /// Stores an aligned value through the code's writable view, so that threads running it
        /// see the old or the new one whole: code or data that translated code reads.
        ///
        /// @tparam Value The value's type, 32 or 64 bits wide.
        /// @param code The value's host address.
        /// @param value The value.
        /// @return Whether it was stored: false where @p code is not in the allocator's code.
        template <typename Value>
        bool Store(std::uintptr_t code, Value value);

        /// Points a linked jump back where it led before.
        ///
        /// @param link The jump.
        void Clear(const IncomingJump& link)
        {
            Patch(link.Jump, link.Unlinked);
        }

        asmjit::JitAllocator& allocator; ///< The allocator translated code is in.
        /// Tells whether a block was invalidated.
        const CodeCache& cache;
        const std::atomic<bool>& stopRequested; ///< Set once a stop is requested.
        std::uintptr_t missTarget = 0;          ///< See GetMissTarget.
        /// The indirect branch table: each entry a block's IndirectStart, or missTarget.
        std::unique_ptr<std::atomic<std::uint64_t>[]> table;

        std::mutex mutex; ///< Guards incoming, and orders links against stops and invalidations.
        /// The linked jumps, by the host code they lead to.
        std::unordered_map<std::uintptr_t, std::vector<IncomingJump>> incoming;
    };
}

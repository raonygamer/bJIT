#pragma once

#include "support/AddressMap.hpp"

#include <bjit/Memory.hpp>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <shared_mutex>
#include <unordered_map>
#include <utility>
#include <vector>

namespace bjit
{
    // The translation of one block of title code, entered at its first instruction.
    struct TranslatedBlock
    {
        Address Entry;
        std::uintptr_t HostStart;
        std::size_t HostSize;
        // Where indirect branches enter it, IndirectEntrySize bytes before HostStart.
        std::uintptr_t IndirectStart;
        // Host code offset and title address of each translated instruction, in order.
        std::vector<std::pair<std::uint32_t, Address>> Instructions;
        // Host code offset and title address of each watched instruction's patch point.
        std::vector<std::pair<std::uint32_t, Address>> PatchPoints;
        // The slot in magnum::EntryCounts that the block counts its entries in, if any.
        std::optional<std::uint32_t> CounterSlot;
        // The title's own code at a bound address, which only CallFrame::callOriginal runs:
        // found by findBypass, never by find, so nothing links to it.
        bool Bypass = false;
    };

    class WatchTable;

    // Maps title addresses to their translations, and host code back to title addresses.
    //
    // Thread-safe; find takes no lock. Blocks are never freed, so returned references stay
    // valid, also after invalidation. The fault
    // handler calls titleAddressAt from signal context; it takes the lock only for program
    // counters within the range of translated code, which no thread faults in while holding it.
    class CodeCache
    {
    public:
        const TranslatedBlock* find(Address entry) const;
        const TranslatedBlock* findBypass(Address entry) const;

        // Adds block unless its entry already has one, which another thread translated
        // first. Returns the cached block and whether it is the one given. Tells watches of
        // the block's patch points before any thread can find it.
        std::pair<const TranslatedBlock&, bool> insert(TranslatedBlock block, const WatchTable& watches);

        // Puts block in place of old, which threads stop finding; its code stays, as threads
        // may still be in it. Fails with null where old is no longer the one found for its
        // entry, as it was invalidated or replaced meanwhile. Tells watches of the block's
        // patch points before any thread can find it.
        const TranslatedBlock* replace(const TranslatedBlock& old, TranslatedBlock block, const WatchTable& watches);

        // The patch points of address in the blocks threads can find.
        std::vector<void*> patchPointsOf(Address address) const;

        // The title instruction whose translation contains host address pc, if any.
        std::optional<Address> titleAddressAt(std::uintptr_t pc) const;

        // Describes the blocks added from now on in a perf map at path, as profilers read
        // /tmp/perf-<pid>.map: a line per instruction, with its host code and title address.
        bool describeTo(const std::filesystem::path& path);

        // Stops finding blocks with instructions in [begin, end), so that they are translated
        // again, and returns them. Their code stays, since a thread may still be leaving it.
        std::vector<const TranslatedBlock*> invalidate(Address begin, Address end);

    private:
        void describe(const TranslatedBlock& block);
        // Makes a block just stored known by its host code and to watches. Holds the lock.
        void publish(const TranslatedBlock& stored, const WatchTable& watches);

        static Address entryOf(const TranslatedBlock& block) noexcept
        {
            return block.Entry;
        }

        // The block's key in m_Blocks: its entry, apart for bypass blocks.
        static std::uint64_t keyOf(const TranslatedBlock& block) noexcept
        {
            return block.Entry | (std::uint64_t(block.Bypass) << 32);
        }

        AddressMap<TranslatedBlock, &CodeCache::entryOf>& indexOf(const TranslatedBlock& block) noexcept
        {
            return block.Bypass ? m_BypassIndex : m_Index;
        }

        AddressMap<TranslatedBlock, &CodeCache::entryOf> m_Index;
        AddressMap<TranslatedBlock, &CodeCache::entryOf> m_BypassIndex;
        mutable std::shared_mutex m_Mutex;
        std::unordered_map<std::uint64_t, std::unique_ptr<TranslatedBlock>> m_Blocks;
        std::map<std::uintptr_t, const TranslatedBlock*> m_ByHostAddress;
        std::vector<std::unique_ptr<TranslatedBlock>> m_Retired;
        std::atomic<std::uintptr_t> m_LowestHost = UINTPTR_MAX;
        std::atomic<std::uintptr_t> m_HighestHost = 0;
        // The perf map, written as blocks are added.
        std::unique_ptr<std::FILE, int (*)(std::FILE*)> m_Map{ nullptr, &std::fclose };
    };
}

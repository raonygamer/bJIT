#pragma once

#include "support/AddressMap.hpp"

#include <bjit/guest/Memory.hpp>
#include <bjit/guest/TranslationView.hpp>
#include <span>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <shared_mutex>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace bjit::translate
{
    class WatchTable;

    /// What translated code does besides the guest's instructions, as profilers tell it.
    enum class CodePart : std::uint8_t
    {
        /// Marking the pages a store wrote; see amd64/WriteMarks.hpp.
        WriteMarks,
        /// An indirect branch's or a return's lookup of its target in the table.
        IndirectLookup,
        /// A call's check, where it returns, that the return came back to the instruction
        /// after it.
        ReturnCheck,
        /// A translation rule's translation of instructions; see translate::Rule.
        Rule,
    };

    /// Where a call's translation checks the guest address a return came back with, in R14D,
    /// against the address after the call.
    ///
    /// The check's operand is a 32-bit value, 4-byte aligned, at Offset from the block's
    /// HostStart. Storing Retired there fails every check, so that once the block is
    /// invalidated, returns into it look their address up rather than go on in it.
    struct ReturnCheck
    {
        std::uint32_t Offset;  ///< Where the checked value is, from the block's HostStart.
        std::uint32_t Retired; ///< A value that fails every check.
    };

    /// Host code, in offsets from a block's HostStart, that is part of an instruction's
    /// translation but not the instruction's own work.
    struct CodeSpan
    {
        std::uint32_t Start; ///< Its first byte's offset.
        std::uint32_t End;   ///< The offset past its last byte.
        CodePart Part;       ///< What it does.
    };

    /// A committed transformation. Only a small range and the originating rule survive emission.
    struct TranslationMark
    {
        guest::TranslationStage Stage; ///< Kind of change.
        std::uint8_t HostBytes = 0;    ///< Leading host bytes contributed by a hook or watch.
        std::uint16_t Span;            ///< Distance from the first to last affected guest instruction.
        guest::Address First;          ///< First affected instruction.
        const std::string* Name;       ///< Interned by the machine's RuleTable, independent of the module.

        /// @param stage Kind of change.
        /// @param first First guest instruction.
        /// @param last Last guest instruction within this block.
        /// @param name Stable rule name, otherwise null.
        TranslationMark(guest::TranslationStage stage, guest::Address first, guest::Address last, const std::string* name = nullptr) :
            Stage(stage),
            Span(static_cast<std::uint16_t>(last - first)),
            First(first),
            Name(name)
        {
        }

        /// @return Inclusive end of the guest span.
        guest::Address Last() const noexcept
        {
            return First + Span;
        }
    };

    static_assert(sizeof(TranslationMark) == 16);

    /// The translation of one block of guest code, entered at its first instruction.
    struct Block
    {
        guest::Address Entry;     ///< The guest address of its first instruction.
        std::uintptr_t HostStart; ///< Where its host code is entered directly.
        std::size_t HostSize;     ///< The size of its host code from HostStart, in bytes.
        /// Where indirect branches enter it, at most IndirectEntrySize bytes before HostStart.
        std::uintptr_t IndirectStart;
        /// Host code offset and guest address of each translated instruction, in order.
        std::vector<std::pair<std::uint32_t, guest::Address>> Instructions;
        /// What the instructions' code does besides their own work, in order: recorded only
        /// while a code map is written.
        std::vector<CodeSpan> Spans;
        /// The calls' checks where they return; see ReturnCheck.
        std::vector<ReturnCheck> ReturnChecks;
        /// Host code offset and guest address of each watched instruction's patch point.
        std::vector<std::pair<std::uint32_t, guest::Address>> PatchPoints;
        /// The guest addresses it goes on to directly: its exits' and its direct calls'
        /// targets, for execute::TranslationWorkers to translate ahead.
        std::vector<guest::Address> Successors;
#if defined(__aarch64__)
        /// Half-open guest code ranges consumed by inlined calls.
        std::vector<std::pair<guest::Address, guest::Address>> Inlined;
#endif
        /// Whether execute::TranslationWorkers queued its successors already, read and set
        /// through std::atomic_ref: they are queued the first time a guest thread reaches it.
        mutable bool SuccessorsQueued = false;
        /// The guest's own code at a bound address, which only guest::CallFrame::CallOriginal
        /// runs: found by FindBypass, never by Find, so nothing links to it.
        bool Bypass = false;
        std::uint32_t InstructionBytes = 0;        ///< Host code through the last cold path, before rule data and relocation tables.
        std::vector<TranslationMark> Changes = {}; ///< Only the changes actually emitted.
        bool Debug = false;                        ///< Probes emitted.
        bool T1 = false;                           ///< Guest passes allowed.
        bool T2 = false;                           ///< Host passes allowed.
    };

    /// Maps guest addresses to their translations, and host code back to guest addresses.
    ///
    /// Blocks are never freed, so returned references stay valid, also after invalidation.
    ///
    /// @note Thread-safe; Find takes no lock. The fault handler calls GetGuestAddressAt from
    ///       signal context; it takes the lock only for program counters within the range of
    ///       translated code, which no thread faults in while holding it.
    class CodeCache
    {
    public:
        /// Finds the block threads run for a guest address, without a lock.
        ///
        /// @param entry The block's guest address.
        /// @return The block, or null where none is cached.
        const Block* Find(guest::Address entry) const;

        /// Finds the bypass block of a bound address, without a lock; see Block::Bypass.
        ///
        /// @param entry The bound guest address.
        /// @return The block, or null where none is cached.
        const Block* FindBypass(guest::Address entry) const;

        /// @return The current blocks of both dispatch indexes, excluding retired code.
        /// @note The cache retains the blocks until destruction even if they become inactive.
        std::vector<const Block*> GetActive() const;

        /// Adds @p block unless its entry already has one, which another thread translated
        /// first. Tells @p watches of the block's patch points before any thread can find it.
        ///
        /// @param block The block.
        /// @param watches The watched instructions.
        /// @param translatedAt GetGeneration's value before @p block was translated.
        /// @return The cached block, and whether it is the one given; a null block, where code
        ///         was invalidated since @p translatedAt, so that @p block may be stale.
        std::pair<const Block*, bool> Insert(Block block, const translate::WatchTable& watches, std::uint64_t translatedAt);

        /// @return How many times blocks were invalidated: read before translating a block, so
        ///         that Insert can tell a translation of code invalidated meanwhile.
        std::uint64_t GetGeneration() const noexcept
        {
            return generation.load(std::memory_order_acquire);
        }

        /// @param address A watched instruction's guest address.
        /// @return The patch points of @p address in the blocks threads can find.
        std::vector<void*> GetPatchPoints(guest::Address address) const;

        /// Finds the guest instruction whose translation contains a host address.
        ///
        /// @param pc The host address.
        /// @return The instruction's guest address, or nothing where no block's code holds
        ///         @p pc.
        /// @note Safe to call from signal context; see the class.
        std::optional<guest::Address> GetGuestAddressAt(std::uintptr_t pc) const;

        /// Describes the blocks added from now on in a perf map, as profilers read
        /// `/tmp/perf-<pid>.map`.
        ///
        /// The map has a line per instruction, `guest_<address>`, with the code its translation
        /// adds apart, as `guest_<address>.marks` for write marks and `guest_<address>.lookup`
        /// for an indirect branch's lookup, and each block's indirect entry as
        /// `guest_<entry>.indirect`.
        ///
        /// @param path Where to write the map.
        /// @return Whether it could be opened.
        bool DescribeTo(const std::filesystem::path& path);

        /// @return Whether a perf map is written.
        bool IsDescribing() const noexcept
        {
            return describing.load(std::memory_order_relaxed);
        }

        /// Names host code that is no block's in the perf map, such as the execution stubs.
        ///
        /// @param name The code's name.
        /// @param start Where it starts.
        /// @param size Its size in bytes; nothing is written where it is zero.
        void Describe(std::string_view name, std::uintptr_t start, std::size_t size);

        /// Stops finding blocks with instruction bytes in [@p begin, @p end), so that they are
        /// translated again. Their code stays, since a thread may still be leaving it.
        ///
        /// @param begin The first guest address.
        /// @param end The guest address past the last.
        /// @return The blocks no longer found.
        std::vector<const Block*> Invalidate(guest::Address begin, guest::Address end);

        /// Retires both variants of each block by exact entry under one cache lock.
        /// @param entries Block entry points.
        /// @return Retired blocks, for unlinking.
        std::vector<const Block*> Retire(std::span<const guest::Address> entries);

    private:
        /// Writes a block's lines in the perf map, which is open.
        ///
        /// @param block The block.
        void Describe(const Block& block);

        /// Makes a block just stored known by its host code and to watches. Holds the lock.
        ///
        /// @param stored The block.
        /// @param watches Told of its patch points.
        void Publish(const Block& stored, const translate::WatchTable& watches);

        /// @param block A block.
        /// @return Its entry, the indexes' key.
        static guest::Address GetEntry(const Block& block) noexcept
        {
            return block.Entry;
        }

        /// @param block A block.
        /// @return The block's key in blocks: its entry, apart for bypass blocks.
        static std::uint64_t GetKey(const Block& block) noexcept
        {
            return block.Entry | (std::uint64_t(block.Bypass) << 32);
        }

        /// @param block A block.
        /// @return The index it belongs in: bypassIndex for bypass blocks, else index.
        AddressMap<Block, &CodeCache::GetEntry>& GetIndex(const Block& block) noexcept
        {
            return block.Bypass ? bypassIndex : index;
        }

        AddressMap<Block, &CodeCache::GetEntry> index; ///< The blocks Find finds.
        /// The blocks FindBypass finds.
        AddressMap<Block, &CodeCache::GetEntry> bypassIndex;
        /// Guards all but the indexes' lookups.
        mutable std::shared_mutex mutex;
        std::atomic<std::uint64_t> generation = 0; ///< See GetGeneration; changed holding mutex.
        /// The blocks threads find, by GetKey.
        std::unordered_map<std::uint64_t, std::unique_ptr<Block>> blocks;
        /// Every block, retired ones too, by HostStart.
        std::map<std::uintptr_t, const Block*> byHostAddress;
        /// Blocks replaced or invalidated, kept for threads still in them.
        std::vector<std::unique_ptr<Block>> retired;
        /// The lowest HostStart of any block.
        std::atomic<std::uintptr_t> lowestHost = UINTPTR_MAX;
        /// The end of the highest block's host code.
        std::atomic<std::uintptr_t> highestHost = 0;
        /// The perf map, written as blocks are added.
        std::unique_ptr<std::FILE, int (*)(std::FILE*)> map{ nullptr, &std::fclose };
        std::atomic<bool> describing = false; ///< Whether a perf map is written.
    };
}

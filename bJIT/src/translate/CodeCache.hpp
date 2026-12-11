#pragma once

#include "bil/Interpreter.hpp"
#include "execute/StackThunks.hpp"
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
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace bjit
{
    // What translated code does besides the guest's instructions, as profilers tell it.
    enum class CodePart : std::uint8_t
    {
        // Marking the pages a store wrote; see amd64/WriteMarks.hpp.
        WriteMarks,
        // An indirect branch's or a return's lookup of its target in the table.
        IndirectLookup,
        // A call's check, where it returns, that the return came back to the instruction
        // after it.
        ReturnCheck,
        // A translation rule's translation of instructions; see TranslationRule.
        Rule,
    };

    // Where a call's translation checks the guest address a return came back with, in
    // R14D, against the address after the call: a 32-bit value, 4-byte aligned, at Offset
    // from the block's HostStart. Storing Retired there fails every check, so that once the
    // block is invalidated, returns into it look their address up rather than go on in it.
    struct ReturnCheck
    {
        std::uint32_t Offset;
        std::uint32_t Retired;
    };

    // Host code, in offsets from a block's HostStart, that is part of an instruction's
    // translation but not the instruction's own work.
    struct CodeSpan
    {
        std::uint32_t Start;
        std::uint32_t End;
        CodePart Part;
    };

    // Host code of a lowered block that may fault, [Start, End) in offsets from the block's
    // HostStart, and where the block goes on if it does: at Landing, with the fault the
    // thread's stop. See FaultHandler.
    // A GuardedAccess's Landing that is no code of the block's: the stubs' exit, which
    // stores the guest's state from where a linked exit has it, or its entry that stores
    // the status flags from the host's first, where status; either of depth, which stores
    // as many of the guest's stack entries from the host's first, see StackThunks.
    constexpr std::uint32_t exitLanding(bool status, std::uint8_t depth) noexcept
    {
        return UINT32_MAX - (std::uint32_t(depth) * 2 + std::uint32_t(status));
    }

    // Whether landing is one, and of what.
    constexpr bool isExitLanding(std::uint32_t landing) noexcept
    {
        return landing > UINT32_MAX - StackThunkCount * 2;
    }

    constexpr bool exitLandingStatus(std::uint32_t landing) noexcept
    {
        return ((UINT32_MAX - landing) & 1) != 0;
    }

    constexpr std::uint8_t exitLandingDepth(std::uint32_t landing) noexcept
    {
        return static_cast<std::uint8_t>((UINT32_MAX - landing) / 2);
    }

    struct GuardedAccess
    {
        std::uint32_t Start;
        std::uint32_t End;
        std::uint32_t Landing;
    };

    // Host code of a lowered block's, in offsets from its HostStart, that reads the host's
    // stack below where the block's code goes on, so that what runs out of it runs out
    // there, where nothing is done yet that dropping the return frames would lose: RSP
    // goes right below the sentinel's frame, Below bytes more, and the read is made again.
    struct StackProbe
    {
        std::uint32_t Start;
        std::uint32_t End;
        std::uint32_t Below;
    };

    // A block lifted to bIL, which the interpreter runs in place of host code.
    struct InterpretedBlock
    {
        bil::PreparedBlock Code;
        // The address after the block's first instruction, where hooks on it go on.
        Address FirstNext;
    };

    // The translation of one block of guest code, entered at its first instruction: host
    // code, or where guest code is interpreted, bIL, without host code.
    struct TranslatedBlock
    {
        Address Entry;
        std::uintptr_t HostStart;
        std::size_t HostSize;
        // Where indirect branches enter it, at most IndirectEntrySize bytes before HostStart.
        std::uintptr_t IndirectStart;
        // Host code offset and guest address of each translated instruction, in order.
        std::vector<std::pair<std::uint32_t, Address>> Instructions;
        // What the instructions' code does besides their own work, in order: recorded only
        // while a code map is written.
        std::vector<CodeSpan> Spans;
        // The calls' checks where they return, see ReturnCheck.
        std::vector<ReturnCheck> ReturnChecks;
        // Host code offset and guest address of each watched instruction's patch point.
        std::vector<std::pair<std::uint32_t, Address>> PatchPoints;
        // The slot in magnum::EntryCounterTable that the block counts its entries in, if any.
        std::optional<std::uint32_t> CounterSlot;
        // The guest's own code at a bound address, which only CallFrame::callOriginal runs:
        // found by findBypass, never by find, so nothing links to it.
        bool Bypass = false;
        // Where it is lowered, how many of the guest's floating-point stack entries the
        // host's holds where it is entered, see docs/lowering.md: found by find with that
        // depth, and only a block of depth zero by the indirect branch table.
        std::uint8_t StackDepth = 0;
        // The block in bIL, where it is interpreted; HostStart and HostSize are zero then,
        // and Instructions' host code offsets too.
        std::optional<InterpretedBlock> Interpreted;
        // Where it is lowered, the operations its host code gives the interpreter's
        // handlers: the code points at them, and they stay where they are with the block.
        std::vector<bil::Instruction> Operations;
        // Whether its host code is lowered from bIL. A fault in such code is the guest's
        // only in one of Accesses, in order, and leaves by that one's landing: nowhere
        // else is the guest's state where the exit stub would find it.
        bool Lowered = false;
        std::vector<GuardedAccess> Accesses;
        // Where it is lowered, its reads of the host's stack, in order.
        std::vector<StackProbe> Probes;
        // Guest bytes past its own that its code was decided by, from the first to past
        // the last, invalidated with it: where its call's return goes on, whose
        // instructions write the flags before they read them. Empty where none.
        std::pair<Address, Address> Decided{};
        // Where it is lowered, whether its code computes with an instruction of the
        // host's whose result is the vendor's in its last bits, Form::Vendor: the
        // coherence check counts what differs in it apart.
        bool Vendor = false;
    };

    // What the host code at a program counter is to the fault handler: the guest
    // instruction it is of, and how the thread goes on from a fault there.
    struct FaultSite
    {
        enum class Resume : std::uint8_t
        {
            // By the exit stub, which finds the guest's state as directly translated code
            // has it.
            ExitStub,
            // At Landing, in the block: a lowered block's guarded access.
            Landing,
            // A lowered block's guarded access whose landing is the stubs' exit, see
            // exitLanding: by the exit stub, or by its entry that stores the status flags
            // from the host's first, of Depth.
            Exit,
            ExitStatus,
            // Where it was, the return frames dropped, as TranslatedBlock::Probes says,
            // where the host's stack ran out: a lowered block's read of it.
            Unwind,
            // Not at all: lowered code that is no guarded access or read of the host's
            // stack does not fault.
            Nowhere
        };

        Address Instruction = 0;
        Resume How = Resume::ExitStub;
        std::uintptr_t Landing = 0;
        // Of Exit and ExitStatus: how many of the guest's stack entries the host's holds.
        std::uint8_t Depth = 0;
        // Of Unwind: how far below the sentinel's frame RSP goes.
        std::uintptr_t Below = 0;
    };

    class WatchTable;

    // Maps guest addresses to their translations, and host code back to guest addresses.
    //
    // Thread-safe; find takes no lock. Blocks are never freed, so returned references stay
    // valid, also after invalidation. The fault handler calls faultSiteAt from signal
    // context; it takes the lock only for program counters within the range of translated
    // code, which no thread faults in while holding it.
    class CodeCache
    {
    public:
        // The block at entry whose host code holds depth of the guest's floating-point
        // stack entries where it is entered. Of depth zero, it takes no lock.
        const TranslatedBlock* find(Address entry, std::uint8_t depth = 0) const;
        const TranslatedBlock* findBypass(Address entry) const;

        // Adds block unless its entry already has one of its kind and depth, which another thread translated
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

        // The guest instruction whose translation contains host address pc, if any.
        std::optional<Address> guestAddressAt(std::uintptr_t pc) const;

        // What a fault at host address pc is, if pc is in a block's translation. Called
        // from signal context, as guestAddressAt is.
        std::optional<FaultSite> faultSiteAt(std::uintptr_t pc) const;

        // Describes the blocks added from now on in a perf map at path, as profilers read
        // /tmp/perf-<pid>.map: a line per instruction, guest_<address>, with the code its
        // translation adds apart, as guest_<address>.marks for write marks and
        // guest_<address>.lookup for an indirect branch's lookup, and each block's indirect
        // entry as guest_<entry>.indirect.
        bool describeTo(const std::filesystem::path& path);

        // Whether a perf map is written.
        bool describing() const noexcept
        {
            return m_Describing.load(std::memory_order_relaxed);
        }

        // Names host code that is no block's in the perf map, such as the execution stubs.
        void describe(std::string_view name, std::uintptr_t start, std::size_t size);

        // Stops finding blocks with instruction bytes in [begin, end), so that they are translated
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

        // The block's key in m_Blocks: its entry, apart for bypass blocks and by depth.
        static std::uint64_t keyOf(Address entry, bool bypass, std::uint8_t depth) noexcept
        {
            return entry | (std::uint64_t(bypass) << 32) | (std::uint64_t(depth) << 33);
        }

        static std::uint64_t keyOf(const TranslatedBlock& block) noexcept
        {
            return keyOf(block.Entry, block.Bypass, block.StackDepth);
        }

        // The index that finds the block without the lock: none for a depth past zero,
        // which only links reach, found in m_Blocks.
        AddressMap<TranslatedBlock, &CodeCache::entryOf>* indexOf(const TranslatedBlock& block) noexcept
        {
            if (block.StackDepth != 0)
            {
                return nullptr;
            }
            return block.Bypass ? &m_BypassIndex : &m_Index;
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
        std::atomic<bool> m_Describing = false;
    };
}

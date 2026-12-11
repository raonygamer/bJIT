#pragma once

#include "bil/Block.hpp"
#include "bil/Interpreter.hpp"
#include "magnum/BlockPass.hpp"
#include "magnum/EntryCounterTable.hpp"
#include "translate/CodeCache.hpp"
#include "translate/DecodedInstruction.hpp"
#include "translate/HostFeatures.hpp"
#include "translate/RuleTable.hpp"

#include <bjit/Error.hpp>
#include <bjit/Execution.hpp>
#include <bjit/Survey.hpp>

#include <Zydis/Zydis.h>
#include <asmjit/core.h>

#include <atomic>
#include <cstdint>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace bjit
{
    class BindingTable;
    class InstructionHookTable;
    class ImageMapping;
    class WatchTable;
    class Log;
    class TranslationDump;
    struct DumpedSegment;
    struct DumpedStage;

    namespace lower
    {
        struct Lowering;
    }

    // How a block is translated.
    struct TranslationOptions
    {
        // With Magnum's rewrites.
        bool Optimize = false;
        // Again, for Magnum, in place of a translation that ran: told of as re-jitted.
        bool Again = false;
        // Counting its entries there, for Magnum to find it hot.
        std::optional<magnum::EntryCounter> Counter;
        // The guest's own code at a bound address, in place of the call to what is bound.
        bool Bypass = false;
    };

    // The x87's state where a block is entered that a lowered translation assumes: the
    // register at the stack's top and the bits of those that hold a value, as
    // ThreadContext's FPUTop and FPUTags, and its control word, as FPUControl, where that
    // is known. See docs/x87.md.
    struct X87State
    {
        std::uint32_t Top = 0;
        std::uint8_t Tags = 0;
        std::optional<std::uint16_t> Control;
    };

    // What a function does to the x87's state from where it is called to where it
    // returns: how many values more it leaves on the stack, and whether it leaves the
    // control word as it found it, no code of it writing that.
    struct X87Effect
    {
        std::int32_t Count = 0;
        bool ControlKept = true;
    };

    // Translates blocks of the guest's i386 code into the host's code with i386 semantics:
    // amd64 code (amd64/Translator.cpp) or aarch64 code (aarch64/Translator.cpp), whose comments say
    // where translated code keeps the guest's state. Either way, the host's stack holds a
    // return frame for each guest call, so that a guest return is a host return; see
    // ExecutionStubTable.
    //
    // A block ends at a control transfer: a direct one
    // leaves through a jump that BlockLinker links to the next block, an indirect one looks
    // its target up in BlockLinker's table. A block also ends before a bound address, so
    // that reaching it goes through the dispatcher. A block that counts its entries starts
    // by adding one to its counter, before its first instruction. A watched instruction's
    // translation starts with a patch point; see Recompiler::watchInstruction. A hooked
    // instruction's starts by storing its address in EIP, the next one's in HookNext and
    // where it goes on in HookResume, and jumping to the hook stub; see HookManager.
    //
    // Thread-safe: each translation assembles independently, and the runtime's allocator
    // serializes placement.
    class Translator
    {
    public:
        // based translates for based guest addressing; see ExecutionStubTable.
        // Hooked instructions' translations go to hookStub first, and lowered blocks leave
        // through leaveStub, or leaveStatusStub with the status flags in the host's; see
        // ExecutionStubTable.
        // rules are asked about each instruction; see TranslationRule.
        // optimizations are the lowering's; see LoweringOptimization.
        Translator(const ZydisDecoder& decoder, asmjit::JitRuntime& runtime, const ImageMapping& mapping, const BindingTable& bindings, const WatchTable& watches, const InstructionHookTable& instructionHooks, const RuleTable& rules, const Log& log, void* exitStub, void* exitStatusStub, void* hookStub, void* callStub, void* leaveStub, void* leaveStatusStub, bool based, LoweringOptimizations optimizations, LoweringExpansion expansion, LoweringCheck check);

        // Translates the block at entry; empty when entry is not loaded guest code.
        Result<std::optional<TranslatedBlock>> translate(Address entry, const TranslationOptions& options) const;

        // Lowers the block at entry from its bIL, the guest's own code at a bound address
        // where bypass; empty when entry is not loaded guest code. See docs/lowering.md. A
        // bound address's block is the call to what is bound, as translate's. A block the
        // lowering fails on fails here: nothing translates it in another way. Unsupported
        // where the host has no lowering; see lowers. Where survey is given, it has what
        // the lowering made of the block, as far as it got; see Recompiler::survey.
        //
        // With LoweringOptimization::Shape, where shape is given and bypass is not, the
        // translation assumes the x87 stack has that shape where it is entered, in
        // TranslatedBlock::Assumed, and checks it there: where it differs, it leaves for the
        // dispatcher at entry, having run nothing, for it to put a translation that
        // assumes nothing in its place. See docs/x87.md.
        Result<std::optional<TranslatedBlock>> lower(Address entry, bool bypass, SurveyedLowering* survey = nullptr, std::optional<X87State> shape = std::nullopt) const;

        // That lower assumes no x87 state at entry from now on. Whether it did until now.
        bool unassume(Address entry) const;

        // What the function at entry does to the x87's state: how many values more it
        // leaves on the stack where it returns than it was called with, one where it
        // returns a float there, less one where it takes one off, as the C runtime's
        // conversion to an integer does; and whether any code of it writes the control
        // word. None where that is not known. Its blocks are followed, lifted, from entry to every
        // return, through its branches and the functions it calls, up to a bound: the
        // same count everywhere, or not known. Adds to read the guest bytes it was
        // decided by, each from the first to past the last, for a translation that counts
        // on it to be invalidated with them. Kept for each function while those bytes
        // stay as they were.
        std::optional<X87Effect> x87EffectOf(Address entry, std::vector<std::pair<Address, Address>>& read) const;

        // Lifts the block at entry to bIL for the interpreter, the guest's own code at a bound
        // address where bypass; empty when entry is not loaded guest code. A hooked
        // instruction starts the block it is in, for the hooks to run before the block.
        // Where kept is given, the bIL the interpreter's form is prepared from is left there.
        Result<std::optional<TranslatedBlock>> lift(Address entry, bool bypass, bil::Block* kept = nullptr) const;

        // Adds to survey what lower made of one of a translation's segments, whose bIL was
        // code: its operations and the lowering's instructions, each from its start to its
        // end as the encoder told them.
        void surveyLowering(SurveyedLowering& survey, const bil::Block& code, const lower::Lowering& lowering, std::span<const std::uint32_t> starts, std::span<const std::uint32_t> ends) const;

        // Frees the code of a block that was never published to the cache.
        void discard(std::uintptr_t hostStart) const noexcept;

        // The instruction at address, disassembled, or empty when it is not readable.
        std::string describe(Address address) const;

        // Whether code entered at block may read an arithmetic flag before writing it, so
        // that the flags it is entered with matter. A direct call is followed into its
        // target's first block, as functions may read the flags their caller's last call
        // returned: the C runtime's sin and cos branch on a test one helper returns in ZF,
        // in the next one they call. Past a function that returns from that block without
        // writing them all, the caller's code is followed on. The flags are taken to matter
        // where a hook may see them first, and where the code cannot be seen: past an
        // indirect call other than through the kernel thunk table, calls too deep, or a
        // block that leaves other than by returning.
        bool flagsLiveAtEntry(std::span<const DecodedInstruction> block) const;
        // flagsLiveAtEntry for the block at entry; none are live where entry is bound.
        bool flagsLiveAt(Address entry) const;
        // Where the code at entry writes every status flag before it reads one, within its
        // block and calling nothing: the end of the last instruction that told it, so that
        // what invalidates those instructions invalidates what was decided by them too.
        std::optional<Address> flagsWrittenFrom(Address entry) const;

        // Whether Magnum's rewrites apply to this host's translations: amd64's only.
        static constexpr bool optimizes() noexcept
        {
            return HostFeatures::Optimizes;
        }

        // Whether this host has a lowering: amd64 only.
        static constexpr bool lowers() noexcept
        {
            return HostFeatures::Lowers;
        }

        // Records the spans of translations from now on, for a code map.
        void recordSpans() noexcept
        {
            m_RecordSpans.store(true, std::memory_order_relaxed);
        }

        // Has dump told of each translation from now on, with its spans.
        void dumpTo(TranslationDump& dump) noexcept
        {
            m_Dump.store(&dump, std::memory_order_release);
            recordSpans();
        }

        // Whether translations are dumped, for them to keep their bIL.
        bool dumping() const noexcept
        {
            return m_Dump.load(std::memory_order_relaxed) != nullptr;
        }

        // Tells the dump, if any, that the exit at host address jump was linked to target's
        // code, or left to the dispatcher where it could not be.
        void dumpLink(std::uintptr_t jump, const TranslatedBlock& target, bool linked) const;

    private:
        // Where decoding stopped: the address the block goes on at, or the undecodable
        // instruction there.
        struct BlockEnd
        {
            bjit::Address Address;
            bool Undecodable;
        };

        // A rule's instructions in a block: Count from Index.
        struct Ruling
        {
            std::uint32_t Index;
            std::uint32_t Count;
            const TranslationRule* Rule;
        };

        // A block in bIL: as lifted and after Magnum's passes, as the interpreter prepares
        // it, and how many of the decoded instructions it is.
        struct LiftedBlock
        {
            bil::Block Code;
            bil::PreparedBlock Prepared;
            // As lifted, where translations are dumped.
            std::optional<bil::Block> Unoptimized;
            std::uint32_t InstructionCount = 0;
            // How many operations it was before Magnum's passes.
            std::size_t LiftedOperationCount = 0;
            // The guest bytes past its own its code was decided by: where it leaves for,
            // whose instructions write the flags before they read them,
            // LoweringOptimization::ExitFlags.
            std::vector<std::pair<Address, Address>> Decided;
            // What the block assumes the context holds where it is entered.
            std::vector<EntryAssumption> Assumed;
            // Whether its status flags are unspecified where it is entered: it assumes
            // something, and its own instructions write every one before they read one,
            // with LoweringOptimization::Found. Its check of what it assumes may then
            // change them.
            bool EntryFlagsUnspecified = false;
        };

        // Decodes the block at entry into decoded and lifts it, the rules' bIL in place of
        // the instructions they take, with Magnum's passes over it. A hooked instruction
        // but the first ends the block before it where hookedFirst. The operations from
        // a stack's top are left as stack says.
        Result<LiftedBlock> liftBlock(Address entry, std::vector<DecodedInstruction>& decoded, bool hookedFirst, magnum::StackOperations stack = magnum::StackOperations::Expanded) const;

        // Lifts the decoded instructions, the first at entry, as liftBlock does once it
        // decoded them: up to the first that ends a bIL block. With
        // LoweringOptimization::ExitFlags, its status flags are unspecified at its end where
        // every way it leaves by goes on at code that writes them before it reads them.
        // Where shape is given, the block's reads of the stack's top and tags where it is
        // entered are of that shape, as magnum::assumeEntryState makes them, and its status
        // flags unspecified there where LiftedBlock::EntryFlagsUnspecified says so.
        Result<LiftedBlock> liftDecoded(Address entry, std::span<DecodedInstruction> decoded, magnum::StackOperations stack, std::optional<X87State> shape = std::nullopt) const;

        // The block's status flags unspecified where it is entered, first of all.
        static void unspecifyEntryFlags(bil::Block& block);

        // Before lifted's terminator, its status flags unspecified, where every way it
        // leaves by goes on at code that writes them before it reads them; and that code
        // in its Decided.
        void unspecifyExitFlags(LiftedBlock& lifted) const;

        // The bytes of the guest's code the instructions are.
        static std::size_t guestBytes(std::span<const DecodedInstruction> instructions) noexcept;

        // Asks rules about each of block's instructions, and marks those they take.
        std::vector<Ruling> rule(std::span<DecodedInstruction> block, const std::vector<RuleTable::Entry>& rules) const;

        // The translation of a bound address: on to the call stub, which runs what is bound
        // there and returns as the guest function would; see ExecutionStubTable.
        Result<std::optional<TranslatedBlock>> translateCall(Address entry) const;

        // Decodes the block at entry, up to the first instruction that always ends it, and
        // where hookedFirst, before a hooked instruction but the first.
        BlockEnd decode(Address entry, std::vector<DecodedInstruction>& decoded, bool hookedFirst = false) const;

        // Tells the dump, if any, of block, translated from instructions and segments, as
        // the lowering's stages left it in stages, its host code codeSize bytes at
        // codeStart.
        void dump(const TranslatedBlock& block, std::span<const DecodedInstruction> instructions, std::vector<DumpedSegment> segments, std::vector<DumpedStage> stages, std::uintptr_t codeStart, std::size_t codeSize, bool again) const;

        // Follows the flags through block, depth calls in, with written those already
        // written: true where one of the rest is read first, false where all are written
        // first, none where the block ends first, with written then those it wrote too.
        std::optional<bool> followFlags(std::span<const DecodedInstruction> block, ZydisAccessedFlagsMask& written, std::uint32_t depth) const;

        const ZydisDecoder& m_Decoder;
        asmjit::JitRuntime& m_Runtime;
        const ImageMapping& m_Mapping;
        const BindingTable& m_Bindings;
        const WatchTable& m_Watches;
        const InstructionHookTable& m_InstructionHooks;
        const RuleTable& m_Rules;
        const Log& m_Log;
        void* m_ExitStub;
        void* m_ExitStatusStub;
        void* m_HookStub;
        void* m_CallStub;
        void* m_LeaveStub;
        void* m_LeaveStatusStub;
        bool m_Based;
        LoweringOptimizations m_Optimizations;
        LoweringExpansion m_Expansion;
        LoweringCheck m_Check;
        HostFeatures m_Features;
        ZydisFormatter m_Formatter{};
        std::atomic<bool> m_RecordSpans = false;
        std::atomic<TranslationDump*> m_Dump = nullptr;

        // What x87EffectOf finds of a function, and the bytes it was decided by, with
        // their hash where it was found.
        struct FoundEffect
        {
            std::optional<X87Effect> Effect;
            std::vector<std::pair<Address, Address>> Read;
            std::uint64_t Hash = 0;
        };

        // x87EffectOf, followed calls deep; bounded set where the bound on calls cut it
        // short.
        std::optional<X87Effect> followX87Effect(Address entry, std::uint32_t depth, bool& bounded, std::vector<std::pair<Address, Address>>& read) const;
        // The FNV-1a hash of the guest's bytes in ranges; none where one is not readable.
        std::optional<std::uint64_t> hashOf(std::span<const std::pair<Address, Address>> ranges) const noexcept;

        // The entries whose translations assume no stack shape: see unassume.
        mutable std::mutex m_UnassumedLock;
        mutable std::unordered_set<Address> m_Unassumed;
        // What x87EffectOf found of each function.
        mutable std::mutex m_X87EffectLock;
        mutable std::unordered_map<Address, FoundEffect> m_X87Effect;
    };
}

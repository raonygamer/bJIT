#pragma once

#include "execute/StubTable.hpp"
#include "translate/CodeCache.hpp"
#include "translate/DecodedInstruction.hpp"
#include "translate/HostFeatures.hpp"
#include "translate/RuleTable.hpp"
#include <bjit/magnum/T1.hpp>

#include <bjit/Error.hpp>

#include <Zydis/Zydis.h>
#include <asmjit/core.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace bjit
{
    class Log;
}

namespace bjit::execute
{
    class BindingTable;
}

namespace bjit::xbe
{
    class Image;
}

namespace bjit::translate
{
    class InstructionHookTable;
    class WatchTable;
    class Dump;

    /// How a block is translated.
    struct Options
    {
        bool Debug = false; ///< Preserve each guest instruction and emit a debugger probe before it.
        bool T1 = false;    ///< Run Magnum guest passes.
        bool T2 = false;    ///< Apply Magnum host rewrites.
        /// The guest's own code at a bound address, in place of the call to what is bound.
        bool Bypass = false;
        /// Ahead of the guest, by execute::TranslationWorkers: told of as translated ahead.
        bool Ahead = false;
        /// The code cache's generation when the translation began, see
        /// CodeCache::GetGeneration: where given, the translator reuses what it found of the
        /// flags in called functions while the generation stays the same. None reuses nothing.
        std::optional<std::uint64_t> Generation;
    };

    /// A block's translation, assembled but not yet placed in executable memory: what
    /// Translator::Assemble makes and Translator::Place places. Execute::TranslationWorkers
    /// assemble blocks ahead of the guest, and place them only once it reaches them, so that
    /// translated code lies in the order the guest first runs it, as without workers.
    struct Assembled
    {
        /// The block, but for where its host code is: HostStart, HostSize and IndirectStart.
        Block Translation;
        std::unique_ptr<asmjit::CodeHolder> Code; ///< Its host code, not yet placed.
        std::size_t IndirectCheck = 0;            ///< Where its indirect entry's check starts in Code.
        bool BoundCall = false;                   ///< Whether it calls what is bound at its entry.
        Options From;                             ///< How it was translated.
        magnum::T1Result T1;                      ///< What Magnum T1 changed.
        std::uint64_t StashedStores = 0;          ///< The stores Magnum T2 stashed.
        std::uint64_t RebuiltLoads = 0;           ///< The loads Magnum T2 rebuilt.
        std::uint64_t MergedStackMoves = 0;       ///< The moves of ESP Magnum T2 merged.
        /// Its guest instructions after Magnum T1: kept only while translations are dumped.
        std::vector<DecodedInstruction> Decoded;
        /// Its guest instructions before Magnum T1, where T1 changed them: kept only while
        /// translations are dumped.
        std::vector<DecodedInstruction> BeforeT1;
    };

    /// Translates blocks of the guest's i386 code into the host's code with i386 semantics:
    /// x86-64 code (amd64/Translator.cpp), whose comments say where translated code keeps the
    /// guest's state. The host's stack holds a return frame for each guest call, so that a
    /// guest return is a host return; see execute::StubTable.
    ///
    /// A block may contain a call or, on AArch64, the fallthrough of a forward branch.
    /// A direct exit leaves through a jump that BlockLinker
    /// links to the next block, an indirect one looks its target up in BlockLinker's table. A
    /// block also ends before a bound address, so that reaching it goes through the dispatcher.
    /// A block that counts its entries starts by adding one to its counter, before its first
    /// instruction. A watched instruction's translation starts with a patch point; see
    /// guest::Machine::WatchInstruction. A hooked instruction's starts by storing its address
    /// in EIP, the next one's in HookNext and where it goes on in HookResume, and jumping to the
    /// hook stub; see HookManager.
    ///
    /// @note Thread-safe: each translation assembles independently, and the runtime's allocator
    ///       serializes placement.
    class Translator
    {
    public:
        /// Maximum number of guest instructions decoded into one block.
        static constexpr std::uint32_t MaxBlockInstructions = 64;

        /// Makes a translator.
        ///
        /// @param decoder Decodes the guest's code.
        /// @param runtime Places the translated code.
        /// @param image The loaded executable, whose code is translated.
        /// @param bindings The host functions bound at guest addresses, whose translation calls
        ///        them.
        /// @param watches The watched instructions, whose translations start with a patch point.
        /// @param instructionHooks The hooked instructions.
        /// @param rules The translation rules, asked about each instruction; see TranslationRule.
        /// @param log Where translation is logged.
        /// @param stubs Host transitions shared by all blocks of this machine.
        /// @param based Translates for based guest addressing; see execute::StubTable.
        Translator(const ZydisDecoder& decoder, asmjit::JitRuntime& runtime, const xbe::Image& image, const execute::BindingTable& bindings, const translate::WatchTable& watches, const translate::InstructionHookTable& instructionHooks, const translate::RuleTable& rules, const Log& log, const execute::StubTable& stubs, bool based);

        /// Translates the block at @p entry.
        ///
        /// @param entry The guest address of the block's first instruction.
        /// @param options How to translate it.
        /// @return The block, not yet in the cache; empty where @p entry is not loaded guest
        ///         code, or an error where it cannot be translated.
        Result<std::optional<Block>> Translate(guest::Address entry, const Options& options) const;

        /// Translates the block at @p entry, as Translate does, but leaves its host code to
        /// place: the most of a translation's work, which any thread may do ahead.
        ///
        /// @param entry The guest address of the block's first instruction.
        /// @param options How to translate it.
        /// @return The block assembled; empty where @p entry is not loaded guest code, or an
        ///         error where it cannot be translated.
        Result<std::optional<Assembled>> Assemble(guest::Address entry, const Options& options) const;

        /// Reconstructs the guest pass and, on request, plain host lowering into non-executable memory.
        ///
        /// @param block Cached translation to explain.
        /// @param changes Receives the stages that actually ran.
        /// @param baseline Receives plain lowering after T1 when requested. Empty on failure.
        void Inspect(const Block& block, std::vector<guest::TranslationChange>& changes, guest::TranslationView* baseline) const;

        /// Places an assembled block's host code in executable memory, and tells the log, the
        /// dump and Magnum's statistics of it.
        ///
        /// @param assembled The block, from Assemble.
        /// @return The block, not yet in the cache, or an error where it cannot be placed.
        Result<Block> Place(Assembled assembled) const;

        /// Frees the code of a block that was never published to the cache.
        ///
        /// @param hostStart The block's HostStart.
        void Discard(std::uintptr_t hostStart) const noexcept;

        /// Disassembles the instruction at @p address.
        ///
        /// @param address The instruction's guest address.
        /// @return The instruction's text, or empty where it is not readable.
        std::string Describe(guest::Address address) const;

        /// Whether code entered at @p block may read an arithmetic flag before writing it, so
        /// that the flags it is entered with matter.
        ///
        /// A direct call is followed into its target's first block, as functions may read the
        /// flags their caller's last call returned: the C runtime's sin and cos branch on a test
        /// one helper returns in ZF, in the next one they call. Past a function that returns
        /// from that block without writing them all, the caller's code is followed on. The flags
        /// are taken to matter where a hook may see them first, and where the code cannot be
        /// seen: past an indirect call other than through the kernel thunk table, calls too
        /// deep, or a block that leaves other than by returning.
        ///
        /// @param block The decoded block.
        /// @return Whether the flags are live at its entry.
        bool AreFlagsLiveAtEntry(std::span<const translate::DecodedInstruction> block) const;

        /// Records the spans of translations from now on, for a code map.
        void RecordSpans() noexcept
        {
            recordSpans.store(true, std::memory_order_relaxed);
        }

        /// Has @p dump told of each translation from now on, with its spans.
        ///
        /// @param dump The dump, which must outlive the translator's use of it.
        void DumpTo(Dump& dump) noexcept
        {
            activeDump.store(&dump, std::memory_order_release);
            RecordSpans();
        }

        /// Tells the dump, if any, that an exit was linked to a block's code, or left to the
        /// dispatcher where it could not be.
        ///
        /// @param jump The host address of the exit's jump.
        /// @param target The block it leads to.
        /// @param linked Whether it was linked.
        void DumpLink(std::uintptr_t jump, const Block& target, bool linked) const;

    private:
        /// Measures the debugger prefixes only when comparing a cached translation.
        ///
        /// @param block The selected translation.
        /// @param source Its original instructions, without instrumentation.
        /// @param changes Receives each probe alongside other recorded changes.
        void MeasureProbes(const Block& block, std::span<const DecodedInstruction> source, std::vector<guest::TranslationChange>& changes) const;

        /// Where decoding stopped: the address the block goes on at, or the undecodable
        /// instruction there.
        struct BlockEnd
        {
            bjit::guest::Address Address; ///< The guest address decoding stopped at.
            bool Undecodable;             ///< Whether the instruction there could not be decoded.
        };

        /// A rule's instructions in a block: Count from Index.
        struct Ruling
        {
            std::uint32_t Index;          ///< The index of its first instruction in the block.
            std::uint32_t Count;          ///< How many instructions it translates.
            const translate::Rule* Rule;  ///< The registered rule, null for a built-in leaf.
            const std::string* Name;      ///< Interned name retained when a rule succeeds.
            guest::Address InlineEnd = 0; ///< Exclusive end of the callee match, zero for regular rules.
#if defined(__aarch64__)
            ZydisDecodedOperand ReturnValue{}; ///< Source of an inlined MOV to EAX, unused for a bare RET.
#endif
        };

#if defined(__aarch64__)
        /// @param call Candidate direct call.
        /// @return Unbound near call destination, or zero.
        guest::Address DirectCallee(const DecodedInstruction& call) const;

        /// @param call Direct call left unclaimed by registered rules.
        /// @param rules Registrations to check at the callee.
        /// @param index Position of the call in its block.
        /// @return An unobserved getter or empty function, if any.
        std::optional<Ruling> MatchLeaf(const DecodedInstruction& call, const RuleTable::Rules& rules, std::uint32_t index) const;

        /// @param call Candidate direct call.
        /// @param rule Rule requesting substitution at this call.
        /// @param rules Registrations in priority order.
        /// @return End of the same rule's unobserved match at the target, or zero.
        guest::Address MatchCallee(const DecodedInstruction& call, const RuleTable::Entry& rule, const RuleTable::Rules& rules) const;
#endif

        /// Lowers one prepared block without publishing it.
        ///
        /// @param entry Block address.
        /// @param options Emission options.
        /// @param decoded Guest instructions after T1.
        /// @param end Continuation if the block falls through.
        /// @param rulings Rules retained by the caller for the duration of emission.
        /// @param t1 Guest pass counts.
        /// @param beforeT1 Original instructions for a requested dump.
        /// @return Unplaced host output or an encoding error.
        Result<std::optional<Assembled>> Lower(guest::Address entry, const Options& options, const std::vector<DecodedInstruction>& decoded, BlockEnd end, std::span<const Ruling> rulings, magnum::T1Result t1, std::vector<DecodedInstruction> beforeT1) const;

        /// Asks @p rules about each of @p block's instructions, and marks those they take.
        ///
        /// @param block The decoded block, whose instructions taken get Ruled set.
        /// @param rules The rules, asked in order; the first to match an instruction takes it.
        /// @param inlineCalls Allow direct calls to be taken by their target's rule.
        /// @return The instructions each rule takes, in order.
        std::vector<Ruling> ApplyRules(std::span<translate::DecodedInstruction> block, const RuleTable::Rules& rules, bool inlineCalls) const;

        /// Assembles a bound address's block: on to the call stub, which runs what is bound there and
        /// returns as the guest function would; see execute::StubTable.
        ///
        /// @param entry The bound guest address.
        /// @param options How to translate it.
        /// @return The block assembled, or an error where it cannot be encoded.
        Result<std::optional<Assembled>> AssembleCall(guest::Address entry, const Options& options) const;

        /// Decodes the block at @p entry, up to the first instruction that always ends it.
        ///
        /// @param entry The guest address of its first instruction.
        /// @param decoded Receives the decoded instructions, cleared first.
        /// @param follow Allow the host to keep a forward branch's fallthrough inline.
        /// @return Where decoding stopped.
        BlockEnd Decode(guest::Address entry, std::vector<translate::DecodedInstruction>& decoded, bool follow) const;

        /// Tells the dump, if any, of a translated block.
        ///
        /// @param block The block.
        /// @param instructions The guest instructions it was translated from, after Magnum T1.
        /// @param beforeT1 The guest's own instructions, where Magnum T1 changed them; else
        ///        empty.
        /// @param codeStart Where its host code starts, the indirect entry included.
        /// @param codeSize The size of its host code, in bytes.
        void DumpBlock(const Block& block, std::span<const translate::DecodedInstruction> instructions, std::span<const translate::DecodedInstruction> beforeT1, std::uintptr_t codeStart, std::size_t codeSize) const;

        /// Follows the flags through @p block, @p depth calls in.
        ///
        /// @param block The decoded block.
        /// @param written The flags already written; on return, those the block wrote too.
        /// @param depth How many calls in the block is.
        /// @return True where one of the flags not yet written is read first, false where all
        ///         are written first, none where the block ends first.
        std::optional<bool> FollowFlags(std::span<const translate::DecodedInstruction> block, ZydisAccessedFlagsMask& written, std::uint32_t depth) const;

        /// Follows the flags through the block at @p entry, @p depth calls in, decoding it
        /// one instruction at a time and only as far as it takes to know: what FollowFlags
        /// would tell of the block Decode makes of @p entry, without decoding it all.
        ///
        /// @param entry The guest address of the block.
        /// @param written The flags already written; on return, those the block wrote too.
        /// @param depth How many calls in the block is.
        /// @param returns Set to whether the block ends at a return, where it ends first.
        /// @return As FollowFlags.
        std::optional<bool> FollowFlagsAt(guest::Address entry, ZydisAccessedFlagsMask& written, std::uint32_t depth, bool& returns) const;

        /// FollowFlagsAt's walk itself, which FollowFlagsAt remembers the result of.
        ///
        /// @param entry The guest address of the block.
        /// @param written The flags already written; on return, those the block wrote too.
        /// @param depth How many calls in the block is.
        /// @param returns Set to whether the block ends at a return, where it ends first.
        /// @return As FollowFlags.
        std::optional<bool> WalkFlagsAt(guest::Address entry, ZydisAccessedFlagsMask& written, std::uint32_t depth, bool& returns) const;

        /// Starts a translation on this thread: FollowFlagsAt reuses the walks it remembers
        /// where @p generation is the one they were made in, and remembers none where it is
        /// none.
        ///
        /// @param generation Options::Generation.
        void BeginWalks(std::optional<std::uint64_t> generation) const;

        /// Follows the flags through one instruction, @p depth calls in: the step FollowFlags
        /// and FollowFlagsAt take at each instruction.
        ///
        /// @param instruction The instruction.
        /// @param operands Its operands, which only a call's are read of.
        /// @param address Its guest address.
        /// @param barrier Whether host code may see the state before it, see
        ///        translate::DecodedInstruction::IsBarrier.
        /// @param written The flags already written; on return, those it wrote too.
        /// @param depth How many calls in it is.
        /// @return True where it, or a function it calls, reads one of the flags not yet
        ///         written first, false where all are written by its end, none where neither.
        std::optional<bool> FollowInstruction(const ZydisDecodedInstruction& instruction, const ZydisDecodedOperand* operands, guest::Address address, bool barrier, ZydisAccessedFlagsMask& written, std::uint32_t depth) const;

        const ZydisDecoder& decoder;                             ///< Decodes the guest's code.
        asmjit::JitRuntime& runtime;                             ///< Places the translated code.
        const xbe::Image& image;                                 ///< The loaded executable.
        const execute::BindingTable& bindings;                   ///< The host functions bound at guest addresses.
        const translate::WatchTable& watches;                    ///< The watched instructions.
        const translate::InstructionHookTable& instructionHooks; ///< The hooked instructions.
        const translate::RuleTable& ruleTable;                   ///< The translation rules.
        const Log& log;                                          ///< Where translation is logged.
        const execute::StubTable& stubs;                         ///< Shared host transitions.
        bool based;                                              ///< Whether guest addressing is based.
        HostFeatures features;                                   ///< What the host's processor has.
        /// Tells this translator's remembered walks from another's, see BeginWalks.
        const std::uint64_t identity;
        ZydisFormatter formatter{};              ///< Formats instructions for Describe.
        std::atomic<bool> recordSpans = false;   ///< Whether translations record their spans.
        std::atomic<Dump*> activeDump = nullptr; ///< The dump told of translations, if any.
    };
}

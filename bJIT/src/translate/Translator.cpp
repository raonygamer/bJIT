#include "translate/Translator.hpp"

#include "execute/BindingTable.hpp"
#include "magnum/Counters.hpp"
#include "support/Log.hpp"
#include "translate/BlockLinker.hpp"
#include "translate/BlockRuleContext.hpp"
#include "translate/Dump.hpp"
#include "translate/InstructionHookTable.hpp"
#include "translate/RuleTable.hpp"
#include "translate/WatchTable.hpp"
#include "xbe/Image.hpp"
#include <bjit/magnum/T1.hpp>

#if defined(__aarch64__)
#include "translate/aarch64/Branches.hpp"
#endif

#include <bjit/guest/Memory.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <format>
#include <span>
#include <unordered_map>
#include <vector>

/// @file
/// What translation does whatever the host: decoding blocks and following the flags through
/// them. Each host backend emits the resulting block.

namespace bjit::translate
{
    namespace
    {
        using namespace asmjit;
        using guest::TranslationStage;

        /// The block's instructions, decoded, reused by each thread's translations.
        thread_local std::vector<translate::DecodedInstruction> Decoded;

        /// @param instruction Guest instruction synthesized by Magnum.
        /// @return Replacement in Intel syntax, with targets relative to its original address.
        std::string ReplacementText(const DecodedInstruction& instruction)
        {
            ZydisFormatter formatter;
            ZydisFormatterInit(&formatter, ZYDIS_FORMATTER_STYLE_INTEL);
            char text[256];
            if (ZYAN_SUCCESS(ZydisFormatterFormatInstruction(&formatter, &instruction.Instruction, instruction.Operands.data(), instruction.Instruction.operand_count_visible, text, sizeof(text), instruction.Address, nullptr)))
            {
                return text;
            }
            return {};
        }

        /// How many calls deep the flags are followed before they are taken to matter.
        constexpr std::uint32_t MaxFollowedCalls = 3;

        /// Gives each translator the identity its remembered walks are kept under.
        std::atomic<std::uint64_t> NextIdentity = 1;

        /// What a walk into a called function found, see Translator::FollowFlagsAt.
        struct FlagWalk
        {
            std::optional<bool> Live;       ///< What it returned.
            ZydisAccessedFlagsMask Written; ///< The flags written by its end.
            bool Returns;                   ///< Whether its block ends at a return.
        };

        /// The walks a thread remembers, for one translator and one code cache generation:
        /// a function called from many blocks is walked once, not once for each.
        struct FlagWalks
        {
            std::uint64_t Owner = 0;      ///< The translator's identity; zero, none.
            std::uint64_t Generation = 0; ///< The code cache generation they hold for.
            bool Active = false;          ///< Whether the translation in progress uses them.
            /// By the walk's entry, the flags written before it, and its depth.
            std::unordered_map<std::uint64_t, FlagWalk> Results;
        };

        /// The most walks a thread remembers: past it, it starts over.
        constexpr std::size_t MaxRememberedWalks = 1u << 16;

        /// This thread's remembered walks.
        thread_local FlagWalks Walks;

        /// How many instructions of a block a rule may translate, as it asked for @p count.
        ///
        /// @param block The decoded block.
        /// @param index The index of the rule's first instruction.
        /// @param count How many the rule asked for.
        /// @return @p count, or zero where it breaks Rule::Match's terms: past the
        ///         block, across a barrier or a call, or past an instruction that ends the block.
        std::uint32_t GetRuledCount(std::span<const translate::DecodedInstruction> block, std::uint32_t index, std::uint32_t count)
        {
            if (count == 0 || count > block.size() - index)
            {
                return 0;
            }
            for (std::uint32_t i = index; i < index + count; i++)
            {
                const translate::DecodedInstruction& decoded = block[i];
                if ((i != index && decoded.IsBarrier()) || decoded.Instruction.meta.category == ZYDIS_CATEGORY_CALL || (i + 1 != index + count && EndsBlock(decoded.Instruction)))
                {
                    return 0;
                }
            }
            return count;
        }
    }

    Translator::Translator(const ZydisDecoder& sharedDecoder, asmjit::JitRuntime& codeRuntime, const xbe::Image& loadedImage, const execute::BindingTable& bindingTable, const translate::WatchTable& watchTable, const translate::InstructionHookTable& hookTable, const translate::RuleTable& rules, const Log& logSink, const execute::StubTable& stubTable, bool isBased) :
        decoder(sharedDecoder),
        runtime(codeRuntime),
        image(loadedImage),
        bindings(bindingTable),
        watches(watchTable),
        instructionHooks(hookTable),
        ruleTable(rules),
        log(logSink),
        stubs(stubTable),
        based(isBased),
        features(HostFeatures::Detect()),
        identity(NextIdentity.fetch_add(1, std::memory_order_relaxed))
    {
        ZydisFormatterInit(&formatter, ZYDIS_FORMATTER_STYLE_INTEL);
    }

    Translator::BlockEnd Translator::Decode(guest::Address entry, std::vector<translate::DecodedInstruction>& decoded, [[maybe_unused]] bool follow) const
    {
        std::uint32_t count = 0;
        bool undecodable = false;
        guest::Address address = entry;
#if defined(__aarch64__)
        constexpr auto unlimited = std::uint64_t{ 1 } << 32;
        std::uint64_t limit = unlimited;
        bool firstBranch = false;
#endif
        while (count < MaxBlockInstructions)
        {
            const std::size_t readable = image.GetReadableBytes(address);
            if (readable == 0 || (count != 0 && bindings.Contains(address)))
            {
                break;
            }
            // DecodeFull initializes the instruction and all operand slots.
            // Reuse live entries from the last block to avoid zeroing them twice.
            auto& instruction = count < decoded.size() ? decoded[count] : decoded.emplace_back();
            instruction.Ruled = false;
            instruction.Rewritten = false;
            instruction.Address = address;
            instruction.Watched = watches.Contains(address);
            instruction.Hooked = instructionHooks.Contains(address);
            if (!ZYAN_SUCCESS(ZydisDecoderDecodeFull(&decoder, guest::ToPointer<const void>(address), std::min<std::size_t>(readable, ZYDIS_MAX_INSTRUCTION_LENGTH), &instruction.Instruction, instruction.Operands.data())))
            {
                undecodable = true;
                break;
            }
            ++count;
            address += instruction.Instruction.length;
#if defined(__aarch64__)
            // Keep the common fallthrough in this block. Stop at the first join
            // or back edge so loops still pass through interruptible links.
            if (address >= limit)
            {
                // A conditional assignment can continue straight through
                // the join. Never cross an earlier outstanding target.
                if (!firstBranch || (!aarch64::SkipsAssignment(decoded[count - 2], instruction) && !aarch64::SkipsFloatAdd(decoded[count - 2], instruction)))
                    break;
                limit = unlimited;
            }
            if (follow && count > 1 && instruction.Instruction.meta.category == ZYDIS_CATEGORY_COND_BR)
            {
                const auto& target = instruction.Operands[0];
                if (target.type == ZYDIS_OPERAND_TYPE_IMMEDIATE && target.imm.is_relative && target.imm.value.s > 0 && aarch64::BranchSource(std::span(decoded).first(count)))
                {
                    firstBranch = limit == unlimited;
                    limit = std::min(limit, std::uint64_t(address) + target.imm.value.s);
                    continue;
                }
            }
#endif
            // A call's return lands back in the block, see BlockBuilder::Call.
            if (EndsBlock(instruction.Instruction) && instruction.Instruction.meta.category != ZYDIS_CATEGORY_CALL)
            {
                break;
            }
        }
        decoded.resize(count);
        return { address, undecodable };
    }

    void Translator::DumpBlock(const Block& block, std::span<const translate::DecodedInstruction> instructions, std::span<const translate::DecodedInstruction> beforeT1, std::uintptr_t codeStart, std::size_t codeSize) const
    {
        Dump* dump = activeDump.load(std::memory_order_acquire);
        if (!dump)
        {
            return;
        }
        DumpedBlock dumped{ .Entry = block.Entry, .CodeStart = codeStart, .HostStart = block.HostStart, .Code = {}, .Instructions = block.Instructions, .Spans = block.Spans, .Guest = {}, .BeforeT1 = {} };
        const auto* code = reinterpret_cast<const std::uint8_t*>(codeStart);
        dumped.Code.assign(code, code + codeSize);
        const auto list = [](std::span<const translate::DecodedInstruction> from, std::vector<DumpedInstruction>& to)
        {
            to.reserve(from.size());
            for (const translate::DecodedInstruction& instruction : from)
            {
                DumpedInstruction& guest = to.emplace_back();
                guest.Address = instruction.Address;
                guest.Rewritten = instruction.Rewritten;
                if (instruction.Rewritten)
                {
                    guest.Length = static_cast<std::uint8_t>(magnum::Encode(instruction, guest.Bytes));
                }
                else
                {
                    guest.Length = instruction.Instruction.length;
                    std::copy_n(guest::ToPointer<const std::uint8_t>(instruction.Address), guest.Length, guest.Bytes.begin());
                }
            }
        };
        list(instructions, dumped.Guest);
        list(beforeT1, dumped.BeforeT1);
        dump->Submit(std::move(dumped));
    }

    void Translator::DumpLink(std::uintptr_t jump, const Block& target, bool linked) const
    {
        if (Dump* dump = activeDump.load(std::memory_order_acquire))
        {
            dump->Submit(DumpedLink{ .Jump = jump, .Target = target.Entry, .TargetHostStart = target.HostStart, .Linked = linked });
        }
    }

    bool Translator::AreFlagsLiveAtEntry(std::span<const translate::DecodedInstruction> block) const
    {
        ZydisAccessedFlagsMask written = 0;
        return FollowFlags(block, written, 0).value_or(true);
    }

    std::optional<bool> Translator::FollowFlags(std::span<const translate::DecodedInstruction> block, ZydisAccessedFlagsMask& written, std::uint32_t depth) const
    {
        for (const translate::DecodedInstruction& decoded : block)
        {
            if (const std::optional<bool> live = FollowInstruction(decoded.Instruction, decoded.Operands.data(), decoded.Address, decoded.IsBarrier(), written, depth))
            {
                return live;
            }
            if (decoded.Instruction.meta.category == ZYDIS_CATEGORY_COND_BR)
                return std::nullopt;
        }
        return std::nullopt;
    }

    void Translator::BeginWalks(std::optional<std::uint64_t> generation) const
    {
        Walks.Active = generation.has_value();
        if (generation && (Walks.Owner != identity || Walks.Generation != *generation))
        {
            Walks.Results.clear();
            Walks.Owner = identity;
            Walks.Generation = *generation;
        }
    }

    std::optional<bool> Translator::FollowFlagsAt(guest::Address entry, ZydisAccessedFlagsMask& written, std::uint32_t depth, bool& returns) const
    {
        if (!Walks.Active)
        {
            return WalkFlagsAt(entry, written, depth, returns);
        }
        const std::uint64_t key = entry | (std::uint64_t(written & ArithmeticFlags) << 32) | (std::uint64_t(depth) << 56);
        if (const auto found = Walks.Results.find(key); found != Walks.Results.end())
        {
            written = found->second.Written;
            returns = found->second.Returns;
            return found->second.Live;
        }
        const std::optional<bool> live = WalkFlagsAt(entry, written, depth, returns);
        if (Walks.Results.size() == MaxRememberedWalks)
        {
            Walks.Results.clear();
        }
        Walks.Results.emplace(key, FlagWalk{ .Live = live, .Written = written, .Returns = returns });
        return live;
    }

    std::optional<bool> Translator::WalkFlagsAt(guest::Address entry, ZydisAccessedFlagsMask& written, std::uint32_t depth, bool& returns) const
    {
        // As Decode would end the block, an instruction at a time.
        returns = false;
        guest::Address address = entry;
        for (std::uint32_t count = 0;; count++)
        {
            const std::size_t readable = image.GetReadableBytes(address);
            if (count == MaxBlockInstructions || readable == 0 || (count != 0 && bindings.Contains(address)))
            {
                return std::nullopt;
            }
            ZydisDecoderContext context;
            ZydisDecodedInstruction instruction;
            if (!ZYAN_SUCCESS(ZydisDecoderDecodeInstruction(&decoder, &context, guest::ToPointer<const void>(address), std::min<std::size_t>(readable, ZYDIS_MAX_INSTRUCTION_LENGTH), &instruction)))
            {
                return std::nullopt;
            }
            // Only a call's operands are read.
            std::array<ZydisDecodedOperand, ZYDIS_MAX_OPERAND_COUNT> operands;
            if (instruction.meta.category == ZYDIS_CATEGORY_CALL && !ZYAN_SUCCESS(ZydisDecoderDecodeOperands(&decoder, &context, &instruction, operands.data(), instruction.operand_count)))
            {
                return std::nullopt;
            }
            const bool barrier = watches.Contains(address) || instructionHooks.Contains(address);
            if (const std::optional<bool> live = FollowInstruction(instruction, operands.data(), address, barrier, written, depth))
            {
                return live;
            }
            address += instruction.length;
            if (EndsBlock(instruction) && instruction.meta.category != ZYDIS_CATEGORY_CALL)
            {
                returns = instruction.meta.category == ZYDIS_CATEGORY_RET;
                return std::nullopt;
            }
        }
    }

    std::optional<bool> Translator::FollowInstruction(const ZydisDecodedInstruction& instruction, const ZydisDecodedOperand* operands, guest::Address address, bool barrier, ZydisAccessedFlagsMask& written, std::uint32_t depth) const
    {
        const ZydisAccessedFlags* flags = instruction.cpu_flags;
        if (barrier || flags == nullptr || (flags->tested & ArithmeticFlags & ~written) != 0)
        {
            return true;
        }
        if (instruction.meta.category == ZYDIS_CATEGORY_CALL)
        {
            ZyanU64 target = 0;
            const ZydisDecodedOperand& called = operands[0];
            // A call through the kernel thunk table calls what its slot is bound to.
            if (called.type == ZYDIS_OPERAND_TYPE_MEMORY && called.mem.base == ZYDIS_REGISTER_NONE && called.mem.index == ZYDIS_REGISTER_NONE && called.mem.segment == ZYDIS_REGISTER_DS && image.IsKernelImportSlot(static_cast<guest::Address>(called.mem.disp.value)))
            {
                if (bindings.Contains(guest::Load<std::uint32_t>(static_cast<guest::Address>(called.mem.disp.value))))
                {
                    return std::nullopt;
                }
                return true;
            }
            if (called.type != ZYDIS_OPERAND_TYPE_IMMEDIATE || !ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(&instruction, &called, address, &target)))
            {
                return true;
            }
            // A call to the next instruction only pushes its address, and what is bound
            // returns with the flags it was called with; past either, the caller's own
            // code goes on.
            const guest::Address next = address + instruction.length;
            if (target == next || bindings.Contains(static_cast<guest::Address>(target)))
            {
                return std::nullopt;
            }
            if (depth == MaxFollowedCalls)
            {
                return true;
            }
            bool returns = false;
            if (const std::optional<bool> live = FollowFlagsAt(static_cast<guest::Address>(target), written, depth + 1, returns))
            {
                return live;
            }
            // Past a function that may not have written the flags, only where it returns
            // from its first block does the caller's code go on with them.
            if (!returns)
            {
                return true;
            }
            return std::nullopt;
        }
        written |= (flags->modified | flags->set_0 | flags->set_1 | flags->undefined) & ArithmeticFlags;
        if (written == ArithmeticFlags)
        {
            return false;
        }
        return std::nullopt;
    }

    void Translator::Discard(std::uintptr_t hostStart) const noexcept
    {
        runtime.release(reinterpret_cast<void*>(hostStart - IndirectEntrySize));
    }

    std::string Translator::Describe(guest::Address address) const
    {
        const std::size_t readable = image.GetReadableBytes(address);
        ZydisDecodedInstruction instruction;
        ZydisDecodedOperand operands[ZYDIS_MAX_OPERAND_COUNT];
        if (readable == 0 || !ZYAN_SUCCESS(ZydisDecoderDecodeFull(&decoder, guest::ToPointer<const void>(address), std::min<std::size_t>(readable, ZYDIS_MAX_INSTRUCTION_LENGTH), &instruction, operands)))
        {
            return {};
        }
        char text[256];
        if (!ZYAN_SUCCESS(ZydisFormatterFormatInstruction(&formatter, &instruction, operands, instruction.operand_count_visible, text, sizeof(text), address, nullptr)))
        {
            return {};
        }
        return text;
    }

#if defined(__aarch64__)
    guest::Address Translator::DirectCallee(const DecodedInstruction& call) const
    {
        const auto& operand = call.Operands[0];
        if (call.IsBarrier() || call.Instruction.mnemonic != ZYDIS_MNEMONIC_CALL || call.Instruction.operand_width != 32 ||
            call.Instruction.meta.branch_type != ZYDIS_BRANCH_TYPE_NEAR || operand.type != ZYDIS_OPERAND_TYPE_IMMEDIATE || !operand.imm.is_relative)
            return 0;
        const auto target = call.GetNextAddress() + std::uint32_t(operand.imm.value.s);
        return bindings.Contains(target) ? 0 : target;
    }

    std::optional<Translator::Ruling> Translator::MatchLeaf(const DecodedInstruction& call, const RuleTable::Rules& rules, std::uint32_t index) const
    {
        const auto target = DirectCallee(call);
        if (!target || call.Instruction.address_width != 32)
            return {};
        // Screen out long functions before asking the decoder or the rules.
        // The longest unprefixed MOV here is seven bytes including its SIB.
        const auto size = std::min<std::size_t>(image.GetReadableBytes(target), 8);
        if (!size)
            return {};
        const auto bytes = std::span(guest::ToPointer<const std::uint8_t>(target), size);
        if (bytes[0] != 0xC3 && ((bytes[0] != 0x8B && bytes[0] != 0xA1 && bytes[0] != 0xB8) || !std::ranges::contains(bytes, 0xC3)))
            return {};

        thread_local std::vector<DecodedInstruction> leaf;
        Decode(target, leaf, false);
        if (leaf.empty() || leaf.size() > 2 || leaf.back().Instruction.opcode != 0xC3 || leaf.back().Instruction.length != 1)
            return {};
        Ruling result{ index, 1, nullptr, nullptr, leaf.back().GetNextAddress() };
        if (leaf.size() == 2)
        {
            const auto& move = leaf.front();
            if (move.Instruction.mnemonic != ZYDIS_MNEMONIC_MOV || move.Operands[0].type != ZYDIS_OPERAND_TYPE_REGISTER ||
                move.Operands[0].reg.value != ZYDIS_REGISTER_EAX)
                return {};
            result.ReturnValue = move.Operands[1];
            auto& src = result.ReturnValue;
            if (src.type == ZYDIS_OPERAND_TYPE_REGISTER && src.reg.value == ZYDIS_REGISTER_ESP)
                return {};
            // ESP in the caller still points one word above the return PC.
            if (src.type == ZYDIS_OPERAND_TYPE_MEMORY && src.mem.base == ZYDIS_REGISTER_ESP)
                src.mem.disp.value -= 4;
        }
        for (std::uint32_t i = 0; i < leaf.size(); ++i)
        {
            if (leaf[i].IsBarrier())
                return {};
            const BlockRuleContext context(leaf, i, based, *this);
            for (const auto& entry : rules)
                if (entry.Enabled && entry.Rule->Match(context))
                    return {};
        }
        return result;
    }

    guest::Address Translator::MatchCallee(const DecodedInstruction& call, const RuleTable::Entry& rule, const RuleTable::Rules& rules) const
    {
        const auto target = DirectCallee(call);
        if (!target)
            return 0;

        // Decode independently of the caller. An interior binding terminates
        // decoding and GetRuledCount rejects hooks and watches after entry.
        thread_local std::vector<DecodedInstruction> callee;
        Decode(target, callee, true);
        if (callee.empty() || callee.front().IsBarrier())
            return 0;
        const BlockRuleContext context(callee, 0, based, *this);
        for (const auto& candidate : rules)
        {
            if (!candidate.Enabled)
                continue;
            const auto count = GetRuledCount(callee, 0, candidate.Rule->Match(context));
            if (count)
                return &candidate == &rule ? callee[count - 1].GetNextAddress() : 0;
            if (&candidate == &rule)
                break;
        }
        return 0;
    }
#endif

    std::vector<Translator::Ruling> Translator::ApplyRules(std::span<translate::DecodedInstruction> block, const RuleTable::Rules& rules, [[maybe_unused]] bool inlineCalls) const
    {
        std::vector<Ruling> rulings;
        for (std::uint32_t index = 0; index < block.size(); index++)
        {
            if (rules.empty() && block[index].Instruction.mnemonic != ZYDIS_MNEMONIC_CALL)
                continue;
            const translate::BlockRuleContext context(block, index, based, *this);
            for (const translate::RuleTable::Entry& entry : rules)
            {
                if (!entry.Enabled)
                {
                    continue;
                }
                const auto request = entry.Rule->Match(context);
                guest::Address inlineEnd = 0;
#if defined(__aarch64__)
                if (inlineCalls && request == Rule::InlineCall)
                    inlineEnd = MatchCallee(block[index], entry, rules);
#endif
                const std::uint32_t count = inlineEnd ? 1 : GetRuledCount(block, index, request);
                if (count == 0)
                {
                    continue;
                }
                rulings.push_back({ index, count, entry.Rule.get(), entry.Name, inlineEnd });
                for (std::uint32_t i = index; i < index + count; i++)
                {
                    block[i].Ruled = true;
                }
                log.Print(LogCategory::Translation, "Translate 0x{:08X}: rule {} takes {} instructions", block[index].Address, entry.Rule->GetName(), count);
                index += count - 1;
                break;
            }
#if defined(__aarch64__)
            auto& call = block[index];
            if (inlineCalls && !call.Ruled && call.Instruction.mnemonic == ZYDIS_MNEMONIC_CALL)
            {
                if (auto leaf = MatchLeaf(call, rules, index))
                {
                    call.Ruled = true;
                    rulings.push_back(*leaf);
                }
            }
#endif
        }
        return rulings;
    }

    Result<std::optional<Block>> Translator::Translate(guest::Address entry, const Options& options) const
    {
        Result<std::optional<Assembled>> assembled = Assemble(entry, options);
        if (!assembled)
        {
            return std::unexpected(std::move(assembled.error()));
        }
        if (!*assembled)
        {
            return std::nullopt;
        }
        return Place(std::move(**assembled));
    }

    Result<std::optional<Assembled>> Translator::Assemble(guest::Address entry, const Options& options) const
    {
        if (!options.Bypass && bindings.Contains(entry))
        {
            return AssembleCall(entry, options);
        }
        if (image.GetReadableBytes(entry) == 0)
        {
            return std::nullopt;
        }
        BeginWalks(options.Generation);
        std::vector<translate::DecodedInstruction>& decoded = Decoded;
        const BlockEnd end = Decode(entry, decoded, options.T2 && !options.Debug);
        // The rules take their instructions before anything is planned, so that the plans
        // leave those to them.
        const translate::RuleTable::Reading reading(ruleTable);
        std::vector<Ruling> rulings;
        bool match = !reading.GetRules().empty();
#if defined(__aarch64__)
        match |= options.T2;
#endif
        if (!options.Debug && match)
        {
            rulings = ApplyRules(decoded, reading.GetRules(), options.T2);
        }
        // Magnum T1: the block's i386 rewritten into better i386. The rules' instructions are
        // frozen, but those before them may change in number, so the rulings are found
        // again by address.
        magnum::T1Result t1;
        std::vector<DecodedInstruction> beforeT1;
        if (options.T1 && !magnum::GetT1Passes().empty())
        {
            if (activeDump.load(std::memory_order_relaxed))
            {
                beforeT1 = decoded;
            }
            std::vector<guest::Address> ruledAt;
            ruledAt.reserve(rulings.size());
            for (const Ruling& ruling : rulings)
            {
                ruledAt.push_back(decoded[ruling.Index].Address);
            }
            t1 = magnum::RunT1(decoded, magnum::GetT1Passes());
            std::uint32_t from = 0;
            for (std::size_t i = 0; i < rulings.size(); i++)
            {
                while (decoded[from].Address != ruledAt[i])
                {
                    from++;
                }
                rulings[i].Index = from;
            }
            if (t1.Changes == 0)
            {
                beforeT1.clear();
            }
        }
        return Lower(entry, options, decoded, end, rulings, std::move(t1), std::move(beforeT1));
    }

    void Translator::Inspect(const Block& block, std::vector<guest::TranslationChange>& changes, guest::TranslationView* baseline) const
    {
        static_assert(MaxBlockInstructions * ZYDIS_MAX_INSTRUCTION_LENGTH <= UINT16_MAX);
        changes.reserve(block.Changes.size());
        bool rewritten = false;
        for (const auto& mark : block.Changes)
        {
            rewritten |= mark.Stage == TranslationStage::T1;
            changes.push_back({ mark.Stage, mark.First, mark.Last(), mark.Name ? *mark.Name : std::string{}, mark.HostBytes });
        }
        if (!rewritten && !baseline)
        {
            return;
        }

        // A private decode also works while the caller is inside a translation callback.
        std::vector<DecodedInstruction> source;
        const auto end = Decode(block.Entry, source, block.T2 && !block.Debug);
        if (source.empty())
        {
            return;
        }
        for (auto& instruction : source)
        {
            instruction.Hooked = false;
            instruction.Watched = false;
        }
        if (rewritten)
        {
            auto optimized = source;
            magnum::RunT1(optimized, magnum::GetT1Passes());
            // Only accept changes present in the original emission. Never ask a mod to
            // match or emit again, even when it is still installed.
            for (auto& change : changes)
            {
                if (change.Stage != TranslationStage::T1)
                {
                    continue;
                }
                const auto replacement = std::ranges::find(optimized, change.First, &DecodedInstruction::Address);
                const auto input = std::ranges::find(source, change.First, &DecodedInstruction::Address);
                if (replacement == optimized.end() || !replacement->Rewritten || input == source.end())
                {
                    return;
                }
                change.Detail = ReplacementText(*replacement);
                *input = *replacement;
            }
        }
        if (!baseline)
        {
            return;
        }
        if (block.Debug)
        {
            MeasureProbes(block, source, changes);
        }
        BeginWalks(std::nullopt);
        auto plain = Lower(block.Entry, {}, source, end, {}, {}, {});
        if (!plain || !*plain)
        {
            return;
        }
        // Resolve the private buffer as if it occupied the selected block's address.
        // This only adjusts displacements. No JIT allocation, linking or publication.
        auto& code = *(**plain).Code;
        if (code.flatten() != asmjit::Error::kOk || code.resolve_cross_section_fixups() != asmjit::Error::kOk ||
            code.relocate_to_base(block.HostStart - IndirectEntrySize) != asmjit::Error::kOk)
        {
            return;
        }
        const auto* section = code.text_section();
        const auto bytes = (**plain).Translation.InstructionBytes;
        if (section->buffer_size() < IndirectEntrySize + bytes)
        {
            return;
        }
        baseline->Host = block.HostStart;
        baseline->Code.assign(section->data() + IndirectEntrySize, section->data() + IndirectEntrySize + bytes);
        baseline->Instructions = std::move((**plain).Translation.Instructions);
        baseline->T1 = block.T1;
    }

    Result<Block> Translator::Place(Assembled assembled) const
    {
        Block& block = assembled.Translation;
        const guest::Address entry = block.Entry;
        const Options& options = assembled.From;
        CodeHolder& code = *assembled.Code;
        void* host = nullptr;
        if (asmjit::Error error = runtime._add(&host, &code); error != asmjit::Error::kOk)
        {
            return Fail(ErrorCode::OutOfMemory, std::format("cannot place the translation of {:#x}: AsmJit error {}", entry, std::uint32_t(error)));
        }
        block.HostStart = reinterpret_cast<std::uintptr_t>(host) + IndirectEntrySize;
        block.IndirectStart = reinterpret_cast<std::uintptr_t>(host) + assembled.IndirectCheck;
        block.HostSize = code.code_size() - IndirectEntrySize;
        const char* stage = options.Ahead ? "Translate ahead" : "Translate";
        if (assembled.BoundCall)
        {
            log.Print(LogCategory::Translation, "{} 0x{:08X} → {:#x}, the call of a bound function", stage, entry, block.HostStart);
            return std::move(block);
        }
        const magnum::T1Result& t1 = assembled.T1;
        const std::uint64_t stashed = assembled.StashedStores;
        const std::uint64_t rebuilt = assembled.RebuiltLoads;
        const std::uint64_t merged = assembled.MergedStackMoves;
        log.Print(LogCategory::Translation, "{} 0x{:08X} → {:#x}, {} instructions, {} bytes", stage, entry, block.HostStart, block.Instructions.size(), block.HostSize);
        if (t1.Changes != 0 && log.IsEnabled(LogCategory::Optimization))
        {
            std::string passes;
            for (const auto& [name, changes] : t1.ByPass)
            {
                passes += std::format("{}{} {}", passes.empty() ? "" : ", ", name, changes);
            }
            log.Print(LogCategory::Optimization, "Magnum T1 0x{:08X}: {} instructions changed in {} rounds ({})", entry, t1.Changes, t1.Rounds, passes);
        }
        if (stashed != 0 || rebuilt != 0 || merged != 0)
        {
            log.Print(LogCategory::Optimization, "Magnum T2 0x{:08X}: stores stashed {}, loads rebuilt {}, stack moves merged {}", entry, stashed, rebuilt, merged);
        }
        magnum::CountRewrites(t1.Changes, stashed, rebuilt, merged);
        if (!assembled.Decoded.empty())
        {
            DumpBlock(block, assembled.Decoded, assembled.BeforeT1, reinterpret_cast<std::uintptr_t>(host), code.code_size());
        }
        return std::move(block);
    }

}

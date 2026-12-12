#include "translate/Translator.hpp"

#include "execute/BindingTable.hpp"
#include "magnum/T1.hpp"
#include "support/Log.hpp"
#include "translate/BlockLinker.hpp"
#include "translate/BlockRuleContext.hpp"
#include "translate/Dump.hpp"
#include "translate/InstructionHookTable.hpp"
#include "translate/RuleTable.hpp"
#include "translate/WatchTable.hpp"
#include "xbe/Image.hpp"

#include <bjit/guest/Memory.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <format>
#include <span>
#include <vector>

/// @file
/// What translation does whatever the host: decoding blocks and following the flags through
/// them. Emitting their code is amd64/Translator.cpp's.

namespace bjit::translate
{
    namespace
    {
        /// The most instructions a block is decoded to.
        constexpr std::uint32_t MaxBlockInstructions = 64;
        /// How many calls deep the flags are followed before they are taken to matter.
        constexpr std::uint32_t MaxFollowedCalls = 3;

        /// The first blocks of the functions the flags are followed into, one for each call
        /// deep.
        thread_local std::array<std::vector<translate::DecodedInstruction>, MaxFollowedCalls> Callees;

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

    Translator::Translator(const ZydisDecoder& sharedDecoder, asmjit::JitRuntime& codeRuntime, const xbe::Image& loadedImage, const execute::BindingTable& bindingTable, const translate::WatchTable& watchTable, const translate::InstructionHookTable& hookTable, const translate::RuleTable& rules, const Log& logSink, void* exitStubAddress, void* hookStubAddress, void* callStubAddress, bool isBased) :
        decoder(sharedDecoder),
        runtime(codeRuntime),
        image(loadedImage),
        bindings(bindingTable),
        watches(watchTable),
        instructionHooks(hookTable),
        ruleTable(rules),
        log(logSink),
        exitStub(exitStubAddress),
        hookStub(hookStubAddress),
        callStub(callStubAddress),
        based(isBased),
        features(HostFeatures::Detect())
    {
        ZydisFormatterInit(&formatter, ZYDIS_FORMATTER_STYLE_INTEL);
    }

    Translator::BlockEnd Translator::Decode(guest::Address entry, std::vector<translate::DecodedInstruction>& decoded) const
    {
        decoded.clear();
        guest::Address address = entry;
        for (std::uint32_t count = 0;; count++)
        {
            const std::size_t readable = image.GetReadableBytes(address);
            if (count == MaxBlockInstructions || readable == 0 || (count != 0 && bindings.Contains(address)))
            {
                return { address, false };
            }
            translate::DecodedInstruction& instruction = decoded.emplace_back();
            instruction.Address = address;
            instruction.Watched = watches.Contains(address);
            instruction.Hooked = instructionHooks.Contains(address);
            if (!ZYAN_SUCCESS(ZydisDecoderDecodeFull(&decoder, guest::ToPointer<const void>(address), std::min<std::size_t>(readable, ZYDIS_MAX_INSTRUCTION_LENGTH), &instruction.Instruction, instruction.Operands.data())))
            {
                decoded.pop_back();
                return { address, true };
            }
            address += instruction.Instruction.length;
            // A call's return lands back in the block, see BlockBuilder::Call.
            if (EndsBlock(instruction.Instruction) && instruction.Instruction.meta.category != ZYDIS_CATEGORY_CALL)
            {
                return { address, false };
            }
        }
    }

    void Translator::DumpBlock(const Block& block, std::span<const translate::DecodedInstruction> instructions, std::span<const translate::DecodedInstruction> beforeT1, std::uintptr_t codeStart, std::size_t codeSize, bool again) const
    {
        Dump* dump = activeDump.load(std::memory_order_acquire);
        if (!dump)
        {
            return;
        }
        DumpedBlock dumped{ .Entry = block.Entry, .CodeStart = codeStart, .HostStart = block.HostStart, .Code = {}, .Instructions = block.Instructions, .Spans = block.Spans, .Guest = {}, .BeforeT1 = {}, .Again = again };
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

    bool Translator::AreFlagsLiveAt(guest::Address entry) const
    {
        // What is bound is the kernel's or the host's, which reads none of the guest's
        // flags, and which the guest, as on the console, cannot count on to keep them.
        if (bindings.Contains(entry))
        {
            return false;
        }
        thread_local std::vector<translate::DecodedInstruction> DecodedBlock;
        static_cast<void>(Decode(entry, DecodedBlock));
        return AreFlagsLiveAtEntry(DecodedBlock);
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
            const ZydisAccessedFlags* flags = decoded.Instruction.cpu_flags;
            if (decoded.IsBarrier() || flags == nullptr || (flags->tested & ArithmeticFlags & ~written) != 0)
            {
                return true;
            }
            if (decoded.Instruction.meta.category == ZYDIS_CATEGORY_CALL)
            {
                ZyanU64 target = 0;
                const ZydisDecodedOperand& called = decoded.Operands[0];
                // A call through the kernel thunk table calls what its slot is bound to.
                if (called.type == ZYDIS_OPERAND_TYPE_MEMORY && called.mem.base == ZYDIS_REGISTER_NONE && called.mem.index == ZYDIS_REGISTER_NONE && called.mem.segment == ZYDIS_REGISTER_DS && image.IsKernelImportSlot(static_cast<guest::Address>(called.mem.disp.value)))
                {
                    if (bindings.Contains(guest::Load<std::uint32_t>(static_cast<guest::Address>(called.mem.disp.value))))
                    {
                        continue;
                    }
                    return true;
                }
                if (called.type != ZYDIS_OPERAND_TYPE_IMMEDIATE || !ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(&decoded.Instruction, &called, decoded.Address, &target)))
                {
                    return true;
                }
                // A call to the next instruction only pushes its address, and what is bound
                // returns with the flags it was called with; past either, the caller's own
                // code goes on.
                const guest::Address next = decoded.Address + decoded.Instruction.length;
                if (target == next || bindings.Contains(static_cast<guest::Address>(target)))
                {
                    continue;
                }
                if (depth == MaxFollowedCalls)
                {
                    return true;
                }
                std::vector<translate::DecodedInstruction>& callee = Callees[depth];
                static_cast<void>(Decode(static_cast<guest::Address>(target), callee));
                if (const std::optional<bool> live = FollowFlags(callee, written, depth + 1))
                {
                    return live;
                }
                // Past a function that may not have written the flags, only where it
                // returns from its first block does the caller's code go on with them.
                if (callee.empty() || callee.back().Instruction.meta.category != ZYDIS_CATEGORY_RET)
                {
                    return true;
                }
                continue;
            }
            written |= (flags->modified | flags->set_0 | flags->set_1 | flags->undefined) & ArithmeticFlags;
            if (written == ArithmeticFlags)
            {
                return false;
            }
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

    std::vector<Translator::Ruling> Translator::ApplyRules(std::span<translate::DecodedInstruction> block, const std::vector<translate::RuleTable::Entry>& rules) const
    {
        std::vector<Ruling> rulings;
        for (std::uint32_t index = 0; index < block.size(); index++)
        {
            const translate::BlockRuleContext context(block, index, based, *this);
            for (const translate::RuleTable::Entry& entry : rules)
            {
                const std::uint32_t count = GetRuledCount(block, index, entry.Rule->Match(context));
                if (count == 0)
                {
                    continue;
                }
                rulings.push_back({ index, count, entry.Rule.get() });
                for (std::uint32_t i = index; i < index + count; i++)
                {
                    block[i].Ruled = true;
                }
                log.print(LogCategory::Translation, "Translate 0x{:08X}: rule {} takes {} instructions", block[index].Address, entry.Rule->GetName(), count);
                index += count - 1;
                break;
            }
        }
        return rulings;
    }
}

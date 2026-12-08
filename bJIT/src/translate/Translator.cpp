#include "translate/Translator.hpp"

#include "bil/Interpreter.hpp"
#include "bil/Printer.hpp"
#include "execute/BindingTable.hpp"
#include "lift/i386/Lifter.hpp"
#include "lift/i386/TitleLayout.hpp"
#include "support/Log.hpp"
#include "translate/BlockLinker.hpp"
#include "translate/InstructionHookTable.hpp"
#include "translate/WatchTable.hpp"
#include "xbe/ImageMapping.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <format>
#include <span>
#include <vector>

// What translation does whatever the host: decoding blocks and following the flags through
// them. Emitting their code is the host's: amd64/Translator.cpp or aarch64/Translator.cpp.
namespace bjit
{
    namespace
    {
        constexpr std::uint32_t s_MaxBlockInstructions = 64;
        // How many calls deep the flags are followed before they are taken to matter.
        constexpr std::uint32_t MaxFollowedCalls = 3;

        // The first blocks of the functions the flags are followed into, one for each call
        // deep.
        thread_local std::array<std::vector<DecodedInstruction>, MaxFollowedCalls> s_Callees;

        std::atomic<bool> s_LoweringForced = false;
    }

    void Translator::forceLowering(bool forced) noexcept
    {
        s_LoweringForced.store(forced, std::memory_order_relaxed);
    }

    bool Translator::loweringForced() noexcept
    {
        return s_LoweringForced.load(std::memory_order_relaxed);
    }

    Translator::Translator(const ZydisDecoder& decoder, asmjit::JitRuntime& runtime, const ImageMapping& mapping, const BindingTable& bindings, const WatchTable& watches, const InstructionHookTable& instructionHooks, const RuleTable& rules, const Log& log, void* exitStub, void* hookStub, void* callStub, bool based) :
        m_Decoder(decoder),
        m_Runtime(runtime),
        m_Mapping(mapping),
        m_Bindings(bindings),
        m_Watches(watches),
        m_InstructionHooks(instructionHooks),
        m_Rules(rules),
        m_Log(log),
        m_ExitStub(exitStub),
        m_HookStub(hookStub),
        m_CallStub(callStub),
        m_Based(based),
        m_Features(HostFeatures::detect())
    {
        ZydisFormatterInit(&m_Formatter, ZYDIS_FORMATTER_STYLE_INTEL);
    }

    Translator::BlockEnd Translator::decode(Address entry, std::vector<DecodedInstruction>& decoded, bool hookedFirst) const
    {
        decoded.clear();
        Address address = entry;
        for (std::uint32_t count = 0;; count++)
        {
            const std::size_t readable = m_Mapping.readableBytes(address);
            if (count == s_MaxBlockInstructions || readable == 0 || (count != 0 && (m_Bindings.contains(address) || (hookedFirst && m_InstructionHooks.contains(address)))))
            {
                return { address, false };
            }
            DecodedInstruction& instruction = decoded.emplace_back();
            instruction.Address = address;
            instruction.Watched = m_Watches.contains(address);
            instruction.Hooked = m_InstructionHooks.contains(address);
            if (!ZYAN_SUCCESS(ZydisDecoderDecodeFull(&m_Decoder, toPointer<const void>(address), std::min<std::size_t>(readable, ZYDIS_MAX_INSTRUCTION_LENGTH), &instruction.Instruction, instruction.Operands.data())))
            {
                decoded.pop_back();
                return { address, true };
            }
            address += instruction.Instruction.length;
            // A call's return lands back in the block, see BlockBuilder::call.
            if (endsBlock(instruction.Instruction) && instruction.Instruction.meta.category != ZYDIS_CATEGORY_CALL)
            {
                return { address, false };
            }
        }
    }

    bool Translator::flagsLiveAtEntry(std::span<const DecodedInstruction> block) const
    {
        ZydisAccessedFlagsMask written = 0;
        return followFlags(block, written, 0).value_or(true);
    }

    std::optional<bool> Translator::followFlags(std::span<const DecodedInstruction> block, ZydisAccessedFlagsMask& written, std::uint32_t depth) const
    {
        for (const DecodedInstruction& decoded : block)
        {
            const ZydisAccessedFlags* flags = decoded.Instruction.cpu_flags;
            if (decoded.barrier() || flags == nullptr || (flags->tested & ArithmeticFlags & ~written) != 0)
            {
                return true;
            }
            if (decoded.Instruction.meta.category == ZYDIS_CATEGORY_CALL)
            {
                ZyanU64 target = 0;
                if (decoded.Operands[0].type != ZYDIS_OPERAND_TYPE_IMMEDIATE || !ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(&decoded.Instruction, &decoded.Operands[0], decoded.Address, &target)))
                {
                    return true;
                }
                // A call to the next instruction only pushes its address, and what is bound
                // returns with the flags it was called with; past either, the caller's own
                // code goes on.
                const Address next = decoded.Address + decoded.Instruction.length;
                if (target == next || m_Bindings.contains(static_cast<Address>(target)))
                {
                    continue;
                }
                if (depth == MaxFollowedCalls)
                {
                    return true;
                }
                std::vector<DecodedInstruction>& callee = s_Callees[depth];
                static_cast<void>(decode(static_cast<Address>(target), callee));
                if (const std::optional<bool> live = followFlags(callee, written, depth + 1))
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

    Result<std::optional<TranslatedBlock>> Translator::lift(Address entry, bool bypass) const
    {
        if (m_Mapping.readableBytes(entry) == 0)
        {
            return std::nullopt;
        }
        thread_local std::vector<DecodedInstruction> s_Lifted;
        std::vector<DecodedInstruction>& decoded = s_Lifted;
        static_cast<void>(decode(entry, decoded, true));
        bil::Block block{ .Layout = &lift::titleLayout(), .Start = entry, .Ops = {} };
        lift::Lifter lifter(block);
        std::uint32_t count = 0;
        if (decoded.empty())
        {
            lifter.undecodable(entry);
        }
        else
        {
            count = lifter.lift(decoded);
        }
        auto prepared = bil::Interpreter::prepare(block);
        if (!prepared)
        {
            return fail(ErrorCode::Unsupported, std::format("cannot interpret the block at {:#x}: {}\n{}", entry, prepared.error().Message, bil::print(block)));
        }
        TranslatedBlock lifted{ .Entry = entry, .HostStart = 0, .HostSize = 0, .IndirectStart = 0, .Instructions = {}, .Spans = {}, .ReturnChecks = {}, .PatchPoints = {}, .CounterSlot = {}, .Bypass = bypass, .Interpreted = {} };
        lifted.Instructions.reserve(std::max<std::uint32_t>(count, 1));
        for (std::uint32_t i = 0; i < count; i++)
        {
            lifted.Instructions.emplace_back(0, decoded[i].Address);
        }
        if (count == 0)
        {
            lifted.Instructions.emplace_back(0, entry);
        }
        lifted.Interpreted = InterpretedBlock{ .Code = std::move(*prepared), .FirstNext = count != 0 ? decoded[0].next() : entry };
        m_Log.print(LogCategory::Translation, "lifted 0x{:08X}: {} instructions, {} ops", entry, count, block.Ops.size());
        return lifted;
    }

    void Translator::discard(std::uintptr_t hostStart) const noexcept
    {
        m_Runtime.release(reinterpret_cast<void*>(hostStart - IndirectEntrySize));
    }

    std::string Translator::describe(Address address) const
    {
        const std::size_t readable = m_Mapping.readableBytes(address);
        ZydisDecodedInstruction instruction;
        ZydisDecodedOperand operands[ZYDIS_MAX_OPERAND_COUNT];
        if (readable == 0 || !ZYAN_SUCCESS(ZydisDecoderDecodeFull(&m_Decoder, toPointer<const void>(address), std::min<std::size_t>(readable, ZYDIS_MAX_INSTRUCTION_LENGTH), &instruction, operands)))
        {
            return {};
        }
        char text[256];
        if (!ZYAN_SUCCESS(ZydisFormatterFormatInstruction(&m_Formatter, &instruction, operands, instruction.operand_count_visible, text, sizeof(text), address, nullptr)))
        {
            return {};
        }
        return text;
    }
}

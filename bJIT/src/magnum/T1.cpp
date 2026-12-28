#include <bjit/magnum/T1.hpp>

#include "magnum/MaskedStackLoad.hpp"
#include "translate/DecodedInstruction.hpp"

#include <algorithm>
#include <cassert>

namespace bjit::magnum
{
    namespace
    {
        /// The frozen instructions of a block, in order: what a pass must leave as it found.
        ///
        /// @param block The block.
        /// @return Each frozen instruction's address and mnemonic.
        [[maybe_unused]] std::vector<std::pair<guest::Address, ZydisMnemonic>> GetFrozen(std::span<const translate::DecodedInstruction> block)
        {
            std::vector<std::pair<guest::Address, ZydisMnemonic>> frozen;
            for (const translate::DecodedInstruction& instruction : block)
            {
                if (IsFrozen(instruction))
                {
                    frozen.emplace_back(instruction.Address, instruction.Instruction.mnemonic);
                }
            }
            return frozen;
        }
    }

    std::span<const GuestPass* const> GetT1Passes() noexcept
    {
        static const MaskedStackLoad Narrow;
        static const GuestPass* const Passes[] = { &Narrow };
        return Passes;
    }

    T1Result RunT1(std::vector<translate::DecodedInstruction>& block, std::span<const GuestPass* const> passes)
    {
        T1Result result;
        if (passes.empty())
        {
            return result;
        }
        while (result.Rounds < MaxT1Rounds)
        {
            result.Rounds++;
            std::uint32_t changed = 0;
            for (const GuestPass* pass : passes)
            {
#ifndef NDEBUG
                const auto frozen = GetFrozen(block);
#endif
                const std::uint32_t changes = pass->Run(block);
                // A pass that breaks the terms breaks the guest: say so where it happens.
                assert(GetFrozen(block) == frozen && "a Magnum T1 pass changed a frozen instruction");
                if (changes == 0)
                {
                    continue;
                }
                changed += changes;
                const auto counted = std::ranges::find(result.ByPass, pass->GetName(), &std::pair<std::string_view, std::uint32_t>::first);
                if (counted != result.ByPass.end())
                {
                    counted->second += changes;
                }
                else
                {
                    result.ByPass.emplace_back(pass->GetName(), changes);
                }
            }
            if (changed == 0)
            {
                break;
            }
            result.Changes += changed;
        }
        return result;
    }

    bool IsFrozen(const translate::DecodedInstruction& instruction) noexcept
    {
        return instruction.IsBarrier() || instruction.Ruled || translate::EndsBlock(instruction.Instruction);
    }

    std::optional<translate::DecodedInstruction> MakeInstruction(guest::Address address, std::uint8_t guestLength, const ZydisEncoderRequest& request)
    {
        std::uint8_t bytes[ZYDIS_MAX_INSTRUCTION_LENGTH];
        ZyanUSize length = sizeof(bytes);
        if (request.machine_mode != ZYDIS_MACHINE_MODE_LEGACY_32 || !ZYAN_SUCCESS(ZydisEncoderEncodeInstruction(&request, bytes, &length)))
        {
            return std::nullopt;
        }
        ZydisDecoder decoder;
        ZydisDecoderInit(&decoder, ZYDIS_MACHINE_MODE_LEGACY_32, ZYDIS_STACK_WIDTH_32);
        translate::DecodedInstruction made;
        if (!ZYAN_SUCCESS(ZydisDecoderDecodeFull(&decoder, bytes, length, &made.Instruction, made.Operands.data())) || made.Instruction.length != length)
        {
            return std::nullopt;
        }
        made.Address = address;
        made.Instruction.length = guestLength;
        made.Rewritten = true;
        return made;
    }

    std::size_t Encode(const translate::DecodedInstruction& instruction, std::span<std::uint8_t, ZYDIS_MAX_INSTRUCTION_LENGTH> bytes) noexcept
    {
        ZydisEncoderRequest request;
        if (!ZYAN_SUCCESS(ZydisEncoderDecodedInstructionToEncoderRequest(&instruction.Instruction, instruction.Operands.data(), instruction.Instruction.operand_count_visible, &request)))
        {
            return 0;
        }
        ZyanUSize length = bytes.size();
        if (!ZYAN_SUCCESS(ZydisEncoderEncodeInstruction(&request, bytes.data(), &length)))
        {
            return 0;
        }
        return length;
    }
}

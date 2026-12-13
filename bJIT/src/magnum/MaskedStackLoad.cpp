#include "magnum/MaskedStackLoad.hpp"

namespace bjit::magnum
{
    std::string_view MaskedStackLoad::GetName() const noexcept
    {
        return "masked stack load";
    }

    std::uint32_t MaskedStackLoad::Run(std::vector<translate::DecodedInstruction>& block) const
    {
        std::uint32_t changes = 0;
        for (std::size_t i = 1; i < block.size(); ++i)
        {
            const auto& mask = block[i];
            auto& load = block[i - 1];
            if (mask.Instruction.mnemonic != ZYDIS_MNEMONIC_AND || load.Instruction.mnemonic != ZYDIS_MNEMONIC_MOV || IsFrozen(load) || IsFrozen(mask))
            {
                continue;
            }
            const auto& target = load.Operands[0];
            const auto& argument = load.Operands[1];
            if (target.type != ZYDIS_OPERAND_TYPE_REGISTER || target.reg.value < ZYDIS_REGISTER_EAX || target.reg.value > ZYDIS_REGISTER_EDI || target.reg.value == ZYDIS_REGISTER_ESP ||
                argument.type != ZYDIS_OPERAND_TYPE_MEMORY || argument.size != 32 || argument.mem.segment != ZYDIS_REGISTER_SS || argument.mem.base != ZYDIS_REGISTER_ESP ||
                argument.mem.index != ZYDIS_REGISTER_NONE || argument.mem.disp.value <= 0 || argument.mem.disp.value % 4 != 0)
            {
                continue;
            }
            if (mask.Operands[0].type != ZYDIS_OPERAND_TYPE_REGISTER || mask.Operands[0].reg.value != target.reg.value ||
                mask.Operands[1].type != ZYDIS_OPERAND_TYPE_IMMEDIATE || mask.Operands[1].imm.value.u > 0xFFFF)
            {
                continue;
            }
            ZydisEncoderRequest request{};
            if (!ZYAN_SUCCESS(ZydisEncoderDecodedInstructionToEncoderRequest(&load.Instruction, load.Operands.data(), load.Instruction.operand_count_visible, &request)))
            {
                continue;
            }
            request.mnemonic = ZYDIS_MNEMONIC_MOVZX;
            request.operands[1].mem.size = 2;
            if (const auto replacement = MakeInstruction(load.Address, load.Instruction.length, request))
            {
                load = *replacement;
                ++changes;
            }
        }
        return changes;
    }
}

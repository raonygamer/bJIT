#include "translate/amd64/Encoding.hpp"

namespace bjit::amd64translation
{
    void renameStackPointer(ZydisEncoderRequest& encoderRequest)
    {
        for (std::uint8_t i = 0; i < encoderRequest.operand_count; i++)
        {
            ZydisEncoderOperand& operand = encoderRequest.operands[i];
            if (operand.type == ZYDIS_OPERAND_TYPE_REGISTER && operand.reg.value == ZYDIS_REGISTER_ESP)
            {
                operand.reg.value = ZYDIS_REGISTER_R9D;
            }
            else if (operand.type == ZYDIS_OPERAND_TYPE_REGISTER && operand.reg.value == ZYDIS_REGISTER_SP)
            {
                operand.reg.value = ZYDIS_REGISTER_R9W;
            }
            else if (operand.type == ZYDIS_OPERAND_TYPE_MEMORY && operand.mem.base == ZYDIS_REGISTER_ESP)
            {
                operand.mem.base = ZYDIS_REGISTER_R9D;
            }
        }
    }

    ZydisEncoderOperand registerOperand(ZydisRegister reg)
    {
        ZydisEncoderOperand operand{};
        operand.type = ZYDIS_OPERAND_TYPE_REGISTER;
        operand.reg.value = reg;
        return operand;
    }

    ZydisEncoderOperand immediateOperand(std::int64_t value)
    {
        ZydisEncoderOperand operand{};
        operand.type = ZYDIS_OPERAND_TYPE_IMMEDIATE;
        operand.imm.s = value;
        return operand;
    }

    ZydisEncoderRequest request(ZydisMnemonic mnemonic, std::initializer_list<ZydisEncoderOperand> operands)
    {
        ZydisEncoderRequest result{};
        result.machine_mode = ZYDIS_MACHINE_MODE_LONG_64;
        result.mnemonic = mnemonic;
        for (const ZydisEncoderOperand& operand : operands)
        {
            result.operands[result.operand_count++] = operand;
        }
        return result;
    }
}

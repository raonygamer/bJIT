#include "translate/amd64/EmittedInstruction.hpp"

#include "translate/amd64/X87Translation.hpp"

#include <Zydis/Zydis.h>

#include <algorithm>

namespace bjit::amd64translation
{
    using namespace asmjit;

    bool isX87OrMMX(InstId id, std::span<const Operand> operands) noexcept
    {
        const InstId real = id & static_cast<InstId>(InstIdParts::kRealId);
        // asmjit's ids are in the mnemonics' order, and from F2XM1 to FYL2XP1 are the
        // x87's, FEMMS, FXSAVE and FXRSTOR: its FPU flag marks only the forms that name an
        // x87 register. MMX's flag is also on MOVD and MOVQ, which have SSE forms: MMX's
        // are held to their operands, EMMS to its id.
        const bool named = (real >= x86::Inst::kIdF2xm1 && real <= x86::Inst::kIdFyl2xp1) || real == x86::Inst::kIdEmms;
        return named || std::ranges::any_of(operands, [](const Operand& operand)
        {
            return operand.is_reg(RegType::kX86_St) || operand.is_reg(RegType::kX86_Mm);
        });
    }

    namespace
    {
        const ZydisDecoder& decoder() noexcept
        {
            static const ZydisDecoder Decoder = []
            {
                ZydisDecoder made;
                ZydisDecoderInit(&made, ZYDIS_MACHINE_MODE_LONG_64, ZYDIS_STACK_WIDTH_64);
                return made;
            }();
            return Decoder;
        }

        // The instruction at the start of bytes, decoded: its length, or none where it is
        // the x87's or MMX's or no instruction.
        std::optional<std::size_t> allowedLength(std::span<const std::uint8_t> bytes) noexcept
        {
            ZydisDecodedInstruction instruction;
            ZydisDecodedOperand operands[ZYDIS_MAX_OPERAND_COUNT];
            if (!ZYAN_SUCCESS(ZydisDecoderDecodeFull(&decoder(), bytes.data(), bytes.size(), &instruction, operands)))
            {
                return std::nullopt;
            }
            if (isX87(instruction) || isMMX(instruction, operands) || instruction.meta.isa_set == ZYDIS_ISA_SET_FXSAVE || instruction.meta.isa_set == ZYDIS_ISA_SET_FXSAVE64)
            {
                return std::nullopt;
            }
            return instruction.length;
        }
    }

    bool isX87OrMMX(std::span<const std::uint8_t> bytes) noexcept
    {
        return !allowedLength(bytes).has_value();
    }

    std::optional<std::size_t> firstX87OrMMX(std::span<const std::uint8_t> code) noexcept
    {
        std::size_t offset = 0;
        while (offset < code.size())
        {
            const std::optional<std::size_t> length = allowedLength(code.subspan(offset));
            if (!length)
            {
                return offset;
            }
            offset += *length;
        }
        return std::nullopt;
    }
}

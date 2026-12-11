#include "translate/amd64/X87Translation.hpp"

#include "execute/ThreadContext.hpp"

// MMX as SSE2 on the context's MM, through XMM9 and XMM10, instruction by instruction as the
// lifter defines it (lift/i386/Vector.cpp): the integer operations on 64 bits are SSE2's on
// the low half of a register whose high half they leave out. Nothing here changes the flags.
namespace bjit::amd64translation
{
    using namespace asmjit;

    namespace
    {
        constexpr x86::Gp Context = x86::r15;
        constexpr x86::Vec ST0 = x86::xmm8;

        x86::Mem field(std::size_t offset, std::uint32_t size)
        {
            return x86::ptr(Context, static_cast<std::int32_t>(offset), size);
        }

        x86::Mem mm(ZydisRegister reg, std::uint32_t size = 8, std::uint32_t offset = 0)
        {
            return field(offsetof(ThreadContext, MM) + static_cast<std::size_t>(reg - ZYDIS_REGISTER_MM0) * 8 + offset, size);
        }

        bool isMM(const ZydisDecodedOperand& operand)
        {
            return operand.type == ZYDIS_OPERAND_TYPE_REGISTER && ZydisRegisterGetClass(operand.reg.value) == ZYDIS_REGCLASS_MMX;
        }

        bool isGPR32(ZydisRegister reg)
        {
            return reg >= ZYDIS_REGISTER_EAX && reg <= ZYDIS_REGISTER_EDI;
        }

        x86::Vec guestXMM(ZydisRegister reg)
        {
            return x86::xmm(static_cast<std::uint32_t>(reg - ZYDIS_REGISTER_XMM0));
        }

        // How an instruction is translated.
        enum class Form : std::uint8_t
        {
            // dest operation= source, lane by lane.
            Lanes,
            // PUNPCKH: the low halves' interleaving's high half is that of their high halves.
            UnpackHigh,
            // dest's lanes then source's, narrowed.
            Pack,
            // By an immediate, or by the 64-bit count in a register or memory.
            Shift,
            Shuffle,
            Extract,
            Insert,
            Move,
            MoveDoubleword,
            ToSingles,
            ToIntegers,
            Empty
        };

        struct Translation
        {
            Form Kind;
            InstId Id = x86::Inst::kIdNone;
        };

        std::optional<Translation> translationOf(ZydisMnemonic mnemonic)
        {
            namespace Inst = x86::Inst;
            switch (mnemonic)
            {
            case ZYDIS_MNEMONIC_PADDB:
                return Translation{ Form::Lanes, Inst::kIdPaddb };
            case ZYDIS_MNEMONIC_PADDW:
                return Translation{ Form::Lanes, Inst::kIdPaddw };
            case ZYDIS_MNEMONIC_PADDD:
                return Translation{ Form::Lanes, Inst::kIdPaddd };
            case ZYDIS_MNEMONIC_PADDQ:
                return Translation{ Form::Lanes, Inst::kIdPaddq };
            case ZYDIS_MNEMONIC_PADDSB:
                return Translation{ Form::Lanes, Inst::kIdPaddsb };
            case ZYDIS_MNEMONIC_PADDSW:
                return Translation{ Form::Lanes, Inst::kIdPaddsw };
            case ZYDIS_MNEMONIC_PADDUSB:
                return Translation{ Form::Lanes, Inst::kIdPaddusb };
            case ZYDIS_MNEMONIC_PADDUSW:
                return Translation{ Form::Lanes, Inst::kIdPaddusw };
            case ZYDIS_MNEMONIC_PSUBB:
                return Translation{ Form::Lanes, Inst::kIdPsubb };
            case ZYDIS_MNEMONIC_PSUBW:
                return Translation{ Form::Lanes, Inst::kIdPsubw };
            case ZYDIS_MNEMONIC_PSUBD:
                return Translation{ Form::Lanes, Inst::kIdPsubd };
            case ZYDIS_MNEMONIC_PSUBQ:
                return Translation{ Form::Lanes, Inst::kIdPsubq };
            case ZYDIS_MNEMONIC_PSUBSB:
                return Translation{ Form::Lanes, Inst::kIdPsubsb };
            case ZYDIS_MNEMONIC_PSUBSW:
                return Translation{ Form::Lanes, Inst::kIdPsubsw };
            case ZYDIS_MNEMONIC_PSUBUSB:
                return Translation{ Form::Lanes, Inst::kIdPsubusb };
            case ZYDIS_MNEMONIC_PSUBUSW:
                return Translation{ Form::Lanes, Inst::kIdPsubusw };
            case ZYDIS_MNEMONIC_PMULLW:
                return Translation{ Form::Lanes, Inst::kIdPmullw };
            case ZYDIS_MNEMONIC_PMULHW:
                return Translation{ Form::Lanes, Inst::kIdPmulhw };
            case ZYDIS_MNEMONIC_PMULHUW:
                return Translation{ Form::Lanes, Inst::kIdPmulhuw };
            case ZYDIS_MNEMONIC_PMADDWD:
                return Translation{ Form::Lanes, Inst::kIdPmaddwd };
            case ZYDIS_MNEMONIC_PSADBW:
                return Translation{ Form::Lanes, Inst::kIdPsadbw };
            case ZYDIS_MNEMONIC_PAVGB:
                return Translation{ Form::Lanes, Inst::kIdPavgb };
            case ZYDIS_MNEMONIC_PAVGW:
                return Translation{ Form::Lanes, Inst::kIdPavgw };
            case ZYDIS_MNEMONIC_PMAXUB:
                return Translation{ Form::Lanes, Inst::kIdPmaxub };
            case ZYDIS_MNEMONIC_PMINUB:
                return Translation{ Form::Lanes, Inst::kIdPminub };
            case ZYDIS_MNEMONIC_PMAXSW:
                return Translation{ Form::Lanes, Inst::kIdPmaxsw };
            case ZYDIS_MNEMONIC_PMINSW:
                return Translation{ Form::Lanes, Inst::kIdPminsw };
            case ZYDIS_MNEMONIC_PCMPEQB:
                return Translation{ Form::Lanes, Inst::kIdPcmpeqb };
            case ZYDIS_MNEMONIC_PCMPEQW:
                return Translation{ Form::Lanes, Inst::kIdPcmpeqw };
            case ZYDIS_MNEMONIC_PCMPEQD:
                return Translation{ Form::Lanes, Inst::kIdPcmpeqd };
            case ZYDIS_MNEMONIC_PCMPGTB:
                return Translation{ Form::Lanes, Inst::kIdPcmpgtb };
            case ZYDIS_MNEMONIC_PCMPGTW:
                return Translation{ Form::Lanes, Inst::kIdPcmpgtw };
            case ZYDIS_MNEMONIC_PCMPGTD:
                return Translation{ Form::Lanes, Inst::kIdPcmpgtd };
            case ZYDIS_MNEMONIC_PAND:
                return Translation{ Form::Lanes, Inst::kIdPand };
            case ZYDIS_MNEMONIC_POR:
                return Translation{ Form::Lanes, Inst::kIdPor };
            case ZYDIS_MNEMONIC_PXOR:
                return Translation{ Form::Lanes, Inst::kIdPxor };
            case ZYDIS_MNEMONIC_PANDN:
                return Translation{ Form::Lanes, Inst::kIdPandn };
            case ZYDIS_MNEMONIC_PUNPCKLBW:
                return Translation{ Form::Lanes, Inst::kIdPunpcklbw };
            case ZYDIS_MNEMONIC_PUNPCKLWD:
                return Translation{ Form::Lanes, Inst::kIdPunpcklwd };
            case ZYDIS_MNEMONIC_PUNPCKLDQ:
                return Translation{ Form::Lanes, Inst::kIdPunpckldq };
            case ZYDIS_MNEMONIC_PUNPCKHBW:
                return Translation{ Form::UnpackHigh, Inst::kIdPunpcklbw };
            case ZYDIS_MNEMONIC_PUNPCKHWD:
                return Translation{ Form::UnpackHigh, Inst::kIdPunpcklwd };
            case ZYDIS_MNEMONIC_PUNPCKHDQ:
                return Translation{ Form::UnpackHigh, Inst::kIdPunpckldq };
            case ZYDIS_MNEMONIC_PACKSSWB:
                return Translation{ Form::Pack, Inst::kIdPacksswb };
            case ZYDIS_MNEMONIC_PACKUSWB:
                return Translation{ Form::Pack, Inst::kIdPackuswb };
            case ZYDIS_MNEMONIC_PACKSSDW:
                return Translation{ Form::Pack, Inst::kIdPackssdw };
            case ZYDIS_MNEMONIC_PSLLW:
                return Translation{ Form::Shift, Inst::kIdPsllw };
            case ZYDIS_MNEMONIC_PSLLD:
                return Translation{ Form::Shift, Inst::kIdPslld };
            case ZYDIS_MNEMONIC_PSLLQ:
                return Translation{ Form::Shift, Inst::kIdPsllq };
            case ZYDIS_MNEMONIC_PSRLW:
                return Translation{ Form::Shift, Inst::kIdPsrlw };
            case ZYDIS_MNEMONIC_PSRLD:
                return Translation{ Form::Shift, Inst::kIdPsrld };
            case ZYDIS_MNEMONIC_PSRLQ:
                return Translation{ Form::Shift, Inst::kIdPsrlq };
            case ZYDIS_MNEMONIC_PSRAW:
                return Translation{ Form::Shift, Inst::kIdPsraw };
            case ZYDIS_MNEMONIC_PSRAD:
                return Translation{ Form::Shift, Inst::kIdPsrad };
            case ZYDIS_MNEMONIC_PSHUFW:
                return Translation{ Form::Shuffle };
            case ZYDIS_MNEMONIC_PEXTRW:
                return Translation{ Form::Extract };
            case ZYDIS_MNEMONIC_PINSRW:
                return Translation{ Form::Insert };
            case ZYDIS_MNEMONIC_MOVQ:
            case ZYDIS_MNEMONIC_MOVNTQ:
                return Translation{ Form::Move };
            case ZYDIS_MNEMONIC_MOVD:
                return Translation{ Form::MoveDoubleword };
            case ZYDIS_MNEMONIC_CVTPI2PS:
                return Translation{ Form::ToSingles };
            case ZYDIS_MNEMONIC_CVTPS2PI:
                return Translation{ Form::ToIntegers, Inst::kIdCvtps2dq };
            case ZYDIS_MNEMONIC_CVTTPS2PI:
                return Translation{ Form::ToIntegers, Inst::kIdCvttps2dq };
            case ZYDIS_MNEMONIC_EMMS:
                return Translation{ Form::Empty };
            default:
                return std::nullopt;
            }
        }
    }

    bool isMMX(const ZydisDecodedInstruction& instruction, const ZydisDecodedOperand* operands)
    {
        if (instruction.mnemonic == ZYDIS_MNEMONIC_EMMS)
        {
            return true;
        }
        for (std::uint8_t i = 0; i < instruction.operand_count_visible; i++)
        {
            if (isMM(operands[i]))
            {
                return true;
            }
        }
        return false;
    }

    bool translateMMX(InstructionSite& site, bool& entered)
    {
        const ZydisDecodedInstruction& instruction = site.instruction();
        const std::optional<Translation> translation = translationOf(instruction.mnemonic);
        if (!translation)
        {
            return false;
        }
        x86::Assembler& a = site.assembler();
        const ZydisDecodedOperand& first = site.operand(0);
        const ZydisDecodedOperand& second = site.operand(1);
        const auto order = [&]
        {
            return static_cast<std::uint32_t>(site.operand(2).imm.value.u);
        };
        // Addressed before anything changes, through what memoryOf emits.
        std::optional<x86::Mem> at;
        for (std::uint8_t i = 0; i < instruction.operand_count_visible && !at; i++)
        {
            if (site.operand(i).type == ZYDIS_OPERAND_TYPE_MEMORY)
            {
                at = site.memoryOf(site.operand(i));
                if (!at)
                {
                    return false;
                }
            }
        }
        // The registers the forms move between the guest's: none of them ESP.
        for (std::uint8_t i = 0; i < instruction.operand_count_visible; i++)
        {
            const ZydisDecodedOperand& operand = site.operand(i);
            if (operand.type == ZYDIS_OPERAND_TYPE_REGISTER && ZydisRegisterGetClass(operand.reg.value) == ZYDIS_REGCLASS_GPR32 && (!isGPR32(operand.reg.value) || operand.reg.value == ZYDIS_REGISTER_ESP))
            {
                return false;
            }
        }

        // An MMX instruction makes TOP 0 and every register valid: ST(0) becomes register 0.
        if (translation->Kind != Form::Empty && !entered)
        {
            a.mov(x86::r14d, field(offsetof(ThreadContext, FPUTop), 4));
            a.movsd(x86::qword_ptr(Context, x86::r14, 3, static_cast<std::int32_t>(offsetof(ThreadContext, DoubleFPR))), ST0);
            a.mov(field(offsetof(ThreadContext, FPUTop), 4), 0);
            a.mov(field(offsetof(ThreadContext, FPUTags), 1), 0xFF);
            a.movsd(ST0, field(offsetof(ThreadContext, DoubleFPR), 8));
            entered = true;
        }

        // The source's 64 bits, or 32 for a doubleword in memory, into out, the rest zero.
        const auto source = [&](const ZydisDecodedOperand& operand, const x86::Vec& out)
        {
            if (isMM(operand))
            {
                a.movq(out, mm(operand.reg.value));
            }
            else if (operand.type == ZYDIS_OPERAND_TYPE_REGISTER)
            {
                a.movq(out, guestXMM(operand.reg.value));
            }
            else if (operand.size == 32)
            {
                a.movd(out, *at);
            }
            else
            {
                a.movq(out, *at);
            }
        };
        const auto store = [&](const x86::Vec& value)
        {
            a.movq(mm(first.reg.value), value);
        };

        switch (translation->Kind)
        {
        case Form::Lanes:
        case Form::UnpackHigh:
            a.movq(x86::xmm9, mm(first.reg.value));
            source(second, x86::xmm10);
            a.emit(translation->Id, x86::xmm9, x86::xmm10);
            if (translation->Kind == Form::UnpackHigh)
            {
                a.psrldq(x86::xmm9, 8);
            }
            store(x86::xmm9);
            return true;
        case Form::Pack:
            a.movq(x86::xmm9, mm(first.reg.value));
            source(second, x86::xmm10);
            a.punpcklqdq(x86::xmm9, x86::xmm10);
            a.emit(translation->Id, x86::xmm9, x86::xmm9);
            store(x86::xmm9);
            return true;
        case Form::Shift:
            a.movq(x86::xmm9, mm(first.reg.value));
            if (second.type == ZYDIS_OPERAND_TYPE_IMMEDIATE)
            {
                a.emit(translation->Id, x86::xmm9, Imm(second.imm.value.u & 0xFF));
            }
            else
            {
                source(second, x86::xmm10);
                a.emit(translation->Id, x86::xmm9, x86::xmm10);
            }
            store(x86::xmm9);
            return true;
        case Form::Shuffle:
            source(second, x86::xmm10);
            a.pshuflw(x86::xmm9, x86::xmm10, order() & 0xFF);
            store(x86::xmm9);
            return true;
        case Form::Extract:
            a.movzx(site.guestRegister(first.reg.value), mm(second.reg.value, 2, (order() & 3) * 2));
            return true;
        case Form::Insert: {
            const x86::Mem word = mm(first.reg.value, 2, (order() & 3) * 2);
            if (second.type == ZYDIS_OPERAND_TYPE_REGISTER)
            {
                a.mov(word, site.guestRegister(second.reg.value).r16());
            }
            else
            {
                a.movzx(x86::r14d, *at);
                a.mov(word, x86::r14w);
            }
            return true;
        }
        case Form::Move:
            if (!isMM(first))
            {
                a.mov(x86::r14, mm(second.reg.value));
                a.mov(*at, x86::r14);
                return site.stored(first);
            }
            a.mov(x86::r14, isMM(second) ? mm(second.reg.value) : *at);
            a.mov(mm(first.reg.value), x86::r14);
            return true;
        case Form::MoveDoubleword:
            if (isMM(first))
            {
                // Zero-extended.
                if (second.type == ZYDIS_OPERAND_TYPE_REGISTER)
                {
                    a.mov(x86::r14d, site.guestRegister(second.reg.value));
                }
                else
                {
                    a.mov(x86::r14d, *at);
                }
                a.mov(mm(first.reg.value), x86::r14);
                return true;
            }
            a.mov(x86::r14d, mm(second.reg.value, 4));
            if (first.type == ZYDIS_OPERAND_TYPE_REGISTER)
            {
                a.mov(site.guestRegister(first.reg.value), x86::r14d);
                return true;
            }
            a.mov(*at, x86::r14d);
            return site.stored(first);
        case Form::ToSingles:
            // The low two lanes; the others stay.
            source(second, x86::xmm10);
            a.cvtdq2ps(x86::xmm9, x86::xmm10);
            a.movsd(guestXMM(first.reg.value), x86::xmm9);
            return true;
        case Form::ToIntegers:
            source(second, x86::xmm10);
            a.emit(translation->Id, x86::xmm9, x86::xmm10);
            store(x86::xmm9);
            return true;
        case Form::Empty:
            a.mov(field(offsetof(ThreadContext, FPUTags), 1), 0);
            return true;
        }
        return false;
    }
}

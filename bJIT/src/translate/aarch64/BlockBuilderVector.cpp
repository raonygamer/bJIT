#include "translate/aarch64/BlockBuilder.hpp"

#include "translate/aarch64/Flags.hpp"

#include <algorithm>
#include <bit>
#include <cstdint>

// SSE and MMX: XMM registers in V16 to V23, MMX ones in V24 to V31, V0 to V7 scratch. None
// of it touches NZCV but the instructions that write EFLAGS, as the guest's flags may be live
// across the rest.
namespace bjit::aarch64translation
{
    using namespace aarch64regs;
    using a64::Vec;

    namespace
    {
        bool isXMM(ZydisRegister reg)
        {
            return reg >= ZYDIS_REGISTER_XMM0 && reg <= ZYDIS_REGISTER_XMM7;
        }

        bool isMM(ZydisRegister reg)
        {
            return reg >= ZYDIS_REGISTER_MM0 && reg <= ZYDIS_REGISTER_MM7;
        }

        bool isRegister(const ZydisDecodedOperand& operand)
        {
            return operand.type == ZYDIS_OPERAND_TYPE_REGISTER;
        }

        // A vector register's lanes of element bytes: the low 64 bits' where narrow, as MMX
        // registers have, and a scalar where they are a single 64-bit one.
        Vec lanes(const Vec& v, std::uint32_t element, bool narrow)
        {
            switch (element)
            {
            case 1:
                return narrow ? v.b8() : v.b16();
            case 2:
                return narrow ? v.h4() : v.h8();
            case 4:
                return narrow ? v.s2() : v.s4();
            default:
                return narrow ? v.d() : v.d2();
            }
        }
    }

    bool isVectorRegister(ZydisRegister reg)
    {
        return isXMM(reg) || isMM(reg) || (reg >= ZYDIS_REGISTER_ST0 && reg <= ZYDIS_REGISTER_ST7);
    }

    Vec vectorRegister(ZydisRegister reg)
    {
        return isXMM(reg) ? xmm(static_cast<std::uint32_t>(reg - ZYDIS_REGISTER_XMM0)) : mm(static_cast<std::uint32_t>(reg - ZYDIS_REGISTER_MM0));
    }

    Vec sized(const Vec& v, std::uint32_t bytes)
    {
        switch (bytes)
        {
        case 1:
            return v.b();
        case 2:
            return v.h();
        case 4:
            return v.s();
        case 8:
            return v.d();
        default:
            return v.q();
        }
    }

    void BlockBuilder::loadVector(const Vec& out, std::uint32_t bytes, bool unordered)
    {
        m_Assembler.ldr(sized(out, bytes), guestMemory(a64::w17));
        if (!unordered)
        {
            m_Assembler.dmb(Imm(a64::Predicate::DB::kISHLD));
        }
    }

    void BlockBuilder::storeVector(const Vec& value, std::uint32_t bytes, const ZydisDecodedOperand& operand)
    {
        if (!relaxed(operand))
        {
            m_Assembler.dmb(Imm(a64::Predicate::DB::kISHST));
        }
        m_Assembler.str(sized(value, bytes), guestMemory(a64::w17));
        if (operand.mem.base != ZYDIS_REGISTER_ESP)
        {
            markWritten(a64::w17, bytes);
        }
    }

    Vec BlockBuilder::vectorSource(const ZydisDecodedOperand& operand, const Vec& scratch, std::uint32_t bytes)
    {
        if (isRegister(operand))
        {
            return vectorRegister(operand.reg.value);
        }
        address(operand);
        loadVector(scratch, bytes, relaxed(operand));
        return scratch;
    }

    void BlockBuilder::compareFlags(const Vec& lhs, const Vec& rhs)
    {
        if (!conditionsLive() && !parityLive())
        {
            return;
        }
        // aarch64 leaves NZCV 0011 unordered, 1000 less, 0110 equal and 0010 greater; the i386
        // ZF, PF and CF 111, 001, 100 and 000, and OF and SF clear.
        m_Assembler.fcmp(lhs, rhs);
        m_Assembler.cset(a64::w0, condition(CondCode::kLT));
        m_Assembler.cset(a64::w1, condition(CondCode::kEQ));
        m_Assembler.cset(a64::w2, condition(CondCode::kVS));
        m_Assembler.orr(a64::w1, a64::w1, a64::w2);
        m_Assembler.eor(Parity, a64::w2, 1);
        m_Assembler.lsl(a64::w0, a64::w0, C);
        m_Assembler.orr(a64::w0, a64::w0, a64::w1, a64::lsl(Z));
        m_Assembler.msr(NZCV, a64::x0);
        m_CarryInverted = false;
    }

    void BlockBuilder::integerIndefinite(const Gp& result, const Vec& value, std::uint32_t width)
    {
        // aarch64 converts NaN to zero and saturates; the i386 gives its integer indefinite, the
        // width's lowest value, for both. Without touching NZCV.
        Label bad = m_Assembler.new_label();
        Label done = m_Assembler.new_label();
        const Vec ordered = value.is_vec64() ? a64::d7 : a64::s7;
        m_Assembler.fcmeq(ordered, value, value);
        m_Assembler.fmov(a64::w16, a64::s7);
        m_Assembler.cbz(a64::w16, bad);
        if (width < 64)
        {
            width == 32 ? m_Assembler.sxtw(a64::x16, result.w()) : m_Assembler.sxth(a64::x16, result.w());
            m_Assembler.sub(a64::x16, a64::x16, result.x());
            m_Assembler.cbz(a64::x16, done);
        }
        else
        {
            // Saturated up, INT64_MAX, is the one that wraps to INT64_MIN.
            m_Assembler.add(a64::x16, result.x(), 1);
            m_Assembler.eor(a64::x16, a64::x16, std::uint64_t{ 1 } << 63);
            m_Assembler.cbnz(a64::x16, done);
        }
        m_Assembler.bind(bad);
        m_Assembler.mov(result.x(), std::uint64_t{ 1 } << (width - 1));
        m_Assembler.bind(done);
    }

    Outcome BlockBuilder::vector()
    {
        const ZydisDecodedOperand& first = m_Operands[0];
        const ZydisDecodedOperand& second = m_Operands[1];
        const ZydisMnemonic mnemonic = m_Instruction->mnemonic;

        // dest operation= source, lane by lane.
        const auto packed = [&](asmjit::InstId id, std::uint32_t element, bool narrow)
        {
            const Vec d = vectorRegister(first.reg.value);
            const Vec s = vectorSource(second, a64::v1, narrow ? 8 : 16);
            m_Assembler.emit(id, lanes(d, element, narrow), lanes(d, element, narrow), lanes(s, element, narrow));
        };
        const auto packedSingle = [&](asmjit::InstId id)
        {
            packed(id, 4, false);
        };
        const auto mmx = [&](asmjit::InstId id, std::uint32_t element)
        {
            packed(id, element, true);
        };
        // The low lane of dest operation= source; the others stay.
        const auto scalar = [&](asmjit::InstId id)
        {
            const Vec d = vectorRegister(first.reg.value);
            const Vec s = vectorSource(second, a64::v1, 4);
            m_Assembler.emit(id, a64::s0, d.s(), s.s());
            m_Assembler.mov(d.s(0), a64::v0.s(0));
        };
        // MINPS and MAXPS take the source where either is NaN, as where they are equal.
        const auto minimumMaximum = [&](bool maximum, bool single)
        {
            const Vec d = vectorRegister(first.reg.value);
            const Vec s = vectorSource(second, a64::v1, single ? 4 : 16);
            maximum ? m_Assembler.fcmgt(a64::v0.s4(), d.s4(), s.s4()) : m_Assembler.fcmgt(a64::v0.s4(), s.s4(), d.s4());
            m_Assembler.bsl(a64::v0.b16(), d.b16(), s.b16());
            single ? m_Assembler.mov(d.s(0), a64::v0.s(0)) : m_Assembler.mov(d.b16(), a64::v0.b16());
        };
        const auto compare = [&](bool single)
        {
            const Vec d = vectorRegister(first.reg.value);
            const Vec s = vectorSource(second, a64::v1, single ? 4 : 16);
            const Vec r = a64::v0.s4();
            const std::uint32_t predicate = static_cast<std::uint32_t>(m_Operands[2].imm.value.u) & 7;
            switch (predicate & 3)
            {
            case 0:
                m_Assembler.fcmeq(r, d.s4(), s.s4());
                break;
            case 1:
                m_Assembler.fcmgt(r, s.s4(), d.s4());
                break;
            case 2:
                m_Assembler.fcmge(r, s.s4(), d.s4());
                break;
            default:
                // Ordered: neither is NaN.
                m_Assembler.fcmeq(a64::v2.s4(), d.s4(), d.s4());
                m_Assembler.fcmeq(a64::v3.s4(), s.s4(), s.s4());
                m_Assembler.and_(a64::v0.b16(), a64::v2.b16(), a64::v3.b16());
                break;
            }
            // 3 is unordered, 4 to 6 are 0 to 2's negations, and 7 ordered.
            if (predicate >= 3 && predicate <= 6)
            {
                m_Assembler.not_(a64::v0.b16(), a64::v0.b16());
            }
            single ? m_Assembler.mov(d.s(0), a64::v0.s(0)) : m_Assembler.mov(d.b16(), a64::v0.b16());
        };
        // 1 / sqrt(x) or 1 / x, exactly where the i386 estimates it to 12 bits.
        const auto reciprocal = [&](bool root, bool single)
        {
            const Vec d = vectorRegister(first.reg.value);
            const Vec s = vectorSource(second, a64::v1, single ? 4 : 16);
            m_Assembler.mov(a64::w16, 0x3F800000u);
            m_Assembler.dup(a64::v2.s4(), a64::w16);
            Vec divisor = s;
            if (root)
            {
                m_Assembler.fsqrt(a64::v0.s4(), s.s4());
                divisor = a64::v0;
            }
            m_Assembler.fdiv(a64::v0.s4(), a64::v2.s4(), divisor.s4());
            single ? m_Assembler.mov(d.s(0), a64::v0.s(0)) : m_Assembler.mov(d.b16(), a64::v0.b16());
        };
        // MOVSS, MOVAPS and the like: register to register, load or store, of bytes; a load
        // into a register zeroes the rest of it.
        const auto move = [&](std::uint32_t bytes)
        {
            if (isRegister(first) && isRegister(second))
            {
                const Vec d = vectorRegister(first.reg.value);
                const Vec s = vectorRegister(second.reg.value);
                if (bytes == 4)
                {
                    m_Assembler.mov(d.s(0), s.s(0));
                }
                else
                {
                    m_Assembler.mov(bytes == 8 ? d.b8() : d.b16(), bytes == 8 ? s.b8() : s.b16());
                }
            }
            else if (isRegister(first))
            {
                address(second);
                loadVector(vectorRegister(first.reg.value), bytes, relaxed(second));
            }
            else
            {
                address(first);
                storeVector(vectorRegister(second.reg.value), bytes, first);
            }
        };
        // MOVLPS and MOVHPS: the low or high quadword, from or to memory.
        const auto moveHalf = [&](std::uint32_t half)
        {
            if (isRegister(first))
            {
                address(second);
                loadVector(a64::v0, 8, relaxed(second));
                m_Assembler.mov(vectorRegister(first.reg.value).d(half), a64::v0.d(0));
            }
            else
            {
                address(first);
                m_Assembler.mov(a64::v0.d(0), vectorRegister(second.reg.value).d(half));
                storeVector(a64::v0, 8, first);
            }
        };
        // MOVD between an MMX register and a general one or memory.
        const auto moveDoubleword = [&]
        {
            if (isRegister(first) && isMM(first.reg.value))
            {
                const Vec d = vectorRegister(first.reg.value);
                if (isRegister(second))
                {
                    m_Assembler.fmov(d.s(), guestGPR32(second.reg.value));
                }
                else
                {
                    address(second);
                    loadVector(d, 4, relaxed(second));
                }
            }
            else if (isRegister(first))
            {
                m_Assembler.fmov(guestGPR32(first.reg.value), vectorRegister(second.reg.value).s());
            }
            else
            {
                address(first);
                storeVector(vectorRegister(second.reg.value), 4, first);
            }
        };
        // PSLL, PSRL and PSRA: by an immediate, or by the 64-bit count in a register or
        // memory. Counts past the lanes' width leave zero, or the sign.
        const auto shiftLanes = [&](std::uint32_t element, asmjit::InstId byImmediate, bool arithmetic)
        {
            const Vec d = vectorRegister(first.reg.value);
            const Vec target = lanes(d, element, true);
            const std::uint32_t width = element * 8;
            if (second.type == ZYDIS_OPERAND_TYPE_IMMEDIATE)
            {
                std::uint32_t count = static_cast<std::uint32_t>(second.imm.value.u) & 0xFF;
                if (count >= width && !arithmetic)
                {
                    m_Assembler.eor(d.b8(), d.b8(), d.b8());
                    return;
                }
                count = std::min(count, width - 1);
                if (count != 0)
                {
                    m_Assembler.emit(byImmediate, target, target, Imm(count));
                }
                return;
            }
            const Vec s = vectorSource(second, a64::v1, 8);
            m_Assembler.fmov(a64::x16, s.d());
            Label within = m_Assembler.new_label();
            m_Assembler.lsr(a64::x17, a64::x16, std::countr_zero(width));
            m_Assembler.cbz(a64::x17, within);
            m_Assembler.mov(a64::x16, width);
            m_Assembler.bind(within);
            const bool left = byImmediate == a64::Inst::kIdShl_v;
            if (!left)
            {
                m_Assembler.neg(a64::x16, a64::x16);
            }
            if (element == 8)
            {
                m_Assembler.fmov(a64::d2, a64::x16);
            }
            else
            {
                m_Assembler.dup(lanes(a64::v2, element, true), a64::w16);
            }
            const Vec count = lanes(a64::v2, element, true);
            arithmetic ? m_Assembler.sshl(target, target, count) : m_Assembler.ushl(target, target, count);
        };
        // PACKSSWB, PACKUSWB and PACKSSDW: dest's lanes then source's, narrowed.
        const auto pack = [&](asmjit::InstId id, std::uint32_t element)
        {
            const Vec d = vectorRegister(first.reg.value);
            const Vec s = vectorSource(second, a64::v1, 8);
            m_Assembler.mov(a64::v0.d(0), d.d(0));
            m_Assembler.mov(a64::v0.d(1), s.d(0));
            m_Assembler.emit(id, lanes(d, element / 2, true), lanes(a64::v0, element, false));
        };
        // The high halves of signed or unsigned 16-bit products.
        const auto multiplyHigh = [&](bool signedness)
        {
            const Vec d = vectorRegister(first.reg.value);
            const Vec s = vectorSource(second, a64::v1, 8);
            signedness ? m_Assembler.smull(a64::v0.s4(), d.h4(), s.h4()) : m_Assembler.umull(a64::v0.s4(), d.h4(), s.h4());
            m_Assembler.shrn(d.h4(), a64::v0.s4(), 16);
        };
        // CVTPS2PI and CVTTPS2PI: two singles to two doublewords, rounded as MXCSR says or
        // truncated, the integer indefinite where they do not fit.
        const auto toIntegers = [&](bool truncate)
        {
            const Vec d = vectorRegister(first.reg.value);
            const Vec s = vectorSource(second, a64::v1, 8);
            if (truncate)
            {
                m_Assembler.mov(a64::v0.b8(), s.b8());
            }
            else
            {
                m_Assembler.frinti(a64::v0.s2(), s.s2());
            }
            m_Assembler.fcvtzs(a64::v2.s2(), a64::v0.s2());
            m_Assembler.mvni(a64::v3.s2(), 0x80, a64::lsl(24));
            m_Assembler.cmeq(a64::v3.s2(), a64::v2.s2(), a64::v3.s2());
            m_Assembler.fcmeq(a64::v4.s2(), a64::v0.s2(), a64::v0.s2());
            m_Assembler.orn(a64::v3.b8(), a64::v3.b8(), a64::v4.b8());
            m_Assembler.movi(a64::v4.s2(), 0x80, a64::lsl(24));
            m_Assembler.bsl(a64::v3.b8(), a64::v4.b8(), a64::v2.b8());
            m_Assembler.mov(d.b8(), a64::v3.b8());
        };
        // CVTSS2SI and CVTTSS2SI.
        const auto toInteger = [&](bool truncate)
        {
            const Vec s = vectorSource(second, a64::v1, 4);
            Vec rounded = s.s();
            if (!truncate)
            {
                m_Assembler.frinti(a64::s0, s.s());
                rounded = a64::s0;
            }
            m_Assembler.fcvtzs(a64::x0, rounded);
            integerIndefinite(a64::x0, rounded, 32);
            m_Assembler.mov(guestGPR32(first.reg.value), a64::w0);
        };

        switch (mnemonic)
        {
        case ZYDIS_MNEMONIC_EMMS:
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_LDMXCSR:
            address(first);
            load(a64::w0, 32, relaxed(first));
            m_Assembler.str(a64::w0, contextField(offsetof(ThreadContext, MXCSR)));
            loadFPCR(m_Assembler, a64::w0, a64::w1, a64::w2);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_STMXCSR:
            address(first);
            m_Assembler.ldr(a64::w0, contextField(offsetof(ThreadContext, MXCSR)));
            write(first, a64::w0, 32);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_MOVSS:
            move(4);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_MOVAPS:
        case ZYDIS_MNEMONIC_MOVUPS:
        case ZYDIS_MNEMONIC_MOVNTPS:
            move(16);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_MOVQ:
        case ZYDIS_MNEMONIC_MOVNTQ:
            if (!isMM(isRegister(first) ? first.reg.value : second.reg.value))
            {
                return unsupported();
            }
            move(8);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_MOVD:
            if (!isMM(isRegister(first) && isMM(first.reg.value) ? first.reg.value : second.reg.value))
            {
                return unsupported();
            }
            moveDoubleword();
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_MOVLPS:
            moveHalf(0);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_MOVHPS:
            moveHalf(1);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_MOVLHPS:
            m_Assembler.mov(vectorRegister(first.reg.value).d(1), vectorRegister(second.reg.value).d(0));
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_MOVHLPS:
            m_Assembler.mov(vectorRegister(first.reg.value).d(0), vectorRegister(second.reg.value).d(1));
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_MOVMSKPS: {
            const Vec s = vectorRegister(second.reg.value);
            const Gp out = guestGPR32(first.reg.value);
            m_Assembler.umov(a64::w0, s.s(0));
            m_Assembler.lsr(a64::w0, a64::w0, 31);
            for (std::uint32_t i = 1; i < 4; i++)
            {
                m_Assembler.umov(a64::w1, s.s(i));
                m_Assembler.lsr(a64::w1, a64::w1, 31);
                m_Assembler.orr(a64::w0, a64::w0, a64::w1, a64::lsl(i));
            }
            m_Assembler.mov(out, a64::w0);
            return Outcome::Continue;
        }
        case ZYDIS_MNEMONIC_ADDSS:
            scalar(a64::Inst::kIdFadd_v);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_SUBSS:
            scalar(a64::Inst::kIdFsub_v);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_MULSS:
            scalar(a64::Inst::kIdFmul_v);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_DIVSS:
            scalar(a64::Inst::kIdFdiv_v);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_SQRTSS: {
            const Vec d = vectorRegister(first.reg.value);
            const Vec s = vectorSource(second, a64::v1, 4);
            m_Assembler.fsqrt(a64::s0, s.s());
            m_Assembler.mov(d.s(0), a64::v0.s(0));
            return Outcome::Continue;
        }
        case ZYDIS_MNEMONIC_ADDPS:
            packedSingle(a64::Inst::kIdFadd_v);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_SUBPS:
            packedSingle(a64::Inst::kIdFsub_v);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_MULPS:
            packedSingle(a64::Inst::kIdFmul_v);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_DIVPS:
            packedSingle(a64::Inst::kIdFdiv_v);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_SQRTPS: {
            const Vec d = vectorRegister(first.reg.value);
            const Vec s = vectorSource(second, a64::v1, 16);
            m_Assembler.fsqrt(d.s4(), s.s4());
            return Outcome::Continue;
        }
        case ZYDIS_MNEMONIC_MINSS:
            minimumMaximum(false, true);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_MAXSS:
            minimumMaximum(true, true);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_MINPS:
            minimumMaximum(false, false);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_MAXPS:
            minimumMaximum(true, false);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_RSQRTSS:
            reciprocal(true, true);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_RSQRTPS:
            reciprocal(true, false);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_RCPSS:
            reciprocal(false, true);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_RCPPS:
            reciprocal(false, false);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_CMPSS:
            compare(true);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_CMPPS:
            compare(false);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_ANDPS:
            packed(a64::Inst::kIdAnd_v, 1, false);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_ORPS:
            packed(a64::Inst::kIdOrr_v, 1, false);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_XORPS:
            packed(a64::Inst::kIdEor_v, 1, false);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_ANDNPS: {
            const Vec d = vectorRegister(first.reg.value);
            const Vec s = vectorSource(second, a64::v1, 16);
            m_Assembler.bic(d.b16(), s.b16(), d.b16());
            return Outcome::Continue;
        }
        case ZYDIS_MNEMONIC_UNPCKLPS:
            packedSingle(a64::Inst::kIdZip1_v);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_UNPCKHPS:
            packedSingle(a64::Inst::kIdZip2_v);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_SHUFPS: {
            const Vec d = vectorRegister(first.reg.value);
            Vec s = vectorSource(second, a64::v1, 16);
            const auto order = static_cast<std::uint32_t>(m_Operands[2].imm.value.u);
            m_Assembler.mov(a64::v0.b16(), d.b16());
            if (s.id() == d.id())
            {
                s = a64::v0;
            }
            m_Assembler.mov(d.s(0), a64::v0.s(order & 3));
            m_Assembler.mov(d.s(1), a64::v0.s((order >> 2) & 3));
            m_Assembler.mov(d.s(2), s.s((order >> 4) & 3));
            m_Assembler.mov(d.s(3), s.s((order >> 6) & 3));
            return Outcome::Continue;
        }
        case ZYDIS_MNEMONIC_COMISS:
        case ZYDIS_MNEMONIC_UCOMISS: {
            const Vec d = vectorRegister(first.reg.value);
            const Vec s = vectorSource(second, a64::v1, 4);
            compareFlags(d.s(), s.s());
            return Outcome::Continue;
        }
        case ZYDIS_MNEMONIC_CVTSI2SS: {
            const Vec d = vectorRegister(first.reg.value);
            if (!isRegister(second))
            {
                address(second);
            }
            const Gp in = value(second, a64::w0, 32);
            m_Assembler.scvtf(a64::s0, in);
            m_Assembler.mov(d.s(0), a64::v0.s(0));
            return Outcome::Continue;
        }
        case ZYDIS_MNEMONIC_CVTTSS2SI:
            toInteger(true);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_CVTSS2SI:
            toInteger(false);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_CVTPI2PS: {
            const Vec d = vectorRegister(first.reg.value);
            const Vec s = vectorSource(second, a64::v1, 8);
            m_Assembler.scvtf(a64::v0.s2(), s.s2());
            m_Assembler.mov(d.d(0), a64::v0.d(0));
            return Outcome::Continue;
        }
        case ZYDIS_MNEMONIC_CVTPS2PI:
            toIntegers(false);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_CVTTPS2PI:
            toIntegers(true);
            return Outcome::Continue;

        case ZYDIS_MNEMONIC_PADDB:
            mmx(a64::Inst::kIdAdd_v, 1);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PADDW:
            mmx(a64::Inst::kIdAdd_v, 2);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PADDD:
            mmx(a64::Inst::kIdAdd_v, 4);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PADDQ:
            mmx(a64::Inst::kIdAdd_v, 8);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PADDSB:
            mmx(a64::Inst::kIdSqadd_v, 1);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PADDSW:
            mmx(a64::Inst::kIdSqadd_v, 2);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PADDUSB:
            mmx(a64::Inst::kIdUqadd_v, 1);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PADDUSW:
            mmx(a64::Inst::kIdUqadd_v, 2);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PSUBB:
            mmx(a64::Inst::kIdSub_v, 1);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PSUBW:
            mmx(a64::Inst::kIdSub_v, 2);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PSUBD:
            mmx(a64::Inst::kIdSub_v, 4);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PSUBQ:
            mmx(a64::Inst::kIdSub_v, 8);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PSUBSB:
            mmx(a64::Inst::kIdSqsub_v, 1);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PSUBSW:
            mmx(a64::Inst::kIdSqsub_v, 2);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PSUBUSB:
            mmx(a64::Inst::kIdUqsub_v, 1);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PSUBUSW:
            mmx(a64::Inst::kIdUqsub_v, 2);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PMULLW:
            mmx(a64::Inst::kIdMul_v, 2);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PMULHW:
            multiplyHigh(true);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PMULHUW:
            multiplyHigh(false);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PMADDWD: {
            const Vec d = vectorRegister(first.reg.value);
            const Vec s = vectorSource(second, a64::v1, 8);
            m_Assembler.smull(a64::v0.s4(), d.h4(), s.h4());
            m_Assembler.addp(a64::v0.s4(), a64::v0.s4(), a64::v0.s4());
            m_Assembler.mov(d.b8(), a64::v0.b8());
            return Outcome::Continue;
        }
        case ZYDIS_MNEMONIC_PSADBW: {
            const Vec d = vectorRegister(first.reg.value);
            const Vec s = vectorSource(second, a64::v1, 8);
            m_Assembler.uabd(a64::v0.b8(), d.b8(), s.b8());
            m_Assembler.uaddlv(a64::h0, a64::v0.b8());
            m_Assembler.mov(d.b8(), a64::v0.b8());
            return Outcome::Continue;
        }
        case ZYDIS_MNEMONIC_PAVGB:
            mmx(a64::Inst::kIdUrhadd_v, 1);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PAVGW:
            mmx(a64::Inst::kIdUrhadd_v, 2);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PMAXUB:
            mmx(a64::Inst::kIdUmax_v, 1);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PMINUB:
            mmx(a64::Inst::kIdUmin_v, 1);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PMAXSW:
            mmx(a64::Inst::kIdSmax_v, 2);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PMINSW:
            mmx(a64::Inst::kIdSmin_v, 2);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PCMPEQB:
            mmx(a64::Inst::kIdCmeq_v, 1);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PCMPEQW:
            mmx(a64::Inst::kIdCmeq_v, 2);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PCMPEQD:
            mmx(a64::Inst::kIdCmeq_v, 4);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PCMPGTB:
            mmx(a64::Inst::kIdCmgt_v, 1);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PCMPGTW:
            mmx(a64::Inst::kIdCmgt_v, 2);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PCMPGTD:
            mmx(a64::Inst::kIdCmgt_v, 4);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PAND:
            mmx(a64::Inst::kIdAnd_v, 1);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_POR:
            mmx(a64::Inst::kIdOrr_v, 1);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PXOR:
            mmx(a64::Inst::kIdEor_v, 1);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PANDN: {
            const Vec d = vectorRegister(first.reg.value);
            const Vec s = vectorSource(second, a64::v1, 8);
            m_Assembler.bic(d.b8(), s.b8(), d.b8());
            return Outcome::Continue;
        }
        case ZYDIS_MNEMONIC_PUNPCKLBW:
            mmx(a64::Inst::kIdZip1_v, 1);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PUNPCKLWD:
            mmx(a64::Inst::kIdZip1_v, 2);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PUNPCKLDQ:
            mmx(a64::Inst::kIdZip1_v, 4);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PUNPCKHBW:
            mmx(a64::Inst::kIdZip2_v, 1);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PUNPCKHWD:
            mmx(a64::Inst::kIdZip2_v, 2);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PUNPCKHDQ:
            mmx(a64::Inst::kIdZip2_v, 4);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PACKSSWB:
            pack(a64::Inst::kIdSqxtn_v, 2);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PACKUSWB:
            pack(a64::Inst::kIdSqxtun_v, 2);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PACKSSDW:
            pack(a64::Inst::kIdSqxtn_v, 4);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PSLLW:
            shiftLanes(2, a64::Inst::kIdShl_v, false);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PSLLD:
            shiftLanes(4, a64::Inst::kIdShl_v, false);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PSLLQ:
            shiftLanes(8, a64::Inst::kIdShl_v, false);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PSRLW:
            shiftLanes(2, a64::Inst::kIdUshr_v, false);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PSRLD:
            shiftLanes(4, a64::Inst::kIdUshr_v, false);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PSRLQ:
            shiftLanes(8, a64::Inst::kIdUshr_v, false);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PSRAW:
            shiftLanes(2, a64::Inst::kIdSshr_v, true);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PSRAD:
            shiftLanes(4, a64::Inst::kIdSshr_v, true);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PSHUFW: {
            const Vec d = vectorRegister(first.reg.value);
            const Vec s = vectorSource(second, a64::v1, 8);
            const auto order = static_cast<std::uint32_t>(m_Operands[2].imm.value.u);
            m_Assembler.mov(a64::v0.b8(), s.b8());
            for (std::uint32_t i = 0; i < 4; i++)
            {
                m_Assembler.mov(d.h(i), a64::v0.h((order >> (i * 2)) & 3));
            }
            return Outcome::Continue;
        }
        case ZYDIS_MNEMONIC_PEXTRW:
            m_Assembler.umov(guestGPR32(first.reg.value), vectorRegister(second.reg.value).h(static_cast<std::uint32_t>(m_Operands[2].imm.value.u) & 3));
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PINSRW: {
            const Vec d = vectorRegister(first.reg.value);
            Gp in = a64::w0;
            if (isRegister(second))
            {
                in = guestGPR32(second.reg.value);
            }
            else
            {
                address(second);
                load(a64::w0, 16, relaxed(second));
            }
            m_Assembler.mov(d.h(static_cast<std::uint32_t>(m_Operands[2].imm.value.u) & 3), in);
            return Outcome::Continue;
        }
        default:
            return unsupported();
        }
    }
}

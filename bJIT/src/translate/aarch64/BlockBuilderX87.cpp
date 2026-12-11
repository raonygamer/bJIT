#include "translate/aarch64/BlockBuilder.hpp"

#include "translate/X87Helper.hpp"
#include "translate/aarch64/Flags.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <numbers>

// x87, as translate/X87Helper.hpp keeps it: ST(i) in DoubleFPR, binary64s, but ST(0) in
// ST0, the stack's cached top, whose register in DoubleFPR is stale. The control
// word's precision control is followed where it is 24 bits, rounding the significand in its
// integer bits; its rounding control where it gives integers, by FRNDINT and FIST.
// Exceptions are masked. What aarch64 has no instruction for, and the 80-bit formats, are
// the host functions there.
//
// Nothing here touches NZCV but FCOMI and the others that write EFLAGS, as the guest's flags
// may be live across the rest.
namespace bjit::aarch64translation
{
    using namespace aarch64regs;
    using namespace x87helpers;
    using a64::Vec;

    void BlockBuilder::loadTop()
    {
        m_Assembler.ldr(a64::w9, contextField(offsetof(ThreadContext, FPUTop)));
    }

    a64::Mem BlockBuilder::stackRegister(std::uint32_t index, const Gp& scratch)
    {
        if (index == 0)
        {
            return contextField(offsetof(ThreadContext, ST0));
        }
        m_Assembler.add(scratch.w(), a64::w9, index);
        m_Assembler.and_(scratch.w(), scratch.w(), 7);
        m_Assembler.add(scratch.x(), Context, scratch.w(), a64::uxtw(3));
        return a64::ptr(scratch.x(), static_cast<std::int32_t>(offsetof(ThreadContext, DoubleFPR)));
    }

    // The cached top to the register W9 numbers, and from it.
    void BlockBuilder::syncTop()
    {
        m_Assembler.ldr(a64::x13, contextField(offsetof(ThreadContext, ST0)));
        m_Assembler.add(a64::x16, Context, a64::w9, a64::uxtw(3));
        m_Assembler.str(a64::x13, a64::ptr(a64::x16, static_cast<std::int32_t>(offsetof(ThreadContext, DoubleFPR))));
    }

    void BlockBuilder::fillTop()
    {
        m_Assembler.add(a64::x16, Context, a64::w9, a64::uxtw(3));
        m_Assembler.ldr(a64::x13, a64::ptr(a64::x16, static_cast<std::int32_t>(offsetof(ThreadContext, DoubleFPR))));
        m_Assembler.str(a64::x13, contextField(offsetof(ThreadContext, ST0)));
    }

    // A push stores the cached top to its register first, and a pop loads it from the new
    // top's; the value popped from it is not kept.
    void BlockBuilder::moveTop(std::int32_t by)
    {
        if (by > 0)
        {
            markTags(0, static_cast<std::uint32_t>(by), false);
        }
        else
        {
            syncTop();
        }
        shiftTop(by);
        if (by < 0)
        {
            markTags(0, static_cast<std::uint32_t>(-by), true);
        }
        else
        {
            fillTop();
        }
    }

    void BlockBuilder::shiftTop(std::int32_t by)
    {
        by < 0 ? m_Assembler.sub(a64::w9, a64::w9, -by) : m_Assembler.add(a64::w9, a64::w9, by);
        m_Assembler.and_(a64::w9, a64::w9, 7);
        m_Assembler.str(a64::w9, contextField(offsetof(ThreadContext, FPUTop)));
    }

    void BlockBuilder::markTags(std::uint32_t from, std::uint32_t count, bool valid)
    {
        // The registers' bits from TOP + from, wrapped around bit 8 into bit 0.
        m_Assembler.add(a64::w16, a64::w9, from);
        m_Assembler.and_(a64::w16, a64::w16, 7);
        m_Assembler.mov(a64::w13, (1u << count) - 1);
        m_Assembler.lsl(a64::w13, a64::w13, a64::w16);
        m_Assembler.orr(a64::w13, a64::w13, a64::w13, a64::lsr(8));
        m_Assembler.ldrb(a64::w16, contextField(offsetof(ThreadContext, FPUTags)));
        valid ? m_Assembler.orr(a64::w16, a64::w16, a64::w13) : m_Assembler.bic(a64::w16, a64::w16, a64::w13);
        m_Assembler.strb(a64::w16, contextField(offsetof(ThreadContext, FPUTags)));
    }

    void BlockBuilder::loadReal(const ZydisDecodedOperand& operand, const Vec& out)
    {
        address(operand);
        if (operand.size == 32)
        {
            loadVector(out, 4, relaxed(operand));
            m_Assembler.fcvt(out.d(), out.s());
        }
        else
        {
            loadVector(out, 8, relaxed(operand));
        }
    }

    void BlockBuilder::loadInteger(const ZydisDecodedOperand& operand, const Vec& out)
    {
        address(operand);
        if (operand.size == 64)
        {
            m_Assembler.ldr(a64::x0, guestMemory(a64::w17));
            if (!relaxed(operand))
            {
                m_Assembler.dmb(Imm(a64::Predicate::DB::kISHLD));
            }
            m_Assembler.scvtf(out.d(), a64::x0);
            return;
        }
        load(a64::w0, operand.size, relaxed(operand));
        if (operand.size == 16)
        {
            m_Assembler.sxth(a64::w0, a64::w0);
        }
        m_Assembler.scvtf(out.d(), a64::w0);
    }

    void BlockBuilder::roundAsControl(const Vec& out, const Vec& in)
    {
        // RC is the control word's bits 10 and 11: nearest, down, up, toward zero.
        Label odd = m_Assembler.new_label();
        Label up = m_Assembler.new_label();
        Label zero = m_Assembler.new_label();
        Label done = m_Assembler.new_label();
        m_Assembler.ldrh(a64::w16, contextField(offsetof(ThreadContext, FPUControl)));
        m_Assembler.ubfx(a64::w16, a64::w16, 10, 2);
        m_Assembler.tbnz(a64::w16, 0, odd);
        m_Assembler.tbnz(a64::w16, 1, up);
        m_Assembler.frintn(out, in);
        m_Assembler.b(done);
        m_Assembler.bind(odd);
        m_Assembler.tbnz(a64::w16, 1, zero);
        m_Assembler.frintm(out, in);
        m_Assembler.b(done);
        m_Assembler.bind(up);
        m_Assembler.frintp(out, in);
        m_Assembler.b(done);
        m_Assembler.bind(zero);
        m_Assembler.frintz(out, in);
        m_Assembler.bind(done);
    }

    void BlockBuilder::roundAsPrecision(const Vec& value)
    {
        // PC is the control word's bits 8 and 9. Direct3D sets 00, 24 bits, so results
        // compare equal to the floats the guest stores; 10 and 11 keep FP64's 53 bits. The
        // significand is rounded to nearest even in the integer bits, so the exponent keeps
        // its range as on the x87, where FCVT to single would overflow. Arithmetic results are
        // never signalling NaNs, which the rounding could turn into infinities.
        Label done = m_Assembler.new_label();
        m_Assembler.ldrh(a64::w16, contextField(offsetof(ThreadContext, FPUControl)));
        m_Assembler.tbnz(a64::w16, 9, done);
        m_Assembler.fmov(a64::x16, value.d());
        m_Assembler.ubfx(a64::x17, a64::x16, 29, 1);
        m_Assembler.add(a64::x16, a64::x16, a64::x17);
        m_Assembler.mov(a64::x17, 0x0FFFFFFF);
        m_Assembler.add(a64::x16, a64::x16, a64::x17);
        m_Assembler.and_(a64::x16, a64::x16, ~std::uint64_t{ 0x1FFFFFFF });
        m_Assembler.fmov(value.d(), a64::x16);
        m_Assembler.bind(done);
    }

    void BlockBuilder::statusCompare(const Vec& lhs, const Vec& rhs)
    {
        // C3, C2 and C0: 000 greater, 001 less, 100 equal, 111 unordered; C1 clear.
        m_Assembler.fcmgt(a64::d2, rhs, lhs);
        m_Assembler.fcmeq(a64::d3, lhs, rhs);
        m_Assembler.fcmeq(a64::d4, lhs, lhs);
        m_Assembler.fcmeq(a64::d5, rhs, rhs);
        m_Assembler.and_(a64::v4.b8(), a64::v4.b8(), a64::v5.b8());
        m_Assembler.fmov(a64::x1, a64::d2);
        m_Assembler.fmov(a64::x2, a64::d3);
        m_Assembler.fmov(a64::x3, a64::d4);
        m_Assembler.orn(a64::w1, a64::w1, a64::w3);
        m_Assembler.orn(a64::w2, a64::w2, a64::w3);
        m_Assembler.mvn(a64::w3, a64::w3);
        m_Assembler.and_(a64::w1, a64::w1, C0);
        m_Assembler.and_(a64::w2, a64::w2, C3);
        m_Assembler.and_(a64::w3, a64::w3, C2);
        m_Assembler.orr(a64::w1, a64::w1, a64::w2);
        m_Assembler.orr(a64::w1, a64::w1, a64::w3);
        m_Assembler.ldrh(a64::w4, contextField(offsetof(ThreadContext, FPUStatus)));
        m_Assembler.mov(a64::w5, ConditionBits);
        m_Assembler.bic(a64::w4, a64::w4, a64::w5);
        m_Assembler.orr(a64::w4, a64::w4, a64::w1);
        m_Assembler.strh(a64::w4, contextField(offsetof(ThreadContext, FPUStatus)));
    }

    void BlockBuilder::callHelper(Helper helper, bool memory)
    {
        // A host call keeps X19 to X28 and V8 to V15's low halves; the rest of the guest's
        // state, the parity register, the write marks, NZCV and the XMM and MMX registers,
        // waits on the stack, which is the host's.
        constexpr std::int32_t VectorBytes = 16 * 16;
        constexpr std::int32_t FrameBytes = VectorBytes + 32;
        // The helpers find ST(0) in its register, and leave it there.
        loadTop();
        syncTop();
        if (memory)
        {
            m_Assembler.add(a64::x1, Base, a64::w17, a64::uxtw(0));
        }
        m_Assembler.mov(a64::x0, Context);
        m_Assembler.sub(a64::sp, a64::sp, FrameBytes);
        for (std::uint32_t i = 0; i < 16; i += 2)
        {
            m_Assembler.stp(a64::q(16 + i), a64::q(17 + i), a64::ptr(a64::sp, static_cast<std::int32_t>(i * 16)));
        }
        m_Assembler.mrs(a64::x16, NZCV);
        m_Assembler.stp(a64::x12, a64::x14, a64::ptr(a64::sp, VectorBytes));
        m_Assembler.str(a64::x16, a64::ptr(a64::sp, VectorBytes + 16));
        m_Assembler.mov(a64::x16, reinterpret_cast<std::uint64_t>(helper));
        m_Assembler.blr(a64::x16);
        m_Assembler.ldr(a64::x16, a64::ptr(a64::sp, VectorBytes + 16));
        m_Assembler.msr(NZCV, a64::x16);
        m_Assembler.ldp(a64::x12, a64::x14, a64::ptr(a64::sp, VectorBytes));
        for (std::uint32_t i = 0; i < 16; i += 2)
        {
            m_Assembler.ldp(a64::q(16 + i), a64::q(17 + i), a64::ptr(a64::sp, static_cast<std::int32_t>(i * 16)));
        }
        m_Assembler.add(a64::sp, a64::sp, FrameBytes);
        loadTop();
        fillTop();
    }

    Outcome BlockBuilder::helperOn(Helper helper, std::uint32_t writes)
    {
        const ZydisDecodedOperand& operand = m_Operands[0];
        const bool memory = operand.type == ZYDIS_OPERAND_TYPE_MEMORY;
        if (memory)
        {
            address(operand);
            if (!relaxed(operand))
            {
                m_Assembler.dmb(Imm(a64::Predicate::DB::kISH));
            }
        }
        callHelper(helper, memory);
        if (memory && writes != 0 && operand.mem.base != ZYDIS_REGISTER_ESP)
        {
            address(operand);
            markWritten(a64::w17, writes);
        }
        return Outcome::Continue;
    }

    Outcome BlockBuilder::x87()
    {
        const ZydisMnemonic mnemonic = m_Instruction->mnemonic;
        const ZydisDecodedOperand& first = m_Operands[0];
        const ZydisDecodedOperand& second = m_Operands[1];
        const std::uint32_t visible = m_Instruction->operand_count_visible;
        const bool memory = visible >= 1 && first.type == ZYDIS_OPERAND_TYPE_MEMORY;

        // Pushes the double in D0.
        const auto pushValue = [&]
        {
            moveTop(-1);
            m_Assembler.str(a64::d0, stackRegister(0, a64::x10));
        };
        const auto loadConstant = [&](double value)
        {
            m_Assembler.mov(a64::x16, std::bit_cast<std::uint64_t>(value));
            m_Assembler.fmov(a64::d0, a64::x16);
            loadTop();
            pushValue();
        };
        // FADD and the others: ST(0) operation= memory, or the first register operation= the second;
        // reversed, the other way round.
        const auto arithmetic = [&](asmjit::InstId id, bool reversed, bool integer, bool popAfter)
        {
            loadTop();
            a64::Mem target;
            if (memory)
            {
                integer ? loadInteger(first, a64::v1) : loadReal(first, a64::v1);
                target = stackRegister(0, a64::x10);
                m_Assembler.ldr(a64::d0, target);
            }
            else
            {
                target = stackRegister(stackIndex(first.reg.value), a64::x10);
                m_Assembler.ldr(a64::d0, target);
                m_Assembler.ldr(a64::d1, stackRegister(stackIndex(second.reg.value), a64::x11));
            }
            reversed ? m_Assembler.emit(id, a64::d0, a64::d1, a64::d0) : m_Assembler.emit(id, a64::d0, a64::d0, a64::d1);
            roundAsPrecision(a64::d0);
            m_Assembler.str(a64::d0, target);
            if (popAfter)
            {
                moveTop(1);
            }
        };
        // FCOM and the others: ST(0) against memory, a register, ST(1) or zero.
        const auto compare = [&](bool integer, std::int32_t pops)
        {
            loadTop();
            if (memory)
            {
                integer ? loadInteger(first, a64::v1) : loadReal(first, a64::v1);
            }
            else if (mnemonic == ZYDIS_MNEMONIC_FTST)
            {
                m_Assembler.movi(a64::d1, 0);
            }
            else
            {
                const std::uint32_t index = visible >= 1 ? stackIndex(first.reg.value) : 1;
                m_Assembler.ldr(a64::d1, stackRegister(index, a64::x11));
            }
            m_Assembler.ldr(a64::d0, stackRegister(0, a64::x10));
            statusCompare(a64::d0, a64::d1);
            if (pops != 0)
            {
                moveTop(pops);
            }
        };
        // FCOMI and the others: into EFLAGS as COMISS sets them.
        const auto compareIntoFlags = [&](bool popAfter)
        {
            loadTop();
            m_Assembler.ldr(a64::d0, stackRegister(0, a64::x10));
            m_Assembler.ldr(a64::d1, stackRegister(stackIndex(second.reg.value), a64::x11));
            compareFlags(a64::d0, a64::d1);
            if (popAfter)
            {
                moveTop(1);
            }
        };
        // FSQRT rounds to the control word's precision too; FABS and FCHS are exact.
        const auto unary = [&](asmjit::InstId id)
        {
            loadTop();
            const a64::Mem top = stackRegister(0, a64::x10);
            m_Assembler.ldr(a64::d0, top);
            m_Assembler.emit(id, a64::d0, a64::d0);
            if (id == a64::Inst::kIdFsqrt_v)
            {
                roundAsPrecision(a64::d0);
            }
            m_Assembler.str(a64::d0, top);
        };
        // FST and FSTP to memory, single or double, or to a register.
        const auto storeReal = [&](bool popAfter)
        {
            loadTop();
            m_Assembler.ldr(a64::d0, stackRegister(0, a64::x10));
            if (memory)
            {
                address(first);
                if (first.size == 32)
                {
                    m_Assembler.fcvt(a64::s0, a64::d0);
                }
                storeVector(a64::v0, first.size / 8, first);
            }
            else
            {
                m_Assembler.str(a64::d0, stackRegister(stackIndex(first.reg.value), a64::x11));
            }
            if (popAfter)
            {
                moveTop(1);
            }
        };
        // FIST, FISTP and FISTTP: rounded as the control word says, or truncated.
        const auto storeInteger = [&](bool popAfter, bool truncate)
        {
            loadTop();
            m_Assembler.ldr(a64::d0, stackRegister(0, a64::x10));
            if (!truncate)
            {
                roundAsControl(a64::d0, a64::d0);
            }
            m_Assembler.fcvtzs(a64::x0, a64::d0);
            integerIndefinite(a64::x0, a64::d0, first.size);
            address(first);
            if (first.size == 64)
            {
                if (!relaxed(first))
                {
                    m_Assembler.dmb(Imm(a64::Predicate::DB::kISHST));
                }
                m_Assembler.str(a64::x0, guestMemory(a64::w17));
                if (first.mem.base != ZYDIS_REGISTER_ESP)
                {
                    markWritten(a64::w17, 8);
                }
            }
            else
            {
                write(first, a64::w0, first.size);
            }
            if (popAfter)
            {
                moveTop(1);
            }
        };

        switch (mnemonic)
        {
        case ZYDIS_MNEMONIC_FWAIT:
        case ZYDIS_MNEMONIC_FNOP:
        case ZYDIS_MNEMONIC_FNCLEX:
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_FFREE:
            loadTop();
            markTags(stackIndex(first.reg.value), 1, false);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_FNINIT:
            m_Assembler.mov(a64::w0, InitialControl);
            m_Assembler.strh(a64::w0, contextField(offsetof(ThreadContext, FPUControl)));
            m_Assembler.strh(a64::wzr, contextField(offsetof(ThreadContext, FPUStatus)));
            loadTop();
            syncTop();
            m_Assembler.mov(a64::w9, a64::wzr);
            m_Assembler.str(a64::wzr, contextField(offsetof(ThreadContext, FPUTop)));
            fillTop();
            m_Assembler.strb(a64::wzr, contextField(offsetof(ThreadContext, FPUTags)));
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_FLD:
            if (memory && first.size == 80)
            {
                return helperOn(loadExtended, 0);
            }
            if (memory)
            {
                loadReal(first, a64::v0);
                loadTop();
            }
            else
            {
                loadTop();
                m_Assembler.ldr(a64::d0, stackRegister(stackIndex(first.reg.value), a64::x10));
            }
            pushValue();
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_FILD:
            loadInteger(first, a64::v0);
            loadTop();
            pushValue();
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_FBLD:
            return helperOn(loadDecimal, 0);
        case ZYDIS_MNEMONIC_FLD1:
            loadConstant(1.0);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_FLDZ:
            loadConstant(0.0);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_FLDPI:
            loadConstant(std::numbers::pi);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_FLDL2E:
            loadConstant(std::numbers::log2e);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_FLDL2T:
            loadConstant(std::log2(10.0));
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_FLDLG2:
            loadConstant(std::log10(2.0));
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_FLDLN2:
            loadConstant(std::numbers::ln2);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_FST:
        case ZYDIS_MNEMONIC_FSTP:
            if (memory && first.size == 80)
            {
                return helperOn(mnemonic == ZYDIS_MNEMONIC_FSTP ? storeExtendedPop : storeExtended, 10);
            }
            storeReal(mnemonic == ZYDIS_MNEMONIC_FSTP);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_FIST:
            storeInteger(false, false);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_FISTP:
            storeInteger(true, false);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_FISTTP:
            storeInteger(true, true);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_FBSTP:
            return helperOn(storeDecimalPop, 10);
        case ZYDIS_MNEMONIC_FADD:
        case ZYDIS_MNEMONIC_FADDP:
        case ZYDIS_MNEMONIC_FIADD:
            arithmetic(a64::Inst::kIdFadd_v, false, mnemonic == ZYDIS_MNEMONIC_FIADD, mnemonic == ZYDIS_MNEMONIC_FADDP);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_FSUB:
        case ZYDIS_MNEMONIC_FSUBP:
        case ZYDIS_MNEMONIC_FISUB:
            arithmetic(a64::Inst::kIdFsub_v, false, mnemonic == ZYDIS_MNEMONIC_FISUB, mnemonic == ZYDIS_MNEMONIC_FSUBP);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_FSUBR:
        case ZYDIS_MNEMONIC_FSUBRP:
        case ZYDIS_MNEMONIC_FISUBR:
            arithmetic(a64::Inst::kIdFsub_v, true, mnemonic == ZYDIS_MNEMONIC_FISUBR, mnemonic == ZYDIS_MNEMONIC_FSUBRP);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_FMUL:
        case ZYDIS_MNEMONIC_FMULP:
        case ZYDIS_MNEMONIC_FIMUL:
            arithmetic(a64::Inst::kIdFmul_v, false, mnemonic == ZYDIS_MNEMONIC_FIMUL, mnemonic == ZYDIS_MNEMONIC_FMULP);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_FDIV:
        case ZYDIS_MNEMONIC_FDIVP:
        case ZYDIS_MNEMONIC_FIDIV:
            arithmetic(a64::Inst::kIdFdiv_v, false, mnemonic == ZYDIS_MNEMONIC_FIDIV, mnemonic == ZYDIS_MNEMONIC_FDIVP);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_FDIVR:
        case ZYDIS_MNEMONIC_FDIVRP:
        case ZYDIS_MNEMONIC_FIDIVR:
            arithmetic(a64::Inst::kIdFdiv_v, true, mnemonic == ZYDIS_MNEMONIC_FIDIVR, mnemonic == ZYDIS_MNEMONIC_FDIVRP);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_FCOM:
        case ZYDIS_MNEMONIC_FUCOM:
        case ZYDIS_MNEMONIC_FTST:
            compare(false, 0);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_FCOMP:
        case ZYDIS_MNEMONIC_FUCOMP:
            compare(false, 1);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_FCOMPP:
        case ZYDIS_MNEMONIC_FUCOMPP:
            compare(false, 2);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_FICOM:
            compare(true, 0);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_FICOMP:
            compare(true, 1);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_FCOMI:
        case ZYDIS_MNEMONIC_FUCOMI:
            compareIntoFlags(false);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_FCOMIP:
        case ZYDIS_MNEMONIC_FUCOMIP:
            compareIntoFlags(true);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_FNSTSW:
            loadTop();
            m_Assembler.ldrh(a64::w0, contextField(offsetof(ThreadContext, FPUStatus)));
            m_Assembler.orr(a64::w0, a64::w0, a64::w9, a64::lsl(TopShift));
            if (memory)
            {
                address(first);
            }
            write(first, a64::w0, 16);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_FNSTCW:
            address(first);
            m_Assembler.ldrh(a64::w0, contextField(offsetof(ThreadContext, FPUControl)));
            write(first, a64::w0, 16);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_FLDCW:
            address(first);
            load(a64::w0, 16, relaxed(first));
            m_Assembler.strh(a64::w0, contextField(offsetof(ThreadContext, FPUControl)));
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_FNSTENV:
            return helperOn(storeEnvironment, EnvironmentSize);
        case ZYDIS_MNEMONIC_FLDENV:
            return helperOn(loadEnvironment, 0);
        case ZYDIS_MNEMONIC_FNSAVE:
            return helperOn(save, SaveSize);
        case ZYDIS_MNEMONIC_FRSTOR:
            return helperOn(restore, 0);
        case ZYDIS_MNEMONIC_FABS:
            unary(a64::Inst::kIdFabs_v);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_FCHS:
            unary(a64::Inst::kIdFneg_v);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_FSQRT:
            unary(a64::Inst::kIdFsqrt_v);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_FRNDINT: {
            loadTop();
            const a64::Mem top = stackRegister(0, a64::x10);
            m_Assembler.ldr(a64::d0, top);
            roundAsControl(a64::d0, a64::d0);
            m_Assembler.str(a64::d0, top);
            return Outcome::Continue;
        }
        case ZYDIS_MNEMONIC_FSIN:
            return helperOn(sine, 0);
        case ZYDIS_MNEMONIC_FCOS:
            return helperOn(cosine, 0);
        case ZYDIS_MNEMONIC_FSINCOS:
            return helperOn(sineCosine, 0);
        case ZYDIS_MNEMONIC_FPTAN:
            return helperOn(tangent, 0);
        case ZYDIS_MNEMONIC_FPATAN:
            return helperOn(arcTangent, 0);
        case ZYDIS_MNEMONIC_FYL2X:
            return helperOn(logarithm, 0);
        case ZYDIS_MNEMONIC_FYL2XP1:
            return helperOn(logarithmPlusOne, 0);
        case ZYDIS_MNEMONIC_F2XM1:
            return helperOn(exponentMinusOne, 0);
        case ZYDIS_MNEMONIC_FSCALE:
            return helperOn(scale, 0);
        case ZYDIS_MNEMONIC_FPREM:
            return helperOn(partialRemainder, 0);
        case ZYDIS_MNEMONIC_FPREM1:
            return helperOn(partialRemainderNearest, 0);
        case ZYDIS_MNEMONIC_FXAM:
            return helperOn(examine, 0);
        case ZYDIS_MNEMONIC_FXCH: {
            loadTop();
            const a64::Mem top = stackRegister(0, a64::x10);
            const a64::Mem other = stackRegister(stackIndex(first.reg.value), a64::x11);
            m_Assembler.ldr(a64::d0, top);
            m_Assembler.ldr(a64::d1, other);
            m_Assembler.str(a64::d1, top);
            m_Assembler.str(a64::d0, other);
            return Outcome::Continue;
        }
        case ZYDIS_MNEMONIC_FINCSTP:
            loadTop();
            syncTop();
            shiftTop(1);
            fillTop();
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_FDECSTP:
            loadTop();
            syncTop();
            shiftTop(-1);
            fillTop();
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_FFREEP:
            loadTop();
            moveTop(1);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_FCMOVB:
        case ZYDIS_MNEMONIC_FCMOVNB:
        case ZYDIS_MNEMONIC_FCMOVE:
        case ZYDIS_MNEMONIC_FCMOVNE:
        case ZYDIS_MNEMONIC_FCMOVBE:
        case ZYDIS_MNEMONIC_FCMOVNBE:
        case ZYDIS_MNEMONIC_FCMOVU:
        case ZYDIS_MNEMONIC_FCMOVNU: {
            loadTop();
            const a64::Mem top = stackRegister(0, a64::x10);
            m_Assembler.ldr(a64::d0, top);
            m_Assembler.ldr(a64::d1, stackRegister(stackIndex(second.reg.value), a64::x11));
            const std::uint32_t code = moveCondition(mnemonic);
            if (isParityCondition(code))
            {
                // FCMOVU moves where PF is set, the parity's bit 0 clear.
                Label skip = m_Assembler.new_label();
                oddParity(a64::w0);
                code == 0xA ? m_Assembler.tbnz(a64::w0, 0, skip) : m_Assembler.tbz(a64::w0, 0, skip);
                m_Assembler.str(a64::d1, top);
                m_Assembler.bind(skip);
            }
            else
            {
                m_Assembler.fcsel(a64::d0, a64::d1, a64::d0, condition(conditionOf(code)));
                m_Assembler.str(a64::d0, top);
            }
            return Outcome::Continue;
        }
        default:
            return unsupported();
        }
    }
}

#include "translate/aarch64/BlockBuilder.hpp"

#include "translate/aarch64/Flags.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <numbers>

// x87: its registers are the context's DoubleFPR, ST(i) being DoubleFPR[(FPUTop + i) % 8], and
// its status word's C0 to C3 the context's FPUStatus. The control word's precision control is
// not followed, everything being computed in double precision; its rounding control is, where
// it gives integers, by FRNDINT and FIST. Exceptions are masked. Tags are not kept: no
// register is ever empty. What aarch64 has no instruction for, and the 80-bit formats, are host
// functions on the context.
//
// Nothing here touches NZCV but FCOMI and the others that write EFLAGS, as the guest's flags
// may be live across the rest.
namespace bjit::aarch64translation
{
    using namespace aarch64regs;
    using a64::Vec;

    namespace
    {
        constexpr std::uint16_t C0 = 0x0100;
        constexpr std::uint16_t C1 = 0x0200;
        constexpr std::uint16_t C2 = 0x0400;
        constexpr std::uint16_t C3 = 0x4000;
        constexpr std::uint16_t ConditionBits = C0 | C1 | C2 | C3;
        constexpr std::uint16_t InitialControl = 0x037F;
        // ST(i) is written at TOP plus i; TOP is the status word's bits 11 to 13.
        constexpr std::uint32_t TopShift = 11;

        double& st(ThreadContext& context, std::uint32_t i)
        {
            return context.DoubleFPR[(context.FPUTop + i) & 7];
        }

        void push(ThreadContext& context, double value)
        {
            context.FPUTop = (context.FPUTop - 1) & 7;
            st(context, 0) = value;
        }

        void pop(ThreadContext& context)
        {
            context.FPUTop = (context.FPUTop + 1) & 7;
        }

        void setConditions(ThreadContext& context, std::uint16_t bits)
        {
            context.FPUStatus = static_cast<std::uint16_t>((context.FPUStatus & ~ConditionBits) | bits);
        }

        double fromExtended(const std::uint8_t* memory)
        {
            std::uint64_t mantissa;
            std::uint16_t top;
            std::memcpy(&mantissa, memory, 8);
            std::memcpy(&top, memory + 8, 2);
            const bool negative = (top & 0x8000) != 0;
            const std::int32_t exponent = top & 0x7FFF;
            double value;
            if (exponent == 0x7FFF)
            {
                value = (mantissa << 1) == 0 ? std::numeric_limits<double>::infinity() : std::numeric_limits<double>::quiet_NaN();
            }
            else
            {
                // The integer bit is explicit: the mantissa is the value times 2^63.
                value = std::ldexp(static_cast<double>(mantissa), (exponent == 0 ? 1 : exponent) - 16383 - 63);
            }
            return negative ? -value : value;
        }

        void toExtended(double value, std::uint8_t* memory)
        {
            std::uint64_t mantissa = 0;
            std::uint16_t top = std::signbit(value) ? 0x8000 : 0;
            if (std::isnan(value))
            {
                const std::uint64_t bits = std::bit_cast<std::uint64_t>(value);
                mantissa = (std::uint64_t{ 1 } << 63) | ((bits & 0xFFFFFFFFFFFFFull) << 11);
                top |= 0x7FFF;
            }
            else if (std::isinf(value))
            {
                mantissa = std::uint64_t{ 1 } << 63;
                top |= 0x7FFF;
            }
            else if (value != 0)
            {
                int exponent = 0;
                const double fraction = std::frexp(std::fabs(value), &exponent);
                mantissa = static_cast<std::uint64_t>(std::ldexp(fraction, 64));
                top |= static_cast<std::uint16_t>(exponent - 1 + 16383);
            }
            std::memcpy(memory, &mantissa, 8);
            std::memcpy(memory + 8, &top, 2);
        }

        void sine(ThreadContext& context, std::uint8_t*)
        {
            st(context, 0) = std::sin(st(context, 0));
            setConditions(context, 0);
        }

        void cosine(ThreadContext& context, std::uint8_t*)
        {
            st(context, 0) = std::cos(st(context, 0));
            setConditions(context, 0);
        }

        void sineCosine(ThreadContext& context, std::uint8_t*)
        {
            const double angle = st(context, 0);
            st(context, 0) = std::sin(angle);
            push(context, std::cos(angle));
            setConditions(context, 0);
        }

        void tangent(ThreadContext& context, std::uint8_t*)
        {
            st(context, 0) = std::tan(st(context, 0));
            push(context, 1.0);
            setConditions(context, 0);
        }

        void arcTangent(ThreadContext& context, std::uint8_t*)
        {
            st(context, 1) = std::atan2(st(context, 1), st(context, 0));
            pop(context);
        }

        void logarithm(ThreadContext& context, std::uint8_t*)
        {
            st(context, 1) = st(context, 1) * std::log2(st(context, 0));
            pop(context);
        }

        void logarithmPlusOne(ThreadContext& context, std::uint8_t*)
        {
            st(context, 1) = st(context, 1) * std::log1p(st(context, 0)) / std::numbers::ln2;
            pop(context);
        }

        void exponentMinusOne(ThreadContext& context, std::uint8_t*)
        {
            st(context, 0) = std::exp2(st(context, 0)) - 1.0;
        }

        void scale(ThreadContext& context, std::uint8_t*)
        {
            const double by = std::trunc(st(context, 1));
            const int exponent = std::isnan(by) ? 0 : static_cast<int>(std::clamp(by, -100000.0, 100000.0));
            st(context, 0) = std::ldexp(st(context, 0), exponent);
        }

        // FPREM and FPREM1: the remainder, complete, with the quotient's low three bits in C0,
        // C3 and C1.
        void remainder(ThreadContext& context, bool nearest)
        {
            const double dividend = st(context, 0);
            const double divisor = st(context, 1);
            int quotient = 0;
            double result;
            if (nearest)
            {
                result = std::remquo(dividend, divisor, &quotient);
            }
            else
            {
                result = std::fmod(dividend, divisor);
                const double whole = std::trunc(dividend / divisor);
                quotient = std::isfinite(whole) ? static_cast<int>(std::fmod(std::fabs(whole), 8.0)) : 0;
            }
            st(context, 0) = result;
            const auto q = static_cast<std::uint32_t>(std::abs(quotient));
            std::uint16_t bits = 0;
            bits |= (q & 1) != 0 ? C1 : 0;
            bits |= (q & 2) != 0 ? C3 : 0;
            bits |= (q & 4) != 0 ? C0 : 0;
            setConditions(context, bits);
        }

        void partialRemainder(ThreadContext& context, std::uint8_t*)
        {
            remainder(context, false);
        }

        void partialRemainderNearest(ThreadContext& context, std::uint8_t*)
        {
            remainder(context, true);
        }

        void examine(ThreadContext& context, std::uint8_t*)
        {
            const double value = st(context, 0);
            std::uint16_t bits = std::signbit(value) ? C1 : 0;
            switch (std::fpclassify(value))
            {
            case FP_NAN:
                bits |= C0;
                break;
            case FP_INFINITE:
                bits |= C2 | C0;
                break;
            case FP_ZERO:
                bits |= C3;
                break;
            case FP_SUBNORMAL:
                bits |= C3 | C2;
                break;
            default:
                bits |= C2;
                break;
            }
            setConditions(context, bits);
        }

        void loadExtended(ThreadContext& context, std::uint8_t* memory)
        {
            push(context, fromExtended(memory));
        }

        void storeExtended(ThreadContext& context, std::uint8_t* memory)
        {
            toExtended(st(context, 0), memory);
        }

        void storeExtendedPop(ThreadContext& context, std::uint8_t* memory)
        {
            toExtended(st(context, 0), memory);
            pop(context);
        }

        // FBLD and FBSTP: 18 packed BCD digits, the low ones first, and the sign in the
        // tenth byte's top bit.
        void loadDecimal(ThreadContext& context, std::uint8_t* memory)
        {
            double value = 0;
            for (std::int32_t i = 8; i >= 0; i--)
            {
                value = value * 100 + (memory[i] >> 4) * 10 + (memory[i] & 0xF);
            }
            push(context, (memory[9] & 0x80) != 0 ? -value : value);
        }

        void storeDecimalPop(ThreadContext& context, std::uint8_t* memory)
        {
            const double value = std::nearbyint(st(context, 0));
            auto magnitude = static_cast<std::uint64_t>(std::fabs(value));
            for (std::uint32_t i = 0; i < 9; i++)
            {
                const auto low = static_cast<std::uint8_t>(magnitude % 10);
                magnitude /= 10;
                const auto high = static_cast<std::uint8_t>(magnitude % 10);
                magnitude /= 10;
                memory[i] = static_cast<std::uint8_t>((high << 4) | low);
            }
            memory[9] = std::signbit(value) ? 0x80 : 0;
            pop(context);
        }

        // The 28-byte environment of 32-bit protected mode: control, status and tag words,
        // each in a doubleword, then the last instruction and operand pointers, kept zero.
        constexpr std::uint32_t EnvironmentSize = 28;
        constexpr std::uint32_t SaveSize = EnvironmentSize + 8 * 10;

        void writeEnvironment(ThreadContext& context, std::uint8_t* memory)
        {
            std::memset(memory, 0, EnvironmentSize);
            const auto status = static_cast<std::uint16_t>(context.FPUStatus | (context.FPUTop << TopShift));
            std::memcpy(memory, &context.FPUControl, 2);
            std::memcpy(memory + 4, &status, 2);
        }

        void readEnvironment(ThreadContext& context, const std::uint8_t* memory)
        {
            std::uint16_t status;
            std::memcpy(&context.FPUControl, memory, 2);
            std::memcpy(&status, memory + 4, 2);
            context.FPUStatus = static_cast<std::uint16_t>(status & ConditionBits);
            context.FPUTop = (status >> TopShift) & 7;
        }

        void initialize(ThreadContext& context)
        {
            context.FPUControl = InitialControl;
            context.FPUStatus = 0;
            context.FPUTop = 0;
        }

        // FNSTENV also masks every exception, which they are here already.
        void storeEnvironment(ThreadContext& context, std::uint8_t* memory)
        {
            writeEnvironment(context, memory);
            context.FPUControl |= 0x3F;
        }

        void loadEnvironment(ThreadContext& context, std::uint8_t* memory)
        {
            readEnvironment(context, memory);
        }

        void save(ThreadContext& context, std::uint8_t* memory)
        {
            writeEnvironment(context, memory);
            for (std::uint32_t i = 0; i < 8; i++)
            {
                toExtended(st(context, i), memory + EnvironmentSize + i * 10);
            }
            initialize(context);
        }

        void restore(ThreadContext& context, std::uint8_t* memory)
        {
            readEnvironment(context, memory);
            for (std::uint32_t i = 0; i < 8; i++)
            {
                st(context, i) = fromExtended(memory + EnvironmentSize + i * 10);
            }
        }

        // The i386 condition code an FCMOVcc moves on.
        std::uint32_t moveCondition(ZydisMnemonic mnemonic)
        {
            switch (mnemonic)
            {
            case ZYDIS_MNEMONIC_FCMOVB:
                return 0x2;
            case ZYDIS_MNEMONIC_FCMOVNB:
                return 0x3;
            case ZYDIS_MNEMONIC_FCMOVE:
                return 0x4;
            case ZYDIS_MNEMONIC_FCMOVNE:
                return 0x5;
            case ZYDIS_MNEMONIC_FCMOVBE:
                return 0x6;
            case ZYDIS_MNEMONIC_FCMOVNBE:
                return 0x7;
            case ZYDIS_MNEMONIC_FCMOVU:
                return 0xA;
            default:
                return 0xB;
            }
        }

        std::uint32_t stackIndex(ZydisRegister reg)
        {
            return static_cast<std::uint32_t>(reg - ZYDIS_REGISTER_ST0);
        }
    }

    void BlockBuilder::loadTop()
    {
        m_Assembler.ldr(a64::w9, contextField(offsetof(ThreadContext, FPUTop)));
    }

    a64::Mem BlockBuilder::stackRegister(std::uint32_t index, const Gp& scratch)
    {
        if (index == 0)
        {
            m_Assembler.add(scratch.x(), Context, a64::w9, a64::uxtw(3));
        }
        else
        {
            m_Assembler.add(scratch.w(), a64::w9, index);
            m_Assembler.and_(scratch.w(), scratch.w(), 7);
            m_Assembler.add(scratch.x(), Context, scratch.w(), a64::uxtw(3));
        }
        return a64::ptr(scratch.x(), static_cast<std::int32_t>(offsetof(ThreadContext, DoubleFPR)));
    }

    void BlockBuilder::moveTop(std::int32_t by)
    {
        by < 0 ? m_Assembler.sub(a64::w9, a64::w9, -by) : m_Assembler.add(a64::w9, a64::w9, by);
        m_Assembler.and_(a64::w9, a64::w9, 7);
        m_Assembler.str(a64::w9, contextField(offsetof(ThreadContext, FPUTop)));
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

    void BlockBuilder::callHelper(X87Helper helper, bool memory)
    {
        // A host call keeps X19 to X28 and V8 to V15's low halves; the rest of the guest's
        // state, the parity register, the write marks, NZCV and the XMM and MMX registers,
        // waits on the stack, which is the host's.
        constexpr std::int32_t VectorBytes = 16 * 16;
        constexpr std::int32_t FrameBytes = VectorBytes + 32;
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
    }

    Outcome BlockBuilder::helperOn(X87Helper helper, std::uint32_t writes)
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
        case ZYDIS_MNEMONIC_FFREE:
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_FNINIT:
            m_Assembler.mov(a64::w0, InitialControl);
            m_Assembler.strh(a64::w0, contextField(offsetof(ThreadContext, FPUControl)));
            m_Assembler.strh(a64::wzr, contextField(offsetof(ThreadContext, FPUStatus)));
            m_Assembler.str(a64::wzr, contextField(offsetof(ThreadContext, FPUTop)));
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
            moveTop(1);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_FDECSTP:
            loadTop();
            moveTop(-1);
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

#include "lift/i386/GuestLayout.hpp"
#include "lift/i386/Lifter.hpp"
#include "lift/i386/X87Constant.hpp"

// x87, as the slots FPR, FPUTop, FPUTags, C0 to C3 and FPUControl hold it: its registers
// are f80s, ST(i) being FPR (FPUTop + i) modulo 8, and its arithmetic is f80's, rounding in
// the control word, as its precision and rounding control say, as do stores of floats, and
// FRNDINT and FIST as its rounding control says. Tags are kept as the i386 keeps them: a register written
// is valid, one popped or freed empty. Exceptions are masked, and the stack faults their
// masks leave are not: a push overwrites ST(7) whatever its tag, and an empty register
// reads as whatever it last held.
namespace bjit::lift
{
    using bil::Opcode;
    using bil::Type;
    using bil::Value;

    namespace
    {
        constexpr std::uint64_t InitialControl = 0x037F;
        // The control word's bits FLDCW keeps, and its reserved bit 6, which reads as set.
        constexpr std::uint64_t ControlKept = 0x1F3F;
        constexpr std::uint64_t ControlSet = 0x0040;
        // The 28-byte environment of 32-bit protected mode: control, status and tag words,
        // each in a doubleword, then the last instruction and operand pointers, kept zero.
        constexpr std::uint32_t EnvironmentSize = 28;
        constexpr std::uint32_t ExtendedSize = 10;
        // TOP is the status word's bits 11 to 13.
        constexpr std::uint32_t TopShift = 11;

        std::uint32_t stackIndex(ZydisRegister reg)
        {
            return static_cast<std::uint32_t>(reg - ZYDIS_REGISTER_ST0);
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
    }

    Value Lifter::floatConstant(const X87Constant& value)
    {
        return b().constant80(value.Significand, value.Top);
    }

    Value Lifter::stackTop()
    {
        return b().getState(slots::FPUTop);
    }

    Value Lifter::stackPosition(Value top, std::uint32_t index)
    {
        return index == 0 ? top : b().binary(Opcode::Add, top, constant(32, index));
    }

    Value Lifter::readStack(Value top, std::uint32_t index)
    {
        return b().getStateAt(slots::FPR, stackPosition(top, index));
    }

    void Lifter::writeStack(Value top, std::uint32_t index, Value value)
    {
        const Value position = stackPosition(top, index);
        b().setStateAt(slots::FPR, position, value);
        setTag(position, true);
    }

    void Lifter::storeStack(Value top, std::uint32_t index, Value value)
    {
        b().setStateAt(slots::FPR, stackPosition(top, index), value);
    }

    void Lifter::setTag(Value position, bool valid)
    {
        const Value tags = b().getState(slots::FPUTags);
        const Value bit = b().binary(Opcode::ShiftLeft, constant(8, 1), truncate(b().binary(Opcode::And, position, constant(32, 7)), 8));
        b().setState(slots::FPUTags, valid ? b().binary(Opcode::Or, tags, bit) : b().binary(Opcode::And, tags, b().unary(Opcode::Not, bit)));
    }

    Value Lifter::moveTop(Value top, std::int32_t by)
    {
        const Value moved = b().binary(Opcode::And, b().binary(Opcode::Add, top, constant(32, static_cast<std::uint32_t>(by))), constant(32, 7));
        b().setState(slots::FPUTop, moved);
        return moved;
    }

    void Lifter::popStack(Value top, std::uint32_t count)
    {
        for (std::uint32_t i = 0; i < count; i++)
        {
            setTag(stackPosition(top, i), false);
        }
        moveTop(top, static_cast<std::int32_t>(count));
    }

    void Lifter::pushStack(Value value)
    {
        writeStack(moveTop(stackTop(), -1), 0, value);
    }

    Value Lifter::loadReal(const ZydisDecodedOperand& operand)
    {
        const Value at = address(operand);
        switch (operand.size)
        {
        case 32:
            return b().emit(Opcode::FConvert, Type::F80, { b().load(Type::F32, at, ordering(operand)), b().getState(slots::FPUControl) });
        case 64:
            return b().emit(Opcode::FConvert, Type::F80, { b().load(Type::F64, at, ordering(operand)), b().getState(slots::FPUControl) });
        default: {
            const Value significand = b().load(Type::I64, at, ordering(operand));
            const Value top = b().load(Type::I16, b().binary(Opcode::Add, at, constant(32, 8)), ordering(operand));
            return b().emit(Opcode::UnpackF80, Type::F80, { significand, top });
        }
        }
    }

    void Lifter::storeReal(Value at, Value value, std::uint32_t width, bil::Ordering order)
    {
        switch (width)
        {
        case 32:
            b().store(at, b().emit(Opcode::FConvert, Type::F32, { value, b().getState(slots::FPUControl) }), order);
            break;
        case 64:
            b().store(at, b().emit(Opcode::FConvert, Type::F64, { value, b().getState(slots::FPUControl) }), order);
            break;
        default:
            b().store(at, b().emit(Opcode::PackF80Low, Type::I64, { value }), order);
            b().store(b().binary(Opcode::Add, at, constant(32, 8)), b().emit(Opcode::PackF80High, Type::I16, { value }), order);
            break;
        }
    }

    Value Lifter::loadInteger(const ZydisDecodedOperand& operand)
    {
        const Value value = b().load(typeOfWidth(operand.size), address(operand), ordering(operand));
        return b().emit(Opcode::IntToFloat, Type::F80, { value, roundingMode() });
    }

    Value Lifter::rounded(Opcode code, Value left, Value right)
    {
        return b().emit(code, Type::F80, { left, right, b().getState(slots::FPUControl) });
    }

    Value Lifter::squareRoot(Value value)
    {
        return b().emit(Opcode::FSqrt, Type::F80, { value, b().getState(slots::FPUControl) });
    }

    Value Lifter::signOf(Value value)
    {
        return bit(b().emit(Opcode::PackF80High, Type::I16, { value }), 15);
    }

    Value Lifter::roundingMode()
    {
        // RC, the control word's bits 10 and 11, in FRound's order.
        return b().extract(Type::I32, b().getState(slots::FPUControl), 10, 2);
    }

    void Lifter::setConditions(bool c0, bool c1, bool c2, bool c3)
    {
        setFlag(slots::C0, c0);
        setFlag(slots::C1, c1);
        setFlag(slots::C2, c2);
        setFlag(slots::C3, c3);
    }

    void Lifter::compareStatus(Value left, Value right)
    {
        // C3, C2 and C0: 000 greater, 001 less, 100 equal, 111 unordered; C1 clear.
        const Value unordered = b().compare(Opcode::FCmpUnordered, left, right);
        setFlag(slots::C0, b().binary(Opcode::Or, b().compare(Opcode::FCmpLess, left, right), unordered));
        setFlag(slots::C1, false);
        setFlag(slots::C2, unordered);
        setFlag(slots::C3, b().binary(Opcode::Or, b().compare(Opcode::FCmpEqual, left, right), unordered));
    }

    void Lifter::compareFlags(Value left, Value right)
    {
        // As COMISS sets them: ZF, PF and CF 111 unordered, 100 equal, 001 less; the other
        // arithmetic flags clear.
        const Value unordered = b().compare(Opcode::FCmpUnordered, left, right);
        setFlag(slots::ZF, b().binary(Opcode::Or, b().compare(Opcode::FCmpEqual, left, right), unordered));
        setFlag(slots::PF, unordered);
        setFlag(slots::CF, b().binary(Opcode::Or, b().compare(Opcode::FCmpLess, left, right), unordered));
        setFlag(slots::OF, false);
        setFlag(slots::SF, false);
        setFlag(slots::AF, false);
    }

    Value Lifter::statusWord()
    {
        const auto at = [&](std::uint32_t slot, std::uint32_t shift)
        {
            return b().binary(Opcode::ShiftLeft, fromBit(flag(slot), 16), constant(16, shift));
        };
        const Value top = b().binary(Opcode::ShiftLeft, truncate(stackTop(), 16), constant(16, TopShift));
        Value status = b().binary(Opcode::Or, at(slots::C0, 8), at(slots::C1, 9));
        status = b().binary(Opcode::Or, status, at(slots::C2, 10));
        status = b().binary(Opcode::Or, status, at(slots::C3, 14));
        return b().binary(Opcode::Or, status, top);
    }

    void Lifter::setStatusWord(Value status)
    {
        setFlag(slots::C0, bit(status, 8));
        setFlag(slots::C1, bit(status, 9));
        setFlag(slots::C2, bit(status, 10));
        setFlag(slots::C3, bit(status, 14));
        b().setState(slots::FPUTop, b().extract(Type::I32, status, TopShift, 3));
    }

    void Lifter::storeEnvironment(Value at, bil::Ordering order)
    {
        const Value zero = constant(32, 0);
        // The control, status and tag words in doublewords whose upper halves, reserved,
        // the i386 writes all ones.
        const auto word = [&](Value value)
        {
            return b().binary(Opcode::Or, zeroExtend(value, 32), constant(32, 0xFFFF0000));
        };
        b().store(at, word(b().getState(slots::FPUControl)), order);
        b().store(b().binary(Opcode::Add, at, constant(32, 4)), word(statusWord()), order);
        // The tag word: two bits a physical register, 11 where it is empty.
        const Value tags = b().getState(slots::FPUTags);
        Value tagWord = constant(16, 0);
        for (std::uint32_t i = 0; i < 8; i++)
        {
            const Value tag = b().select(bit(tags, i), classTag(b().getStateAt(slots::FPR, constant(32, i))), constant(16, 3));
            tagWord = b().binary(Opcode::Or, tagWord, b().binary(Opcode::ShiftLeft, tag, constant(16, i * 2)));
        }
        b().store(b().binary(Opcode::Add, at, constant(32, 8)), word(tagWord), order);
        for (std::uint32_t offset = 12; offset < EnvironmentSize; offset += 4)
        {
            b().store(b().binary(Opcode::Add, at, constant(32, offset)), zero, order);
        }
    }

    Value Lifter::classTag(Value value)
    {
        // 01 zero; 10 NaN, infinity or denormal; 00 the rest.
        const Value magnitude = b().unary(Opcode::FAbs, value);
        const Value zero = b().compare(Opcode::FCmpEqual, value, floatConstant(x87constants::Zero));
        const Value nan = b().compare(Opcode::FCmpUnordered, value, value);
        const Value infinite = b().compare(Opcode::FCmpEqual, magnitude, floatConstant(x87constants::Infinity));
        const Value tiny = b().compare(Opcode::FCmpLess, magnitude, floatConstant(x87constants::LeastNormal));
        const Value special = b().binary(Opcode::Or, b().binary(Opcode::Or, nan, infinite), b().binary(Opcode::And, tiny, b().unary(Opcode::Not, zero)));
        return b().select(zero, constant(16, 1), b().select(special, constant(16, 2), constant(16, 0)));
    }

    Value Lifter::controlWord(Value loaded)
    {
        return b().binary(Opcode::Or, b().binary(Opcode::And, loaded, constant(16, ControlKept)), constant(16, ControlSet));
    }

    void Lifter::loadEnvironment(Value at, bil::Ordering order)
    {
        b().setState(slots::FPUControl, controlWord(b().load(Type::I16, at, order)));
        setStatusWord(b().load(Type::I16, b().binary(Opcode::Add, at, constant(32, 4)), order));
        // A register is valid where its two bits are not 11.
        const Value word = b().load(Type::I16, b().binary(Opcode::Add, at, constant(32, 8)), order);
        Value tags = constant(8, 0);
        for (std::uint32_t i = 0; i < 8; i++)
        {
            const Value pair = b().extract(Type::I16, word, i * 2, 2);
            const Value valid = fromBit(b().compare(Opcode::NotEqual, pair, constant(16, 3)), 8);
            tags = b().binary(Opcode::Or, tags, b().binary(Opcode::ShiftLeft, valid, constant(8, i)));
        }
        b().setState(slots::FPUTags, tags);
    }

    void Lifter::initializeFPU()
    {
        b().setState(slots::FPUControl, constant(16, InitialControl));
        b().setState(slots::FPUTop, constant(32, 0));
        b().setState(slots::FPUTags, constant(8, 0));
        setConditions(false, false, false, false);
    }

    void Lifter::loadDecimal(const ZydisDecodedOperand& operand)
    {
        // 18 packed BCD digits, the low ones first, and the sign in the tenth byte's top
        // bit.
        const Value at = address(operand);
        Value value = constant(64, 0);
        for (std::int32_t i = 8; i >= 0; i--)
        {
            const Value byte = zeroExtend(b().load(Type::I8, b().binary(Opcode::Add, at, constant(32, static_cast<std::uint32_t>(i))), ordering(operand)), 64);
            const Value high = b().binary(Opcode::ShiftRight, byte, constant(64, 4));
            const Value low = b().binary(Opcode::And, byte, constant(64, 0xF));
            value = b().binary(Opcode::Mul, value, constant(64, 100));
            value = b().binary(Opcode::Add, value, b().binary(Opcode::Add, b().binary(Opcode::Mul, high, constant(64, 10)), low));
        }
        const Value magnitude = b().emit(Opcode::IntToFloat, Type::F80, { value, roundingMode() });
        const Value sign = bit(b().load(Type::I8, b().binary(Opcode::Add, at, constant(32, 9)), ordering(operand)), 7);
        pushStack(b().select(sign, b().unary(Opcode::FNeg, magnitude), magnitude));
    }

    void Lifter::storeDecimal(const ZydisDecodedOperand& operand)
    {
        const Value at = address(operand);
        const Value top = stackTop();
        const Value rounded = b().emit(Opcode::FRound, Type::F80, { readStack(top, 0), constant(32, 0) });
        Value magnitude = b().emit(Opcode::FloatToInt, Type::I64, { b().unary(Opcode::FAbs, rounded) });
        const Value ten = constant(64, 10);
        for (std::uint32_t i = 0; i < 9; i++)
        {
            const Value low = b().binary(Opcode::RemUnsigned, magnitude, ten);
            magnitude = b().binary(Opcode::DivUnsigned, magnitude, ten);
            const Value high = b().binary(Opcode::RemUnsigned, magnitude, ten);
            magnitude = b().binary(Opcode::DivUnsigned, magnitude, ten);
            const Value byte = truncate(b().binary(Opcode::Or, b().binary(Opcode::ShiftLeft, high, constant(64, 4)), low), 8);
            b().store(b().binary(Opcode::Add, at, constant(32, i)), byte, ordering(operand));
        }
        const Value sign = signOf(rounded);
        b().store(b().binary(Opcode::Add, at, constant(32, 9)), b().select(sign, constant(8, 0x80), constant(8, 0)), ordering(operand));
        popStack(top, 1);
    }

    void Lifter::partialRemainder(bool nearest)
    {
        // The remainder, complete, with the quotient's low three bits in C0, C3 and C1.
        const Value top = stackTop();
        const Value dividend = readStack(top, 0);
        const Value divisor = readStack(top, 1);
        writeStack(top, 0, b().binary(nearest ? Opcode::FRemNearest : Opcode::FRem, dividend, divisor));
        // The quotient at 64 bits, to nearest, whatever the control word says.
        const Value quotientAt64 = b().emit(Opcode::FDiv, Type::F80, { dividend, divisor, constant(16, InitialControl) });
        const Value whole = b().emit(Opcode::FRound, Type::F80, { quotientAt64, constant(32, nearest ? 0 : 3) });
        // Out of range, the quotient's bits are those of the most negative i32: zero.
        const Value low = b().binary(Opcode::FRem, b().unary(Opcode::FAbs, whole), floatConstant(x87constants::Eight));
        const Value quotient = b().emit(Opcode::FloatToInt, Type::I32, { low });
        setFlag(slots::C0, bit(quotient, 2));
        setFlag(slots::C1, bit(quotient, 0));
        setFlag(slots::C2, false);
        setFlag(slots::C3, bit(quotient, 1));
    }

    void Lifter::examine()
    {
        const Value top = stackTop();
        const Value value = readStack(top, 0);
        const Value magnitude = b().unary(Opcode::FAbs, value);
        const Value nan = b().compare(Opcode::FCmpUnordered, value, value);
        const Value infinite = b().compare(Opcode::FCmpEqual, magnitude, floatConstant(x87constants::Infinity));
        const Value zero = b().compare(Opcode::FCmpEqual, value, floatConstant(x87constants::Zero));
        const Value tiny = b().compare(Opcode::FCmpLess, magnitude, floatConstant(x87constants::LeastNormal));
        const Value subnormal = b().binary(Opcode::And, tiny, b().unary(Opcode::Not, zero));
        const Value tagBit = b().binary(Opcode::ShiftLeft, constant(8, 1), truncate(top, 8));
        const Value empty = b().compare(Opcode::Equal, b().binary(Opcode::And, b().getState(slots::FPUTags), tagBit), constant(8, 0));
        // C3, C2 and C0: 001 NaN, 010 normal, 011 infinity, 100 zero, 110 denormal, 101
        // empty; C1 the sign.
        setFlag(slots::C0, b().binary(Opcode::Or, b().binary(Opcode::Or, nan, infinite), empty));
        setFlag(slots::C1, signOf(value));
        setFlag(slots::C2, b().binary(Opcode::And, b().unary(Opcode::Not, b().binary(Opcode::Or, nan, zero)), b().unary(Opcode::Not, empty)));
        setFlag(slots::C3, b().binary(Opcode::Or, b().binary(Opcode::Or, zero, subnormal), empty));
    }

    Outcome Lifter::x87()
    {
        const ZydisMnemonic mnemonic = instruction().mnemonic;
        const ZydisDecodedOperand& first = operand(0);
        const ZydisDecodedOperand& second = operand(1);
        const std::uint32_t visible = instruction().operand_count_visible;
        const bool memory = visible >= 1 && first.type == ZYDIS_OPERAND_TYPE_MEMORY;

        // FADD and the others: ST(0) operation= memory, or the first register operation= the second;
        // reversed, the other way round.
        const auto arithmetic = [&](Opcode code, bool reversed, bool integer, bool popAfter)
        {
            Value top;
            Value left;
            Value right;
            std::uint32_t target = 0;
            if (memory)
            {
                right = integer ? loadInteger(first) : loadReal(first);
                top = stackTop();
                left = readStack(top, 0);
            }
            else
            {
                top = stackTop();
                target = stackIndex(first.reg.value);
                left = readStack(top, target);
                right = readStack(top, stackIndex(second.reg.value));
            }
            writeStack(top, target, reversed ? rounded(code, right, left) : rounded(code, left, right));
            if (popAfter)
            {
                popStack(top, 1);
            }
        };
        // FCOM and the others: ST(0) against memory, a register, ST(1) or zero.
        const auto compare = [&](bool integer, std::int32_t pops)
        {
            Value right;
            if (memory)
            {
                right = integer ? loadInteger(first) : loadReal(first);
            }
            const Value top = stackTop();
            if (mnemonic == ZYDIS_MNEMONIC_FTST)
            {
                right = floatConstant(x87constants::Zero);
            }
            else if (!memory)
            {
                right = readStack(top, visible >= 1 ? stackIndex(first.reg.value) : 1);
            }
            compareStatus(readStack(top, 0), right);
            if (pops != 0)
            {
                popStack(top, static_cast<std::uint32_t>(pops));
            }
        };
        // ST(0) = operation(ST(0)), and C0 to C3 cleared, as the transcendentals leave them.
        const auto transcendental = [&](Opcode code)
        {
            const Value top = stackTop();
            writeStack(top, 0, b().unary(code, readStack(top, 0)));
            setConditions(false, false, false, false);
        };
        // ST(1) = operation(ST(1), ST(0)), popped.
        const auto intoSecond = [&](const auto& operation)
        {
            const Value top = stackTop();
            writeStack(top, 1, operation(readStack(top, 1), readStack(top, 0)));
            popStack(top, 1);
        };
        const auto storeInteger = [&](bool popAfter, bool truncate)
        {
            const Value top = stackTop();
            Value value = readStack(top, 0);
            if (!truncate)
            {
                value = b().emit(Opcode::FRound, Type::F80, { value, roundingMode() });
            }
            b().store(address(first), b().emit(Opcode::FloatToInt, typeOfWidth(first.size), { value }), ordering(first));
            if (popAfter)
            {
                popStack(top, 1);
            }
        };

        switch (mnemonic)
        {
        case ZYDIS_MNEMONIC_FWAIT:
        case ZYDIS_MNEMONIC_FNOP:
        case ZYDIS_MNEMONIC_FNCLEX:
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_FFREE:
            setTag(stackPosition(stackTop(), stackIndex(first.reg.value)), false);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_FNINIT:
            initializeFPU();
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_FLD:
            if (memory)
            {
                pushStack(loadReal(first));
            }
            else
            {
                const Value top = stackTop();
                const Value value = readStack(top, stackIndex(first.reg.value));
                writeStack(moveTop(top, -1), 0, value);
            }
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_FILD:
            pushStack(loadInteger(first));
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_FBLD:
            loadDecimal(first);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_FLD1:
            pushStack(floatConstant(x87constants::One));
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_FLDZ:
            pushStack(floatConstant(x87constants::Zero));
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_FLDPI:
            pushStack(floatConstant(x87constants::Pi));
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_FLDL2E:
            pushStack(floatConstant(x87constants::Log2E));
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_FLDL2T:
            pushStack(floatConstant(x87constants::Log2Ten));
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_FLDLG2:
            pushStack(floatConstant(x87constants::Log10Two));
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_FLDLN2:
            pushStack(floatConstant(x87constants::Ln2));
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_FST:
        case ZYDIS_MNEMONIC_FSTP: {
            const Value top = stackTop();
            const Value value = readStack(top, 0);
            if (memory)
            {
                storeReal(address(first), value, first.size, ordering(first));
            }
            else
            {
                writeStack(top, stackIndex(first.reg.value), value);
            }
            if (mnemonic == ZYDIS_MNEMONIC_FSTP)
            {
                popStack(top, 1);
            }
            return Outcome::Continue;
        }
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
            storeDecimal(first);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_FADD:
        case ZYDIS_MNEMONIC_FADDP:
        case ZYDIS_MNEMONIC_FIADD:
            arithmetic(Opcode::FAdd, false, mnemonic == ZYDIS_MNEMONIC_FIADD, mnemonic == ZYDIS_MNEMONIC_FADDP);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_FSUB:
        case ZYDIS_MNEMONIC_FSUBP:
        case ZYDIS_MNEMONIC_FISUB:
            arithmetic(Opcode::FSub, false, mnemonic == ZYDIS_MNEMONIC_FISUB, mnemonic == ZYDIS_MNEMONIC_FSUBP);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_FSUBR:
        case ZYDIS_MNEMONIC_FSUBRP:
        case ZYDIS_MNEMONIC_FISUBR:
            arithmetic(Opcode::FSub, true, mnemonic == ZYDIS_MNEMONIC_FISUBR, mnemonic == ZYDIS_MNEMONIC_FSUBRP);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_FMUL:
        case ZYDIS_MNEMONIC_FMULP:
        case ZYDIS_MNEMONIC_FIMUL:
            arithmetic(Opcode::FMul, false, mnemonic == ZYDIS_MNEMONIC_FIMUL, mnemonic == ZYDIS_MNEMONIC_FMULP);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_FDIV:
        case ZYDIS_MNEMONIC_FDIVP:
        case ZYDIS_MNEMONIC_FIDIV:
            arithmetic(Opcode::FDiv, false, mnemonic == ZYDIS_MNEMONIC_FIDIV, mnemonic == ZYDIS_MNEMONIC_FDIVP);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_FDIVR:
        case ZYDIS_MNEMONIC_FDIVRP:
        case ZYDIS_MNEMONIC_FIDIVR:
            arithmetic(Opcode::FDiv, true, mnemonic == ZYDIS_MNEMONIC_FIDIVR, mnemonic == ZYDIS_MNEMONIC_FDIVRP);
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
        case ZYDIS_MNEMONIC_FCOMIP:
        case ZYDIS_MNEMONIC_FUCOMIP: {
            const Value top = stackTop();
            compareFlags(readStack(top, 0), readStack(top, stackIndex(second.reg.value)));
            if (mnemonic == ZYDIS_MNEMONIC_FCOMIP || mnemonic == ZYDIS_MNEMONIC_FUCOMIP)
            {
                popStack(top, 1);
            }
            return Outcome::Continue;
        }
        case ZYDIS_MNEMONIC_FNSTSW:
            write(place(first), statusWord());
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_FNSTCW:
            b().store(address(first), b().getState(slots::FPUControl), ordering(first));
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_FLDCW:
            b().setState(slots::FPUControl, controlWord(b().load(Type::I16, address(first), ordering(first))));
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_FNSTENV: {
            // FNSTENV also masks every exception, which they are here already.
            storeEnvironment(address(first), ordering(first));
            b().setState(slots::FPUControl, b().binary(Opcode::Or, b().getState(slots::FPUControl), constant(16, 0x3F)));
            return Outcome::Continue;
        }
        case ZYDIS_MNEMONIC_FLDENV:
            loadEnvironment(address(first), ordering(first));
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_FNSAVE: {
            const Value at = address(first);
            storeEnvironment(at, ordering(first));
            const Value top = stackTop();
            for (std::uint32_t i = 0; i < 8; i++)
            {
                storeReal(b().binary(Opcode::Add, at, constant(32, EnvironmentSize + i * ExtendedSize)), readStack(top, i), 80, ordering(first));
            }
            initializeFPU();
            return Outcome::Continue;
        }
        case ZYDIS_MNEMONIC_FRSTOR: {
            const Value at = address(first);
            loadEnvironment(at, ordering(first));
            const Value top = stackTop();
            for (std::uint32_t i = 0; i < 8; i++)
            {
                const Value element = b().binary(Opcode::Add, at, constant(32, EnvironmentSize + i * ExtendedSize));
                const Value significand = b().load(Type::I64, element, ordering(first));
                const Value exponent = b().load(Type::I16, b().binary(Opcode::Add, element, constant(32, 8)), ordering(first));
                storeStack(top, i, b().emit(Opcode::UnpackF80, Type::F80, { significand, exponent }));
            }
            return Outcome::Continue;
        }
        case ZYDIS_MNEMONIC_FABS:
        case ZYDIS_MNEMONIC_FCHS:
        case ZYDIS_MNEMONIC_FSQRT: {
            // FSQRT rounds in the control word; FABS and FCHS are exact.
            const Value top = stackTop();
            const Value value = readStack(top, 0);
            if (mnemonic == ZYDIS_MNEMONIC_FSQRT)
            {
                writeStack(top, 0, squareRoot(value));
            }
            else
            {
                writeStack(top, 0, b().unary(mnemonic == ZYDIS_MNEMONIC_FABS ? Opcode::FAbs : Opcode::FNeg, value));
            }
            return Outcome::Continue;
        }
        case ZYDIS_MNEMONIC_FRNDINT: {
            const Value top = stackTop();
            writeStack(top, 0, b().emit(Opcode::FRound, Type::F80, { readStack(top, 0), roundingMode() }));
            return Outcome::Continue;
        }
        case ZYDIS_MNEMONIC_FSIN:
            transcendental(Opcode::FSin);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_FCOS:
            transcendental(Opcode::FCos);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_FSINCOS: {
            const Value top = stackTop();
            const Value angle = readStack(top, 0);
            writeStack(top, 0, b().unary(Opcode::FSin, angle));
            writeStack(moveTop(top, -1), 0, b().unary(Opcode::FCos, angle));
            setConditions(false, false, false, false);
            return Outcome::Continue;
        }
        case ZYDIS_MNEMONIC_FPTAN: {
            const Value top = stackTop();
            writeStack(top, 0, b().unary(Opcode::FTan, readStack(top, 0)));
            writeStack(moveTop(top, -1), 0, floatConstant(x87constants::One));
            setConditions(false, false, false, false);
            return Outcome::Continue;
        }
        case ZYDIS_MNEMONIC_FPATAN:
            intoSecond([&](Value y, Value x)
            {
                return b().binary(Opcode::FAtan2, y, x);
            });
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_FYL2X:
            intoSecond([&](Value y, Value x)
            {
                return rounded(Opcode::FMul, y, b().unary(Opcode::FLog2, x));
            });
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_FYL2XP1:
            intoSecond([&](Value y, Value x)
            {
                return rounded(Opcode::FMul, y, b().unary(Opcode::FLog2, rounded(Opcode::FAdd, x, floatConstant(x87constants::One))));
            });
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_F2XM1: {
            const Value top = stackTop();
            writeStack(top, 0, rounded(Opcode::FSub, b().unary(Opcode::FExp2, readStack(top, 0)), floatConstant(x87constants::One)));
            return Outcome::Continue;
        }
        case ZYDIS_MNEMONIC_FSCALE: {
            const Value top = stackTop();
            writeStack(top, 0, b().binary(Opcode::FScale, readStack(top, 0), readStack(top, 1)));
            return Outcome::Continue;
        }
        case ZYDIS_MNEMONIC_FPREM:
        case ZYDIS_MNEMONIC_FPREM1:
            partialRemainder(mnemonic == ZYDIS_MNEMONIC_FPREM1);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_FXAM:
            examine();
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_FXCH: {
            const Value top = stackTop();
            const std::uint32_t other = stackIndex(first.reg.value);
            const Value value = readStack(top, 0);
            writeStack(top, 0, readStack(top, other));
            writeStack(top, other, value);
            return Outcome::Continue;
        }
        case ZYDIS_MNEMONIC_FINCSTP:
            moveTop(stackTop(), 1);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_FFREEP:
            popStack(stackTop(), 1);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_FDECSTP:
            moveTop(stackTop(), -1);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_FCMOVB:
        case ZYDIS_MNEMONIC_FCMOVNB:
        case ZYDIS_MNEMONIC_FCMOVE:
        case ZYDIS_MNEMONIC_FCMOVNE:
        case ZYDIS_MNEMONIC_FCMOVBE:
        case ZYDIS_MNEMONIC_FCMOVNBE:
        case ZYDIS_MNEMONIC_FCMOVU:
        case ZYDIS_MNEMONIC_FCMOVNU: {
            const Value top = stackTop();
            const Value moved = b().select(condition(moveCondition(mnemonic)), readStack(top, stackIndex(second.reg.value)), readStack(top, 0));
            writeStack(top, 0, moved);
            return Outcome::Continue;
        }
        default:
            return unsupported();
        }
    }
}

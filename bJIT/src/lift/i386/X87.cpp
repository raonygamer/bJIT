#include "lift/i386/GuestLayout.hpp"
#include "lift/i386/Lifter.hpp"
#include "lift/i386/X87Constant.hpp"

#include <bit>

// x87, as the slots FPR, FPUTop, FPUTags, C0 to C3 and FPUControl hold it, and as
// docs/x87.md defines it: its registers are f64s, ST(i) being FPR (FPUTop + i) modulo 8.
// Its arithmetic is f64's in MXCSR, then at the precision the control word's PC sets
// (FRoundPrecision); loads and stores of floats convert in MXCSR, and FRNDINT and FIST
// round as the control word's RC says. The transcendentals are f64's, at no narrower
// precision. Tags are kept as the i386 keeps them: a register written is valid, one popped
// or freed empty. Exceptions are masked, and the stack faults their masks leave are not: a
// push overwrites ST(7) whatever its tag, and an empty register reads as whatever it last
// held.
namespace bjit::lift
{
    using bil::Opcode;
    using bil::Type;
    using bil::Value;

    namespace
    {
        constexpr std::uint64_t InitialControl = 0x037F;
        // MXCSR as it is after a reset: every exception masked, rounding to nearest.
        constexpr std::uint64_t InitialMXCSR = 0x1F80;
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

    Value Lifter::floatConstant(double value)
    {
        return b().constant(Type::F64, std::bit_cast<std::uint64_t>(value));
    }

    Value Lifter::stackTop()
    {
        return b().getState(slots::FPUTop);
    }

    Value Lifter::stackPosition(Value top, std::uint32_t index)
    {
        return index == 0 ? top : b().binary(Opcode::Add, top, constant(32, index));
    }

    Value Lifter::readStack(std::uint32_t index)
    {
        return b().getStateFromTop(slots::FPR, index);
    }

    void Lifter::writeStack(std::uint32_t index, Value value)
    {
        b().setStateFromTop(slots::FPR, index, value);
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
        syncTop();
        const Value moved = b().binary(Opcode::And, b().binary(Opcode::Add, top, constant(32, static_cast<std::uint32_t>(by))), constant(32, 7));
        b().setState(slots::FPUTop, moved);
        fillTop();
        return moved;
    }

    void Lifter::syncTop()
    {
        b().setStateAt(slots::FPR, stackTop(), b().getState(slots::ST0));
    }

    void Lifter::fillTop()
    {
        b().setState(slots::ST0, b().getStateAt(slots::FPR, stackTop()));
    }

    void Lifter::popStack(std::uint32_t count)
    {
        b().popState(slots::FPR, count);
    }

    void Lifter::pushStack(Value value)
    {
        b().pushState(slots::FPR, value);
    }

    Value Lifter::loadReal(const ZydisDecodedOperand& operand)
    {
        const Value at = address(operand);
        switch (operand.size)
        {
        case 32:
            return b().emit(Opcode::FConvert, Type::F64, { b().load(Type::F32, at, ordering(operand)), b().getState(slots::MXCSR) });
        case 64:
            return b().load(Type::F64, at, ordering(operand));
        default:
            return loadExtended(at, ordering(operand));
        }
    }

    Value Lifter::loadExtended(Value at, bil::Ordering order)
    {
        const Value significand = b().load(Type::I64, at, order);
        const Value top = b().load(Type::I16, b().binary(Opcode::Add, at, constant(32, 8)), order);
        const Value extended = b().emit(Opcode::UnpackF80, Type::F80, { significand, top });
        return b().emit(Opcode::FConvert, Type::F64, { extended, constant(16, InitialControl) });
    }

    void Lifter::storeReal(Value at, Value value, std::uint32_t width, bil::Ordering order, std::uint32_t facts)
    {
        switch (width)
        {
        case 32:
            b().store(at, b().emit(Opcode::FConvert, Type::F32, { value, b().getState(slots::MXCSR) }), order, facts);
            break;
        case 64:
            b().store(at, value, order, facts);
            break;
        default: {
            // Exact: every f64 is an f80.
            const Value extended = b().emit(Opcode::FConvert, Type::F80, { value, constant(16, InitialControl) });
            b().store(at, b().emit(Opcode::PackF80Low, Type::I64, { extended }), order, facts);
            b().store(b().binary(Opcode::Add, at, constant(32, 8)), b().emit(Opcode::PackF80High, Type::I16, { extended }), order, facts);
            break;
        }
        }
    }

    Value Lifter::loadInteger(const ZydisDecodedOperand& operand)
    {
        Value value = b().load(typeOfWidth(operand.size), address(operand), ordering(operand));
        // An i16 as the i32 it is, which every host converts.
        if (operand.size == 16)
        {
            value = b().convert(Opcode::SignExtend, Type::I32, value);
        }
        return b().emit(Opcode::IntToFloat, Type::F64, { value, vectorRoundingMode() });
    }

    Value Lifter::atPrecision(Value value)
    {
        return b().emit(Opcode::FRoundPrecision, Type::F64, { value, b().getState(slots::FPUControl) });
    }

    Value Lifter::unrounded(Opcode code, Value left, Value right)
    {
        return b().emit(code, Type::F64, { left, right, b().getState(slots::MXCSR) });
    }

    Value Lifter::rounded(Opcode code, Value left, Value right)
    {
        return atPrecision(b().emit(code, Type::F64, { left, right, b().getState(slots::MXCSR) }));
    }

    Value Lifter::squareRoot(Value value)
    {
        return atPrecision(b().emit(Opcode::FSqrt, Type::F64, { value, b().getState(slots::MXCSR) }));
    }

    Value Lifter::signOf(Value value)
    {
        return bit(b().emit(Opcode::Bitcast, Type::I64, { value }), 63);
    }

    Value Lifter::roundingMode()
    {
        // RC, the control word's bits 10 and 11, in FRound's order.
        return b().extract(Type::I32, b().getState(slots::FPUControl), 10, 2);
    }

    void Lifter::setConditions(bool c0, bool c1, bool c2, bool c3)
    {
        setStatusBit(slots::C0, c0);
        setStatusBit(slots::C1, c1);
        setStatusBit(slots::C2, c2);
        setStatusBit(slots::C3, c3);
    }

    void Lifter::compareStatus(Value left, Value right)
    {
        // C3, C2 and C0: 000 greater, 001 less, 100 equal, 111 unordered; C1 clear.
        const Value unordered = b().compare(Opcode::FCmpUnordered, left, right);
        setStatusBit(slots::C0, b().binary(Opcode::Or, b().compare(Opcode::FCmpLess, left, right), unordered));
        setStatusBit(slots::C1, false);
        setStatusBit(slots::C2, unordered);
        setStatusBit(slots::C3, b().binary(Opcode::Or, b().compare(Opcode::FCmpEqual, left, right), unordered));
    }

    void Lifter::compareFlags(Value left, Value right)
    {
        // As COMISS sets them: ZF, PF and CF 111 unordered, 100 equal, 001 less; the other
        // arithmetic flags clear.
        const Value unordered = b().compare(Opcode::FCmpUnordered, left, right);
        const Value zero = b().binary(Opcode::Or, b().compare(Opcode::FCmpEqual, left, right), unordered);
        const Value carry = b().binary(Opcode::Or, b().compare(Opcode::FCmpLess, left, right), unordered);
        Value bits = constant(32, 0);
        for (const auto& [value, flag] : { std::pair{ zero, bil::Flag::ZF }, std::pair{ unordered, bil::Flag::PF }, std::pair{ carry, bil::Flag::CF } })
        {
            bits = b().insert(bits, fromBit(value, 32), static_cast<std::uint32_t>(flag), 1);
        }
        setFlags(b().emit(Opcode::FlagsFrom, Type::Flags, { bits }));
    }

    Value Lifter::statusWord()
    {
        const auto at = [&](std::uint32_t slot, std::uint32_t shift)
        {
            return b().binary(Opcode::ShiftLeft, fromBit(b().getState(slot), 16), constant(16, shift));
        };
        const Value top = b().binary(Opcode::ShiftLeft, truncate(stackTop(), 16), constant(16, TopShift));
        Value status = b().binary(Opcode::Or, at(slots::C0, 8), at(slots::C1, 9));
        status = b().binary(Opcode::Or, status, at(slots::C2, 10));
        status = b().binary(Opcode::Or, status, at(slots::C3, 14));
        return b().binary(Opcode::Or, status, top);
    }

    void Lifter::setStatusWord(Value status)
    {
        setStatusBit(slots::C0, bit(status, 8));
        setStatusBit(slots::C1, bit(status, 9));
        setStatusBit(slots::C2, bit(status, 10));
        setStatusBit(slots::C3, bit(status, 14));
        syncTop();
        b().setState(slots::FPUTop, b().extract(Type::I32, status, TopShift, 3));
        fillTop();
    }

    void Lifter::storeEnvironment(Value at, bil::Ordering order, std::uint32_t facts)
    {
        const Value zero = constant(32, 0);
        // The control, status and tag words in doublewords whose upper halves, reserved,
        // the i386 writes all ones.
        const auto word = [&](Value value)
        {
            return b().binary(Opcode::Or, zeroExtend(value, 32), constant(32, 0xFFFF0000));
        };
        b().store(at, word(b().getState(slots::FPUControl)), order, facts);
        b().store(b().binary(Opcode::Add, at, constant(32, 4)), word(statusWord()), order, facts);
        // The tag word: two bits a physical register, 11 where it is empty, of each
        // register's value, ST(0)'s stored to its own first.
        syncTop();
        const Value tags = b().getState(slots::FPUTags);
        Value tagWord = constant(16, 0);
        for (std::uint32_t i = 0; i < 8; i++)
        {
            const Value tag = b().select(bit(tags, i), classTag(b().getStateAt(slots::FPR, constant(32, i))), constant(16, 3));
            tagWord = b().binary(Opcode::Or, tagWord, b().binary(Opcode::ShiftLeft, tag, constant(16, i * 2)));
        }
        b().store(b().binary(Opcode::Add, at, constant(32, 8)), word(tagWord), order, facts);
        for (std::uint32_t offset = 12; offset < EnvironmentSize; offset += 4)
        {
            b().store(b().binary(Opcode::Add, at, constant(32, offset)), zero, order, facts);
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
        syncTop();
        b().setState(slots::FPUTop, constant(32, 0));
        fillTop();
        b().holdState(slots::FPR, 0);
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
        const Value magnitude = b().emit(Opcode::IntToFloat, Type::F64, { value, roundingMode() });
        const Value sign = bit(b().load(Type::I8, b().binary(Opcode::Add, at, constant(32, 9)), ordering(operand)), 7);
        pushStack(b().select(sign, b().unary(Opcode::FNeg, magnitude), magnitude));
    }

    void Lifter::storeDecimal(const ZydisDecodedOperand& operand)
    {
        const Value at = address(operand);
        const Value rounded = b().emit(Opcode::FRound, Type::F64, { readStack(0), constant(32, 0) });
        Value magnitude = b().emit(Opcode::FloatToInt, Type::I64, { b().unary(Opcode::FAbs, rounded) });
        const Value ten = constant(64, 10);
        for (std::uint32_t i = 0; i < 9; i++)
        {
            const Value low = b().binary(Opcode::RemUnsigned, magnitude, ten);
            magnitude = b().binary(Opcode::DivUnsigned, magnitude, ten);
            const Value high = b().binary(Opcode::RemUnsigned, magnitude, ten);
            magnitude = b().binary(Opcode::DivUnsigned, magnitude, ten);
            const Value byte = truncate(b().binary(Opcode::Or, b().binary(Opcode::ShiftLeft, high, constant(64, 4)), low), 8);
            b().store(b().binary(Opcode::Add, at, constant(32, i)), byte, ordering(operand), facts(operand));
        }
        const Value sign = signOf(rounded);
        b().store(b().binary(Opcode::Add, at, constant(32, 9)), b().select(sign, constant(8, 0x80), constant(8, 0)), ordering(operand), facts(operand));
        popStack(1);
    }

    void Lifter::partialRemainder(bool nearest)
    {
        // The remainder, complete, with the quotient's low three bits in C0, C3 and C1.
        const Value dividend = readStack(0);
        const Value divisor = readStack(1);
        writeStack(0, b().binary(nearest ? Opcode::FRemNearest : Opcode::FRem, dividend, divisor));
        // The quotient to nearest, whatever the control word and MXCSR say.
        const Value quotient64 = b().emit(Opcode::FDiv, Type::F64, { dividend, divisor, constant(32, InitialMXCSR) });
        const Value whole = b().emit(Opcode::FRound, Type::F64, { quotient64, constant(32, nearest ? 0 : 3) });
        // Out of range, the quotient's bits are those of the most negative i32: zero.
        const Value low = b().binary(Opcode::FRem, b().unary(Opcode::FAbs, whole), floatConstant(x87constants::Eight));
        const Value quotient = b().emit(Opcode::FloatToInt, Type::I32, { low });
        setStatusBit(slots::C0, bit(quotient, 2));
        setStatusBit(slots::C1, bit(quotient, 0));
        setStatusBit(slots::C2, false);
        setStatusBit(slots::C3, bit(quotient, 1));
    }

    void Lifter::examine()
    {
        const Value top = stackTop();
        const Value value = readStack(0);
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
        setStatusBit(slots::C0, b().binary(Opcode::Or, b().binary(Opcode::Or, nan, infinite), empty));
        setStatusBit(slots::C1, signOf(value));
        setStatusBit(slots::C2, b().binary(Opcode::And, b().unary(Opcode::Not, b().binary(Opcode::Or, nan, zero)), b().unary(Opcode::Not, empty)));
        setStatusBit(slots::C3, b().binary(Opcode::Or, b().binary(Opcode::Or, zero, subnormal), empty));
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
            Value left;
            Value right;
            std::uint32_t target = 0;
            if (memory)
            {
                right = integer ? loadInteger(first) : loadReal(first);
                left = readStack(0);
            }
            else
            {
                target = stackIndex(first.reg.value);
                left = readStack(target);
                right = readStack(stackIndex(second.reg.value));
            }
            writeStack(target, reversed ? rounded(code, right, left) : rounded(code, left, right));
            if (popAfter)
            {
                popStack(1);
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
            if (mnemonic == ZYDIS_MNEMONIC_FTST)
            {
                right = floatConstant(x87constants::Zero);
            }
            else if (!memory)
            {
                right = readStack(visible >= 1 ? stackIndex(first.reg.value) : 1);
            }
            compareStatus(readStack(0), right);
            if (pops != 0)
            {
                popStack(static_cast<std::uint32_t>(pops));
            }
        };
        // ST(0) = operation(ST(0)), and C0 to C3 cleared, as the transcendentals leave them.
        const auto transcendental = [&](Opcode code)
        {
            writeStack(0, b().unary(code, readStack(0)));
            setConditions(false, false, false, false);
        };
        // ST(1) = operation(ST(1), ST(0)), popped.
        const auto intoSecond = [&](const auto& operation)
        {
            writeStack(1, operation(readStack(1), readStack(0)));
            popStack(1);
        };
        const auto storeInteger = [&](bool popAfter, bool truncate)
        {
            Value value = readStack(0);
            if (!truncate)
            {
                value = b().emit(Opcode::FRound, Type::F64, { value, roundingMode() });
            }
            b().store(address(first), b().emit(Opcode::FloatToInt, typeOfWidth(first.size), { value }), ordering(first), facts(first));
            if (popAfter)
            {
                popStack(1);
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
                pushStack(readStack(stackIndex(first.reg.value)));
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
            const Value value = readStack(0);
            if (memory)
            {
                storeReal(address(first), value, first.size, ordering(first), facts(first));
            }
            // FSTP ST(0) is a pop: what the write would tag valid, the pop tags empty.
            else if (mnemonic == ZYDIS_MNEMONIC_FST || stackIndex(first.reg.value) != 0)
            {
                writeStack(stackIndex(first.reg.value), value);
            }
            if (mnemonic == ZYDIS_MNEMONIC_FSTP)
            {
                popStack(1);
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
            compareFlags(readStack(0), readStack(stackIndex(second.reg.value)));
            if (mnemonic == ZYDIS_MNEMONIC_FCOMIP || mnemonic == ZYDIS_MNEMONIC_FUCOMIP)
            {
                popStack(1);
            }
            return Outcome::Continue;
        }
        case ZYDIS_MNEMONIC_FNSTSW:
            write(place(first), statusWord());
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_FNSTCW:
            b().store(address(first), b().getState(slots::FPUControl), ordering(first), facts(first));
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_FLDCW:
            b().setState(slots::FPUControl, controlWord(b().load(Type::I16, address(first), ordering(first))));
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_FNSTENV: {
            // FNSTENV also masks every exception, which they are here already.
            storeEnvironment(address(first), ordering(first), facts(first));
            b().setState(slots::FPUControl, b().binary(Opcode::Or, b().getState(slots::FPUControl), constant(16, 0x3F)));
            return Outcome::Continue;
        }
        case ZYDIS_MNEMONIC_FLDENV:
            loadEnvironment(address(first), ordering(first));
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_FNSAVE: {
            const Value at = address(first);
            storeEnvironment(at, ordering(first), facts(first));
            for (std::uint32_t i = 0; i < 8; i++)
            {
                storeReal(b().binary(Opcode::Add, at, constant(32, EnvironmentSize + i * ExtendedSize)), readStack(i), 80, ordering(first), facts(first));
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
                storeStack(top, i, loadExtended(element, ordering(first)));
            }
            fillTop();
            return Outcome::Continue;
        }
        case ZYDIS_MNEMONIC_FABS:
        case ZYDIS_MNEMONIC_FCHS:
        case ZYDIS_MNEMONIC_FSQRT: {
            // FSQRT rounds in the control word; FABS and FCHS are exact.
            const Value value = readStack(0);
            if (mnemonic == ZYDIS_MNEMONIC_FSQRT)
            {
                writeStack(0, squareRoot(value));
            }
            else
            {
                writeStack(0, b().unary(mnemonic == ZYDIS_MNEMONIC_FABS ? Opcode::FAbs : Opcode::FNeg, value));
            }
            return Outcome::Continue;
        }
        case ZYDIS_MNEMONIC_FRNDINT: {
            writeStack(0, b().emit(Opcode::FRound, Type::F64, { readStack(0), roundingMode() }));
            return Outcome::Continue;
        }
        case ZYDIS_MNEMONIC_FSIN:
            transcendental(Opcode::FSin);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_FCOS:
            transcendental(Opcode::FCos);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_FSINCOS: {
            const Value angle = readStack(0);
            writeStack(0, b().unary(Opcode::FSin, angle));
            pushStack(b().unary(Opcode::FCos, angle));
            setConditions(false, false, false, false);
            return Outcome::Continue;
        }
        case ZYDIS_MNEMONIC_FPTAN: {
            writeStack(0, b().unary(Opcode::FTan, readStack(0)));
            pushStack(floatConstant(x87constants::One));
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
                return unrounded(Opcode::FMul, y, b().unary(Opcode::FLog2, x));
            });
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_FYL2XP1:
            intoSecond([&](Value y, Value x)
            {
                return unrounded(Opcode::FMul, y, b().unary(Opcode::FLog2, unrounded(Opcode::FAdd, x, floatConstant(x87constants::One))));
            });
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_F2XM1: {
            writeStack(0, unrounded(Opcode::FSub, b().unary(Opcode::FExp2, readStack(0)), floatConstant(x87constants::One)));
            return Outcome::Continue;
        }
        case ZYDIS_MNEMONIC_FSCALE: {
            writeStack(0, b().binary(Opcode::FScale, readStack(0), readStack(1)));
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
            const std::uint32_t other = stackIndex(first.reg.value);
            const Value value = readStack(0);
            writeStack(0, readStack(other));
            writeStack(other, value);
            return Outcome::Continue;
        }
        case ZYDIS_MNEMONIC_FINCSTP:
            moveTop(stackTop(), 1);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_FFREEP:
            popStack(1);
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
            const Value moved = b().select(condition(moveCondition(mnemonic)), readStack(stackIndex(second.reg.value)), readStack(0));
            writeStack(0, moved);
            return Outcome::Continue;
        }
        default:
            return unsupported();
        }
    }
}

#include "lift/i386/GuestLayout.hpp"
#include "lift/i386/Lifter.hpp"

#include <bit>

// Moves, the ALU, multiplication and division, bit tests and scans, and the flag
// instructions.
namespace bjit::lift
{
    using bil::AtomicOperation;
    using bil::Opcode;
    using bil::Type;
    using bil::Value;

    Outcome Lifter::move()
    {
        const Place destination = place(operand(0));
        write(destination, readOperand(1, operand(0).size));
        return Outcome::Continue;
    }

    Outcome Lifter::extend()
    {
        const Value value = readOperand(1);
        const std::uint32_t width = operand(0).size;
        writeRegister(operand(0).reg.value, instruction().mnemonic == ZYDIS_MNEMONIC_MOVSX ? signExtend(value, width) : zeroExtend(value, width));
        return Outcome::Continue;
    }

    Outcome Lifter::loadAddress()
    {
        writeRegister(operand(0).reg.value, truncate(address(operand(1)), operand(0).size));
        return Outcome::Continue;
    }

    Outcome Lifter::exchange()
    {
        // With memory, XCHG is locked whether it says so or not.
        const bool firstInMemory = operand(0).type == ZYDIS_OPERAND_TYPE_MEMORY;
        if (firstInMemory || operand(1).type == ZYDIS_OPERAND_TYPE_MEMORY)
        {
            const ZydisDecodedOperand& memory = operand(firstInMemory ? 0 : 1);
            const ZydisRegister reg = operand(firstInMemory ? 1 : 0).reg.value;
            writeRegister(reg, b().atomic(AtomicOperation::Exchange, address(memory), readRegister(reg)));
            return Outcome::Continue;
        }
        const Value first = readRegister(operand(0).reg.value);
        const Value second = readRegister(operand(1).reg.value);
        writeRegister(operand(0).reg.value, second);
        writeRegister(operand(1).reg.value, first);
        return Outcome::Continue;
    }

    Outcome Lifter::binary()
    {
        const ZydisMnemonic mnemonic = instruction().mnemonic;
        const bool withCarry = mnemonic == ZYDIS_MNEMONIC_ADC || mnemonic == ZYDIS_MNEMONIC_SBB;
        const bool subtracts = mnemonic == ZYDIS_MNEMONIC_SUB || mnemonic == ZYDIS_MNEMONIC_SBB || mnemonic == ZYDIS_MNEMONIC_CMP;
        const bool adds = mnemonic == ZYDIS_MNEMONIC_ADD || mnemonic == ZYDIS_MNEMONIC_ADC;
        const bool writes = mnemonic != ZYDIS_MNEMONIC_CMP && mnemonic != ZYDIS_MNEMONIC_TEST;
        const std::uint32_t width = operand(0).size;
        const Place destination = place(operand(0));
        const Value right = readOperand(1, width);
        const Value carry = withCarry ? flag(slots::CF) : b().constant(Type::I1, 0);

        Opcode logic = Opcode::And;
        if (mnemonic == ZYDIS_MNEMONIC_OR)
        {
            logic = Opcode::Or;
        }
        else if (mnemonic == ZYDIS_MNEMONIC_XOR)
        {
            logic = Opcode::Xor;
        }

        Value left;
        if (locked() && destination.Address)
        {
            // One locked access: the old value comes back, the result is recomputed from it.
            if (withCarry)
            {
                return unsupported();
            }
            AtomicOperation operation = AtomicOperation::Add;
            Value argument = right;
            if (subtracts)
            {
                argument = b().unary(Opcode::Neg, right);
            }
            else if (logic == Opcode::And && !adds)
            {
                operation = AtomicOperation::And;
            }
            else if (logic == Opcode::Or)
            {
                operation = AtomicOperation::Or;
            }
            else if (logic == Opcode::Xor)
            {
                operation = AtomicOperation::Xor;
            }
            left = b().atomic(operation, *destination.Address, argument);
        }
        else
        {
            left = read(destination);
        }

        Value result;
        if (adds || subtracts)
        {
            result = b().binary(adds ? Opcode::Add : Opcode::Sub, left, right);
            if (withCarry)
            {
                result = b().binary(adds ? Opcode::Add : Opcode::Sub, result, fromBit(carry, width));
            }
            setFlag(slots::CF, b().flag(adds ? Opcode::AddCarry : Opcode::SubBorrow, left, right, carry));
            setFlag(slots::OF, b().flag(adds ? Opcode::AddOverflow : Opcode::SubOverflow, left, right, carry));
            setAdjustFlag(left, right, result);
        }
        else
        {
            // AND, OR, XOR and TEST clear CF and OF; AF is undefined, and the processors
            // clear it too.
            result = b().binary(logic, left, right);
            setFlag(slots::CF, false);
            setFlag(slots::OF, false);
            setFlag(slots::AF, false);
        }
        setResultFlags(result);
        if (writes && !(locked() && destination.Address))
        {
            write(destination, result);
        }
        return Outcome::Continue;
    }

    Outcome Lifter::increment()
    {
        // INC and DEC keep CF.
        const bool increments = instruction().mnemonic == ZYDIS_MNEMONIC_INC;
        const std::uint32_t width = operand(0).size;
        const Place destination = place(operand(0));
        const Value one = constant(width, 1);
        const Value none = b().constant(Type::I1, 0);
        Value left;
        if (locked() && destination.Address)
        {
            left = b().atomic(AtomicOperation::Add, *destination.Address, increments ? one : constant(width, ~std::uint64_t{ 0 }));
        }
        else
        {
            left = read(destination);
        }
        const Value result = b().binary(increments ? Opcode::Add : Opcode::Sub, left, one);
        setFlag(slots::OF, b().flag(increments ? Opcode::AddOverflow : Opcode::SubOverflow, left, one, none));
        setAdjustFlag(left, one, result);
        setResultFlags(result);
        if (!(locked() && destination.Address))
        {
            write(destination, result);
        }
        return Outcome::Continue;
    }

    Outcome Lifter::negate()
    {
        if (locked())
        {
            return unsupported();
        }
        const std::uint32_t width = operand(0).size;
        const Place destination = place(operand(0));
        const Value value = read(destination);
        const Value zero = constant(width, 0);
        const Value result = b().unary(Opcode::Neg, value);
        setFlag(slots::CF, b().compare(Opcode::NotEqual, value, zero));
        setFlag(slots::OF, b().flag(Opcode::SubOverflow, zero, value, b().constant(Type::I1, 0)));
        setAdjustFlag(zero, value, result);
        setResultFlags(result);
        write(destination, result);
        return Outcome::Continue;
    }

    Outcome Lifter::complement()
    {
        const std::uint32_t width = operand(0).size;
        const Place destination = place(operand(0));
        if (locked() && destination.Address)
        {
            b().atomic(AtomicOperation::Xor, *destination.Address, constant(width, ~std::uint64_t{ 0 }));
            return Outcome::Continue;
        }
        write(destination, b().unary(Opcode::Not, read(destination)));
        return Outcome::Continue;
    }

    Outcome Lifter::multiply()
    {
        // IMUL with two or three operands: the product's low half, CF and OF set where the
        // whole product does not fit it. SF, ZF, AF and PF are undefined.
        const std::uint32_t width = operand(0).size;
        const bool three = instruction().operand_count_visible == 3;
        const Value left = readOperand(three ? 1 : 0, width);
        const Value right = readOperand(three ? 2 : 1, width);
        const Value product = b().binary(Opcode::Mul, signExtend(left, width * 2), signExtend(right, width * 2));
        const Value low = truncate(product, width);
        const Value overflow = b().compare(Opcode::NotEqual, signExtend(low, width * 2), product);
        setFlag(slots::CF, overflow);
        setFlag(slots::OF, overflow);
        writeRegister(operand(0).reg.value, low);
        return Outcome::Continue;
    }

    Outcome Lifter::widen(bool signedness)
    {
        // MUL and IMUL with one operand: the accumulator times it, into AX, DX:AX or
        // EDX:EAX. CF and OF are set where the high half is needed.
        const std::uint32_t width = operand(0).size;
        const Value value = readOperand(0);
        const Value accumulator = readPart(slots::EAX, width);
        const auto extend = [&](Value v)
        {
            return signedness ? signExtend(v, width * 2) : zeroExtend(v, width * 2);
        };
        const Value product = b().binary(Opcode::Mul, extend(accumulator), extend(value));
        const Value low = truncate(product, width);
        const Value high = truncate(b().binary(Opcode::ShiftRight, product, constant(width * 2, width)), width);
        const Value overflow = signedness ? b().compare(Opcode::NotEqual, extend(low), product) : b().compare(Opcode::NotEqual, high, constant(width, 0));
        setFlag(slots::CF, overflow);
        setFlag(slots::OF, overflow);
        if (width == 8)
        {
            writePart(slots::EAX, product);
        }
        else
        {
            writePart(slots::EAX, low);
            writePart(slots::EDX, high);
        }
        return Outcome::Continue;
    }

    Outcome Lifter::divide(bool signedness)
    {
        // DIV and IDIV: AX, DX:AX or EDX:EAX by the operand. A zero divisor or a quotient
        // past the width is the #DE fault, before anything changes. The flags are undefined,
        // and kept.
        const std::uint32_t width = operand(0).size;
        const std::uint32_t wide = width * 2;
        const Value divisor = readOperand(0);
        Value dividend;
        if (width == 8)
        {
            dividend = readPart(slots::EAX, 16);
        }
        else
        {
            const Value high = b().binary(Opcode::ShiftLeft, zeroExtend(readPart(slots::EDX, width), wide), constant(wide, width));
            dividend = b().binary(Opcode::Or, high, zeroExtend(readPart(slots::EAX, width), wide));
        }
        const Value extended = signedness ? signExtend(divisor, wide) : zeroExtend(divisor, wide);
        const Value quotient = b().binary(signedness ? Opcode::DivSigned : Opcode::DivUnsigned, dividend, extended);
        const Value remainder = b().binary(signedness ? Opcode::RemSigned : Opcode::RemUnsigned, dividend, extended);
        const Value low = truncate(quotient, width);
        const Value fits = signedness ? signExtend(low, wide) : zeroExtend(low, wide);
        b().faultIf(b().compare(Opcode::NotEqual, fits, quotient), FaultKind::Arithmetic);
        if (width == 8)
        {
            // AL the quotient, AH the remainder.
            writePart(slots::EAX, b().insert(zeroExtend(low, 16), truncate(remainder, 8), 8, 8));
        }
        else
        {
            writePart(slots::EAX, low);
            writePart(slots::EDX, truncate(remainder, width));
        }
        return Outcome::Continue;
    }

    Outcome Lifter::exchangeAdd()
    {
        const Place destination = place(operand(0));
        const ZydisRegister source = operand(1).reg.value;
        const Value right = readRegister(source);
        const Value left = locked() && destination.Address ? b().atomic(AtomicOperation::Add, *destination.Address, right) : read(destination);
        const Value result = b().binary(Opcode::Add, left, right);
        const Value none = b().constant(Type::I1, 0);
        setFlag(slots::CF, b().flag(Opcode::AddCarry, left, right, none));
        setFlag(slots::OF, b().flag(Opcode::AddOverflow, left, right, none));
        setAdjustFlag(left, right, result);
        setResultFlags(result);
        // The source first, so that with one register for both the sum wins.
        writeRegister(source, left);
        if (!(locked() && destination.Address))
        {
            write(destination, result);
        }
        return Outcome::Continue;
    }

    Outcome Lifter::compareExchange()
    {
        // Compares the accumulator with the destination: where they match, the destination
        // becomes the source; where not, the accumulator becomes the destination. The flags
        // are those of CMP.
        const std::uint32_t width = operand(0).size;
        const Place destination = place(operand(0));
        const Value accumulator = readPart(slots::EAX, width);
        const Value source = readRegister(operand(1).reg.value);
        Value old;
        Value equal;
        if (destination.Address)
        {
            old = b().compareExchange(*destination.Address, accumulator, source);
            equal = b().compare(Opcode::Equal, accumulator, old);
            writePart(slots::EAX, old);
        }
        else
        {
            old = read(destination);
            equal = b().compare(Opcode::Equal, accumulator, old);
            writePart(slots::EAX, b().select(equal, accumulator, old));
            write(destination, b().select(equal, source, old));
        }
        const Value result = b().binary(Opcode::Sub, accumulator, old);
        const Value none = b().constant(Type::I1, 0);
        setFlag(slots::CF, b().flag(Opcode::SubBorrow, accumulator, old, none));
        setFlag(slots::OF, b().flag(Opcode::SubOverflow, accumulator, old, none));
        setAdjustFlag(accumulator, old, result);
        setResultFlags(result);
        return Outcome::Continue;
    }

    Outcome Lifter::bitTest()
    {
        // CF is the bit; BTS, BTR and BTC then set, clear or flip it. With memory and a
        // register offset, the offset reaches past the operand: signed, in whole operands.
        const ZydisMnemonic mnemonic = instruction().mnemonic;
        const std::uint32_t width = operand(0).size;
        const std::uint32_t log2Width = static_cast<std::uint32_t>(std::countr_zero(width));
        Place destination{ &operand(0), std::nullopt };
        Value index;
        if (operand(1).type == ZYDIS_OPERAND_TYPE_IMMEDIATE)
        {
            index = constant(width, operand(1).imm.value.u & (width - 1));
            destination = place(operand(0));
        }
        else
        {
            const Value offset = readRegister(operand(1).reg.value);
            index = b().binary(Opcode::And, offset, constant(width, width - 1));
            if (operand(0).type == ZYDIS_OPERAND_TYPE_MEMORY)
            {
                const Value operands = b().binary(Opcode::ShiftRightArithmetic, signExtend(offset, 32), constant(32, log2Width));
                const Value bytes = b().binary(Opcode::ShiftLeft, operands, constant(32, log2Width - 3));
                destination.Address = b().binary(Opcode::Add, address(operand(0)), bytes);
            }
        }
        const Value mask = b().binary(Opcode::ShiftLeft, constant(width, 1), index);
        const bool atomic = locked() && destination.Address && mnemonic != ZYDIS_MNEMONIC_BT;
        Value value;
        if (atomic)
        {
            AtomicOperation operation = AtomicOperation::Or;
            Value argument = mask;
            if (mnemonic == ZYDIS_MNEMONIC_BTR)
            {
                operation = AtomicOperation::And;
                argument = b().unary(Opcode::Not, mask);
            }
            else if (mnemonic == ZYDIS_MNEMONIC_BTC)
            {
                operation = AtomicOperation::Xor;
            }
            value = b().atomic(operation, *destination.Address, argument);
        }
        else
        {
            value = read(destination);
        }
        setFlag(slots::CF, bit(b().binary(Opcode::ShiftRight, value, index), 0));
        if (atomic || mnemonic == ZYDIS_MNEMONIC_BT)
        {
            return Outcome::Continue;
        }
        Value result;
        if (mnemonic == ZYDIS_MNEMONIC_BTS)
        {
            result = b().binary(Opcode::Or, value, mask);
        }
        else if (mnemonic == ZYDIS_MNEMONIC_BTR)
        {
            result = b().binary(Opcode::And, value, b().unary(Opcode::Not, mask));
        }
        else
        {
            result = b().binary(Opcode::Xor, value, mask);
        }
        write(destination, result);
        return Outcome::Continue;
    }

    Outcome Lifter::bitScan()
    {
        // ZF is whether the source is zero, which leaves the destination as it was; the
        // other flags are undefined.
        const std::uint32_t width = operand(0).size;
        const Value value = readOperand(1);
        const Value zero = b().compare(Opcode::Equal, value, constant(width, 0));
        Value index;
        if (instruction().mnemonic == ZYDIS_MNEMONIC_BSF)
        {
            index = b().unary(Opcode::TrailingZeros, value);
        }
        else
        {
            // width - 1 - the leading zeros, which are fewer than width.
            index = b().binary(Opcode::Xor, b().unary(Opcode::LeadingZeros, value), constant(width, width - 1));
        }
        setFlag(slots::ZF, zero);
        const ZydisRegister destination = operand(0).reg.value;
        writeRegister(destination, b().select(zero, readRegister(destination), index));
        return Outcome::Continue;
    }

    Outcome Lifter::byteSwap()
    {
        if (operand(0).size != 32)
        {
            return unsupported();
        }
        const ZydisRegister reg = operand(0).reg.value;
        writeRegister(reg, b().unary(Opcode::ByteSwap, readRegister(reg)));
        return Outcome::Continue;
    }

    Outcome Lifter::convertAccumulator()
    {
        switch (instruction().mnemonic)
        {
        case ZYDIS_MNEMONIC_CBW:
            writePart(slots::EAX, signExtend(readPart(slots::EAX, 8), 16));
            break;
        case ZYDIS_MNEMONIC_CWDE:
            writePart(slots::EAX, signExtend(readPart(slots::EAX, 16), 32));
            break;
        case ZYDIS_MNEMONIC_CWD:
            writePart(slots::EDX, b().binary(Opcode::ShiftRightArithmetic, readPart(slots::EAX, 16), constant(16, 15)));
            break;
        default:
            writePart(slots::EDX, b().binary(Opcode::ShiftRightArithmetic, readPart(slots::EAX, 32), constant(32, 31)));
            break;
        }
        return Outcome::Continue;
    }

    Outcome Lifter::setCondition()
    {
        write(place(operand(0)), fromBit(condition(instruction().opcode & 0x0F), 8));
        return Outcome::Continue;
    }

    Outcome Lifter::conditionalMove()
    {
        // The source is read either way, as the i386 reads it.
        const Value source = readOperand(1);
        const ZydisRegister destination = operand(0).reg.value;
        writeRegister(destination, b().select(condition(instruction().opcode & 0x0F), source, readRegister(destination)));
        return Outcome::Continue;
    }

    Outcome Lifter::translateByte()
    {
        // AL = the byte at EBX + AL.
        Value at = b().binary(Opcode::Add, readPart(slots::EBX, 32), zeroExtend(readPart(slots::EAX, 8), 32));
        for (std::uint8_t i = 0; i < instruction().operand_count; i++)
        {
            if (operand(i).type == ZYDIS_OPERAND_TYPE_MEMORY && operand(i).mem.segment == ZYDIS_REGISTER_FS)
            {
                at = b().binary(Opcode::Add, at, b().getState(slots::KPCR));
            }
        }
        writePart(slots::EAX, b().load(Type::I8, at, bil::Ordering::Shared));
        return Outcome::Continue;
    }

    Outcome Lifter::loadFlags()
    {
        // AH = SF, ZF, AF, PF and CF in EFLAGS' places, bit 1 set.
        Value flags = constant(8, 2);
        constexpr std::pair<std::uint32_t, std::uint32_t> Bits[] = { { slots::CF, 0 }, { slots::PF, 2 }, { slots::AF, 4 }, { slots::ZF, 6 }, { slots::SF, 7 } };
        for (const auto& [slot, position] : Bits)
        {
            flags = b().binary(Opcode::Or, flags, b().binary(Opcode::ShiftLeft, fromBit(flag(slot), 8), constant(8, position)));
        }
        const Value eax = b().getState(slots::EAX);
        b().setState(slots::EAX, b().insert(eax, flags, 8, 8));
        return Outcome::Continue;
    }

    Outcome Lifter::storeFlags()
    {
        // SF, ZF, AF, PF and CF from AH; OF is kept.
        const Value flags = b().extract(Type::I8, b().getState(slots::EAX), 8, 8);
        setFlag(slots::CF, bit(flags, 0));
        setFlag(slots::PF, bit(flags, 2));
        setFlag(slots::AF, bit(flags, 4));
        setFlag(slots::ZF, bit(flags, 6));
        setFlag(slots::SF, bit(flags, 7));
        return Outcome::Continue;
    }

    Outcome Lifter::carryFlag()
    {
        switch (instruction().mnemonic)
        {
        case ZYDIS_MNEMONIC_CLC:
            setFlag(slots::CF, false);
            break;
        case ZYDIS_MNEMONIC_STC:
            setFlag(slots::CF, true);
            break;
        default:
            setFlag(slots::CF, b().unary(Opcode::Not, flag(slots::CF)));
            break;
        }
        return Outcome::Continue;
    }

    Outcome Lifter::directionFlag()
    {
        setFlag(slots::DF, instruction().mnemonic == ZYDIS_MNEMONIC_STD);
        return Outcome::Continue;
    }
}

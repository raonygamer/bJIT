#include "lift/i386/GuestLayout.hpp"
#include "lift/i386/Lifter.hpp"

// Shifts and rotates. Each computes in 64 bits where the bits shifted out matter, so that
// the last one out, CF, is kept. A count of zero, once masked, changes nothing, the flags
// included; where the count is CL, each flag is selected between its new value and its old.
namespace bjit::lift
{
    using bil::Opcode;
    using bil::Type;
    using bil::Value;

    Value Lifter::shiftCount(std::uint32_t index)
    {
        if (operand(index).type == ZYDIS_OPERAND_TYPE_IMMEDIATE)
        {
            return constant(32, operand(index).imm.value.u & 31);
        }
        return b().binary(Opcode::And, zeroExtend(readPart(slots::ECX, 8), 32), constant(32, 31));
    }

    bool Lifter::isZeroCount(Value count) const
    {
        const bil::Operation& operation = m_Block.Operations[count.Index];
        return operation.Code == Opcode::Const && operation.Immediate == 0;
    }

    void Lifter::setFlagUnlessZero(std::uint32_t slot, Value count, Value value)
    {
        const bil::Operation& operation = m_Block.Operations[count.Index];
        if (operation.Code == Opcode::Const)
        {
            if (operation.Immediate != 0)
            {
                setFlag(slot, value);
            }
            return;
        }
        setFlag(slot, b().select(b().compare(Opcode::Equal, count, constant(32, 0)), flag(slot), value));
    }

    Outcome Lifter::shift()
    {
        const ZydisMnemonic mnemonic = instruction().mnemonic;
        const std::uint32_t width = operand(0).size;
        const Place destination = place(operand(0));
        const Value value = read(destination);
        const Value count = shiftCount(1);
        if (isZeroCount(count))
        {
            return Outcome::Continue;
        }
        const Value wideCount = zeroExtend(count, 64);
        Value result;
        Value carry;
        Value overflow;
        if (mnemonic == ZYDIS_MNEMONIC_SHL)
        {
            // The last bit out is bit width of the shifted value.
            const Value shifted = b().binary(Opcode::ShiftLeft, zeroExtend(value, 64), wideCount);
            result = truncate(shifted, width);
            carry = bit(shifted, width);
            overflow = b().binary(Opcode::Xor, bit(result, width - 1), carry);
        }
        else
        {
            // Shifted one bit short, the last bit out is bit 0.
            const bool arithmetic = mnemonic == ZYDIS_MNEMONIC_SAR;
            const Opcode right = arithmetic ? Opcode::ShiftRightArithmetic : Opcode::ShiftRight;
            const Value extended = arithmetic ? signExtend(value, 64) : zeroExtend(value, 64);
            const Value shifted = b().binary(right, b().binary(Opcode::ShiftLeft, extended, constant(64, 1)), wideCount);
            result = truncate(b().binary(right, shifted, constant(64, 1)), width);
            carry = bit(shifted, 0);
            overflow = arithmetic ? b().constant(Type::I1, 0) : bit(value, width - 1);
        }
        write(destination, result);
        setFlagUnlessZero(slots::CF, count, carry);
        setFlagUnlessZero(slots::OF, count, overflow);
        setFlagUnlessZero(slots::ZF, count, b().compare(Opcode::Equal, result, constant(width, 0)));
        setFlagUnlessZero(slots::SF, count, bit(result, width - 1));
        setFlagUnlessZero(slots::PF, count, parity(result));
        return Outcome::Continue;
    }

    Outcome Lifter::rotate()
    {
        // ROL and ROR rotate by the count modulo the width, and write CF and OF only.
        const std::uint32_t width = operand(0).size;
        const Place destination = place(operand(0));
        const Value value = read(destination);
        const Value count = shiftCount(1);
        if (isZeroCount(count))
        {
            return Outcome::Continue;
        }
        const bool left = instruction().mnemonic == ZYDIS_MNEMONIC_ROL;
        const Value result = b().binary(left ? Opcode::RotateLeft : Opcode::RotateRight, value, truncate(count, width));
        write(destination, result);
        const Value top = bit(result, width - 1);
        const Value carry = left ? bit(result, 0) : top;
        const Value overflow = b().binary(Opcode::Xor, top, left ? carry : bit(result, width - 2));
        setFlagUnlessZero(slots::CF, count, carry);
        setFlagUnlessZero(slots::OF, count, overflow);
        return Outcome::Continue;
    }

    Outcome Lifter::rotateThroughCarry()
    {
        // RCL and RCR rotate the operand and CF together, width + 1 bits, by the count
        // modulo that; they write CF and OF only.
        const std::uint32_t width = operand(0).size;
        const std::uint32_t ring = width + 1;
        const Place destination = place(operand(0));
        const Value value = read(destination);
        const Value count = shiftCount(1);
        const Value oldCarry = flag(slots::CF);
        const Value steps = width == 32 ? count : b().binary(Opcode::RemUnsigned, count, constant(32, ring));
        const Value joined = b().binary(Opcode::Or, zeroExtend(value, 64), b().binary(Opcode::ShiftLeft, fromBit(oldCarry, 64), constant(64, width)));
        const Value forward = zeroExtend(steps, 64);
        const Value back = zeroExtend(b().binary(Opcode::Sub, constant(32, ring), steps), 64);
        const bool left = instruction().mnemonic == ZYDIS_MNEMONIC_RCL;
        const Value moved = b().binary(left ? Opcode::ShiftLeft : Opcode::ShiftRight, joined, forward);
        const Value wrapped = b().binary(left ? Opcode::ShiftRight : Opcode::ShiftLeft, joined, back);
        const Value rotated = b().binary(Opcode::And, b().binary(Opcode::Or, moved, wrapped), constant(64, (std::uint64_t{ 1 } << ring) - 1));
        const Value result = truncate(rotated, width);
        const Value carry = bit(rotated, width);
        // RCL's OF is the result's top bit against the new CF, RCR's the operand's against
        // the old.
        const Value overflow = left ? b().binary(Opcode::Xor, bit(result, width - 1), carry) : b().binary(Opcode::Xor, bit(value, width - 1), oldCarry);
        write(destination, result);
        setFlagUnlessZero(slots::CF, count, carry);
        setFlagUnlessZero(slots::OF, count, overflow);
        return Outcome::Continue;
    }

    Outcome Lifter::doubleShift()
    {
        // SHLD and SHRD shift the destination, filling from the source, through the two
        // joined in 64 bits. Counts past the width are undefined.
        const std::uint32_t width = operand(0).size;
        const Place destination = place(operand(0));
        const Value value = read(destination);
        const Value source = readRegister(operand(1).reg.value);
        const Value count = shiftCount(2);
        const Value wideCount = zeroExtend(count, 64);
        const bool left = instruction().mnemonic == ZYDIS_MNEMONIC_SHLD;
        Value result;
        Value carry;
        if (left)
        {
            // value:source, shifted left; the result is its high half.
            const Value joined = b().binary(Opcode::Or, b().binary(Opcode::ShiftLeft, zeroExtend(value, 64), constant(64, width)), zeroExtend(source, 64));
            result = truncate(b().binary(Opcode::ShiftRight, b().binary(Opcode::ShiftLeft, joined, wideCount), constant(64, width)), width);
            const Value out = b().binary(Opcode::Sub, constant(64, width * 2), wideCount);
            carry = bit(b().binary(Opcode::ShiftRight, joined, out), 0);
        }
        else
        {
            // source:value, shifted right; the result is its low half.
            const Value joined = b().binary(Opcode::Or, b().binary(Opcode::ShiftLeft, zeroExtend(source, 64), constant(64, width)), zeroExtend(value, 64));
            const Value shifted = b().binary(Opcode::ShiftRight, b().binary(Opcode::ShiftLeft, joined, constant(64, 1)), wideCount);
            result = truncate(b().binary(Opcode::ShiftRight, shifted, constant(64, 1)), width);
            carry = bit(shifted, 0);
        }
        write(destination, result);
        setFlagUnlessZero(slots::CF, count, carry);
        setFlagUnlessZero(slots::OF, count, b().binary(Opcode::Xor, bit(result, width - 1), bit(value, width - 1)));
        setFlagUnlessZero(slots::ZF, count, b().compare(Opcode::Equal, result, constant(width, 0)));
        setFlagUnlessZero(slots::SF, count, bit(result, width - 1));
        setFlagUnlessZero(slots::PF, count, parity(result));
        return Outcome::Continue;
    }
}

#include "lift/i386/GuestLayout.hpp"
#include "lift/i386/Lifter.hpp"

// Shifts and rotates. Each computes in 64 bits where the bits shifted out matter. SHL, SHR,
// SAR, ROL and ROR leave the flags their kinds define, a masked count of zero none; RCL, RCR,
// SHLD and SHRD, which no kind defines, replace theirs where the count is not zero.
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
        const bool arithmetic = mnemonic == ZYDIS_MNEMONIC_SAR;
        Opcode opcode = Opcode::ShiftLeft;
        bil::FlagsKind kind = bil::FlagsKind::ShiftLeft;
        if (arithmetic)
        {
            opcode = Opcode::ShiftRightArithmetic;
            kind = bil::FlagsKind::ShiftRightArithmetic;
        }
        else if (mnemonic != ZYDIS_MNEMONIC_SHL)
        {
            opcode = Opcode::ShiftRight;
            kind = bil::FlagsKind::ShiftRight;
        }
        // Of 32 bits, the masked count is less than the width: the shift's own. A
        // narrower value is shifted in 64 bits, which keep what it shifts out.
        Value result;
        if (width == 32)
        {
            result = b().binary(opcode, value, count);
        }
        else
        {
            const Value extended = arithmetic ? signExtend(value, 64) : zeroExtend(value, 64);
            result = truncate(b().binary(opcode, extended, zeroExtend(count, 64)), width);
        }
        write(destination, result);
        setFlagsOf(kind, { value, truncate(count, width) });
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
        setFlagsOf(left ? bil::FlagsKind::RotateLeft : bil::FlagsKind::RotateRight, { value, truncate(count, width) });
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
        const Value oldCarry = flagOf(bil::Flag::CF);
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
        setFlagsUnlessZero(count, withFlags(flags(), { { bil::Flag::CF, carry }, { bil::Flag::OF, overflow } }));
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
        // ZF, SF and PF of the result, as a logic operation's, AF unspecified; CF the last
        // bit out, OF where the sign changed.
        const Value overflow = b().binary(Opcode::Xor, bit(result, width - 1), bit(value, width - 1));
        setFlagsUnlessZero(count, withFlags(b().flagsOf(bil::FlagsKind::Logic, { result }), { { bil::Flag::CF, carry }, { bil::Flag::OF, overflow } }));
        return Outcome::Continue;
    }
}

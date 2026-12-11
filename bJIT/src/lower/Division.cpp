#include "lower/Division.hpp"

#include "bil/Opcode.hpp"

#include <bjit/Execution.hpp>

namespace bjit::lower
{
    namespace
    {
        using bil::Opcode;
        using bil::Operation;

        bool isQuotient(Opcode code)
        {
            return code == Opcode::DivSigned || code == Opcode::DivUnsigned;
        }

        bool isRemainder(Opcode code)
        {
            return code == Opcode::RemSigned || code == Opcode::RemUnsigned;
        }

        // The value an extension of the given code to type extends, of the narrow type;
        // NoNarrow where value is no such extension.
        std::uint32_t extended(const bil::Block& code, std::uint32_t value, Opcode extension, bil::Type type, bil::Type narrow)
        {
            const Operation& operation = code.Operations[value];
            if (operation.Code != extension || operation.DataType != type || code.Operations[operation.Operands[0]].DataType != narrow)
            {
                return NoNarrow;
            }
            return operation.Operands[0];
        }

        // Where condition is the quotient's low bits extended, compared not equal to it,
        // the truncation of those bits; NoNarrow where it is not.
        std::uint32_t checksQuotient(const bil::Block& code, std::uint32_t condition, std::uint32_t quotient, Opcode extension, bil::Type narrow)
        {
            const Operation& compared = code.Operations[condition];
            if (compared.Code != Opcode::NotEqual)
            {
                return NoNarrow;
            }
            const bil::Type type = code.Operations[quotient].DataType;
            for (std::uint32_t side = 0; side < 2; side++)
            {
                if (compared.Operands[1 - side] != quotient)
                {
                    continue;
                }
                const std::uint32_t low = extended(code, compared.Operands[side], extension, type, narrow);
                if (low == NoNarrow)
                {
                    continue;
                }
                const Operation& truncation = code.Operations[low];
                if (truncation.Code == Opcode::Truncate && truncation.Operands[0] == quotient)
                {
                    return low;
                }
            }
            return NoNarrow;
        }
    }

    NarrowDivision narrowDivisionOf(const bil::Block& code, std::uint32_t index)
    {
        const std::vector<Operation>& operations = code.Operations;
        const Operation& operation = operations[index];
        if (!isQuotient(operation.Code) && !isRemainder(operation.Code))
        {
            return {};
        }
        const bool divisionSigned = operation.Code == Opcode::DivSigned || operation.Code == Opcode::RemSigned;
        const bil::Type type = operation.DataType;
        bil::Type narrow = bil::Type::I1;
        if (type == bil::Type::I64)
        {
            narrow = bil::Type::I32;
        }
        else if (type == bil::Type::I32)
        {
            narrow = bil::Type::I16;
        }
        else
        {
            return {};
        }
        const std::uint32_t width = bil::bitWidth(narrow);
        // The dividend: or(shl(zext(High), w), zext(Low)), the or's operands either way.
        const Operation& dividend = operations[operation.Operands[0]];
        if (dividend.Code != Opcode::Or)
        {
            return {};
        }
        NarrowDivision found{ .Found = true, .Signed = divisionSigned, .Width = width, .High = 0, .Low = 0, .Divisor = 0, .Quotient = NoNarrow, .Remainder = NoNarrow, .Check = NoNarrow, .QuotientLow = NoNarrow, .RemainderLow = NoNarrow };
        bool halves = false;
        for (std::uint32_t side = 0; side < 2 && !halves; side++)
        {
            const Operation& shifted = operations[dividend.Operands[side]];
            if (shifted.Code != Opcode::ShiftLeft || operations[shifted.Operands[1]].Code != Opcode::Const || operations[shifted.Operands[1]].Immediate != width)
            {
                continue;
            }
            const std::uint32_t high = extended(code, shifted.Operands[0], Opcode::ZeroExtend, type, narrow);
            const std::uint32_t low = extended(code, dividend.Operands[1 - side], Opcode::ZeroExtend, type, narrow);
            if (high != NoNarrow && low != NoNarrow)
            {
                found.High = high;
                found.Low = low;
                halves = true;
            }
        }
        const Opcode extension = divisionSigned ? Opcode::SignExtend : Opcode::ZeroExtend;
        found.Divisor = extended(code, operation.Operands[1], extension, type, narrow);
        // Or a constant of the dividend's type that is such an extension, read in its low
        // bits.
        const Operation& constant = operations[operation.Operands[1]];
        if (found.Divisor == NoNarrow && constant.Code == Opcode::Const && constant.DataType == type)
        {
            const std::uint64_t mask = (std::uint64_t{ 1 } << width) - 1;
            const std::uint64_t low = constant.Immediate & mask;
            const std::uint64_t sign = std::uint64_t{ 1 } << (width - 1);
            const std::uint64_t whole = bil::bitWidth(type) >= 64 ? ~std::uint64_t{ 0 } : (std::uint64_t{ 1 } << bil::bitWidth(type)) - 1;
            const std::uint64_t widened = divisionSigned && (low & sign) != 0 ? low | (~mask & whole) : low;
            if (widened == (constant.Immediate & whole))
            {
                found.Divisor = operation.Operands[1];
            }
        }
        if (!halves || found.Divisor == NoNarrow)
        {
            return {};
        }
        // The quotient and the remainder of the same operands, the quotient first.
        const Opcode quotientCode = divisionSigned ? Opcode::DivSigned : Opcode::DivUnsigned;
        const Opcode remainderCode = divisionSigned ? Opcode::RemSigned : Opcode::RemUnsigned;
        const auto same = [&](const Operation& other, Opcode wanted)
        {
            return other.Code == wanted && other.DataType == type && other.Operands[0] == operation.Operands[0] && other.Operands[1] == operation.Operands[1];
        };
        if (operation.Code == quotientCode)
        {
            found.Quotient = index;
        }
        else
        {
            for (std::uint32_t at = index; at-- > 0;)
            {
                if (same(operations[at], quotientCode))
                {
                    found.Quotient = at;
                    break;
                }
            }
            if (found.Quotient == NoNarrow)
            {
                return {};
            }
        }
        // The check after the quotient, nothing between the two with an effect but the
        // remainder.
        for (std::uint32_t at = found.Quotient + 1; at < operations.size(); at++)
        {
            const Operation& after = operations[at];
            if (same(after, remainderCode) && found.Remainder == NoNarrow)
            {
                found.Remainder = at;
                continue;
            }
            if (after.Code == Opcode::FaultIf && after.Immediate == static_cast<std::uint64_t>(FaultKind::Arithmetic))
            {
                found.QuotientLow = checksQuotient(code, after.Operands[0], found.Quotient, extension, narrow);
                if (found.QuotientLow != NoNarrow)
                {
                    found.Check = at;
                    break;
                }
            }
            const bil::Effects effects = bil::effects(after.Code);
            if ((effects & ~static_cast<bil::Effects>(bil::Effect::ReadsState)) != 0)
            {
                return {};
            }
        }
        if (found.Check == NoNarrow || (isRemainder(operation.Code) && found.Remainder != index))
        {
            return {};
        }
        for (std::uint32_t at = found.Remainder == NoNarrow ? static_cast<std::uint32_t>(operations.size()) : found.Remainder + 1; at < operations.size(); at++)
        {
            if (operations[at].Code == Opcode::Truncate && operations[at].DataType == narrow && operations[at].Operands[0] == found.Remainder)
            {
                found.RemainderLow = at;
                break;
            }
        }
        return found;
    }
}

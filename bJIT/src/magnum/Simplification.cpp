#include "magnum/BlockPass.hpp"

#include "bil/Flags.hpp"
#include "bil/ValueForm.hpp"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

namespace bjit::magnum
{
    namespace
    {
        using bil::Opcode;
        using bil::Operation;
        using bil::Type;

        constexpr std::uint32_t Unchanged = 0xFFFFFFFF;

        std::uint32_t widthOf(const Operation& operation)
        {
            return bil::bitWidth(operation.DataType);
        }

        // Each rule gives the value operation at is the same as, or Unchanged, and may rewrite operation
        // into a simpler one of the same value.
        using Rule = std::uint32_t (*)(bil::Block& block, std::uint32_t at);

        // trunc(x): x's low bits where an operation already has them. A truncation of a wider
        // one stays as it is: flag idioms, parity's among them, name the value they
        // describe through it.
        std::uint32_t truncate(bil::Block& block, std::uint32_t at)
        {
            const Operation& operation = block.Operations[at];
            return bil::lowBits(block, operation.Operands[0], widthOf(operation));
        }

        bool isConstant(const bil::Block& block, std::uint32_t value)
        {
            return block.Operations[value].Code == Opcode::Const;
        }

        std::uint64_t constantOf(const bil::Block& block, std::uint32_t value)
        {
            return block.Operations[value].Immediate;
        }

        // Whether the bits of value from offset, count of them, are known to be zero: a
        // constant's, those above a zero extension's operand, those under a shift left by
        // a constant or of the bits shifted up that are, or both of an or's.
        bool zeroAt(const bil::Block& block, std::uint32_t value, std::uint32_t offset, std::uint32_t count)
        {
            const Operation& operation = block.Operations[value];
            if (operation.Code == Opcode::Const)
            {
                const std::uint64_t mask = count >= 64 ? ~std::uint64_t{ 0 } : (std::uint64_t{ 1 } << count) - 1;
                return offset >= 64 || ((operation.Immediate >> offset) & mask) == 0;
            }
            if (operation.Code == Opcode::ZeroExtend)
            {
                return offset >= widthOf(block.Operations[operation.Operands[0]]) || zeroAt(block, operation.Operands[0], offset, count);
            }
            if (operation.Code == Opcode::Truncate)
            {
                return zeroAt(block, operation.Operands[0], offset, count);
            }
            if (operation.Code == Opcode::And)
            {
                return zeroAt(block, operation.Operands[0], offset, count) || zeroAt(block, operation.Operands[1], offset, count);
            }
            if (operation.Code == Opcode::ShiftLeft && isConstant(block, operation.Operands[1]) && constantOf(block, operation.Operands[1]) < widthOf(operation))
            {
                const auto shift = static_cast<std::uint32_t>(constantOf(block, operation.Operands[1]));
                if (offset + count <= shift)
                {
                    return true;
                }
                return offset >= shift && zeroAt(block, operation.Operands[0], offset - shift, count);
            }
            if (operation.Code == Opcode::Or)
            {
                return zeroAt(block, operation.Operands[0], offset, count) && zeroAt(block, operation.Operands[1], offset, count);
            }
            return false;
        }

        // extract(x, offset, width) of where x's bits came from: of an extract, of an
        // insert's part or what it was inserted into, and within such a packed word, as
        // FNSTSW packs the status word and SAHF unpacks it, of an or's operand where the
        // other's are zero, of what a shift left by a constant or a zero extension moved
        // there. An or that is no packing's, such as an instruction's whose flags read its
        // bits, is left as it is: the flags' idioms name it. Then, of the operation's own width,
        // as trunc.
        std::uint32_t extract(bil::Block& block, std::uint32_t at)
        {
            Operation& operation = block.Operations[at];
            bool packed = false;
            for (;;)
            {
                const Operation& from = block.Operations[operation.Operands[0]];
                const auto offset = static_cast<std::uint32_t>(operation.Immediate);
                const auto count = static_cast<std::uint32_t>(operation.Auxiliary);
                if (from.Code == Opcode::Extract)
                {
                    operation.Operands[0] = from.Operands[0];
                    operation.Immediate += from.Immediate;
                    packed = true;
                    continue;
                }
                if (from.Code == Opcode::Insert)
                {
                    const auto low = static_cast<std::uint32_t>(from.Immediate);
                    const auto high = low + static_cast<std::uint32_t>(from.Auxiliary);
                    if (offset >= low && offset + count <= high)
                    {
                        operation.Operands[0] = from.Operands[1];
                        operation.Immediate = offset - low;
                    }
                    else if (offset + count <= low || offset >= high)
                    {
                        operation.Operands[0] = from.Operands[0];
                    }
                    else
                    {
                        break;
                    }
                    packed = true;
                    continue;
                }
                if (!packed)
                {
                    break;
                }
                if (from.Code == Opcode::Or && zeroAt(block, from.Operands[0], offset, count))
                {
                    operation.Operands[0] = from.Operands[1];
                    continue;
                }
                if (from.Code == Opcode::Or && zeroAt(block, from.Operands[1], offset, count))
                {
                    operation.Operands[0] = from.Operands[0];
                    continue;
                }
                if (from.Code == Opcode::ShiftLeft && isConstant(block, from.Operands[1]) && constantOf(block, from.Operands[1]) <= offset)
                {
                    operation.Immediate = offset - constantOf(block, from.Operands[1]);
                    operation.Operands[0] = from.Operands[0];
                    continue;
                }
                if (from.Code == Opcode::ZeroExtend && offset + count <= widthOf(block.Operations[from.Operands[0]]))
                {
                    operation.Operands[0] = from.Operands[0];
                    continue;
                }
                break;
            }
            if (operation.Immediate != 0 || operation.Auxiliary != widthOf(operation))
            {
                return Unchanged;
            }
            return bil::lowBits(block, operation.Operands[0], widthOf(operation));
        }

        // An extension to the width its operand already has: the operand. An extension of
        // an extension stays two: the lifter's wide shapes, such as IMUL's sext(sext(x)),
        // name the value at the instruction's own width through them.
        std::uint32_t extend(bil::Block& block, std::uint32_t at)
        {
            const Operation& operation = block.Operations[at];
            return widthOf(block.Operations[operation.Operands[0]]) == widthOf(operation) ? operation.Operands[0] : Unchanged;
        }

        std::uint64_t maskOf(const Operation& operation)
        {
            const std::uint32_t width = widthOf(operation);
            return width >= 64 ? ~std::uint64_t{ 0 } : (std::uint64_t{ 1 } << width) - 1;
        }

        // The operation on constants that an integer operation is, folded into a constant of its
        // type.
        using Fold = std::uint64_t (*)(std::uint64_t left, std::uint64_t right, std::uint32_t width);

        std::int64_t signedOf(std::uint64_t value, std::uint32_t width)
        {
            const std::uint32_t unused = 64 - width;
            return static_cast<std::int64_t>(value << unused) >> unused;
        }

        constexpr std::pair<Opcode, Fold> FoldTable[] = {
            { Opcode::Add, [](std::uint64_t l, std::uint64_t r, std::uint32_t)
        {
            return l + r;
        } },
            { Opcode::Sub, [](std::uint64_t l, std::uint64_t r, std::uint32_t)
        {
            return l - r;
        } },
            { Opcode::Mul, [](std::uint64_t l, std::uint64_t r, std::uint32_t)
        {
            return l * r;
        } },
            { Opcode::And, [](std::uint64_t l, std::uint64_t r, std::uint32_t)
        {
            return l & r;
        } },
            { Opcode::Or, [](std::uint64_t l, std::uint64_t r, std::uint32_t)
        {
            return l | r;
        } },
            { Opcode::Xor, [](std::uint64_t l, std::uint64_t r, std::uint32_t)
        {
            return l ^ r;
        } },
            { Opcode::ShiftLeft, [](std::uint64_t l, std::uint64_t r, std::uint32_t width)
        {
            return r >= width ? 0 : l << r;
        } },
            { Opcode::ShiftRight, [](std::uint64_t l, std::uint64_t r, std::uint32_t width)
        {
            return r >= width ? 0 : l >> r;
        } },
            { Opcode::ShiftRightArithmetic, [](std::uint64_t l, std::uint64_t r, std::uint32_t width)
        {
            return static_cast<std::uint64_t>(signedOf(l, width) >> std::min<std::uint64_t>(r, width - 1));
        } },
            { Opcode::Not, [](std::uint64_t l, std::uint64_t, std::uint32_t)
        {
            return ~l;
        } },
            { Opcode::Neg, [](std::uint64_t l, std::uint64_t, std::uint32_t)
        {
            return 0 - l;
        } },
        };

        // An integer operation of constants as the constant it computes, in place.
        void fold(bil::Block& block, std::uint32_t at)
        {
            Operation& operation = block.Operations[at];
            const std::uint32_t operandCount = bil::operandCount(operation);
            if (!bil::isIn(operation.DataType, bil::IntegerTypeMask) || operandCount == 0)
            {
                return;
            }
            for (std::uint32_t i = 0; i < operandCount; i++)
            {
                if (!isConstant(block, operation.Operands[i]))
                {
                    return;
                }
            }
            const std::uint64_t left = constantOf(block, operation.Operands[0]);
            std::uint64_t result = 0;
            if (operation.Code == Opcode::ZeroExtend || operation.Code == Opcode::Truncate)
            {
                result = left;
            }
            else if (operation.Code == Opcode::SignExtend)
            {
                result = static_cast<std::uint64_t>(signedOf(left, widthOf(block.Operations[operation.Operands[0]])));
            }
            else if (operation.Code == Opcode::Extract)
            {
                // Its Auxiliary bits from bit Immediate up.
                const std::uint64_t count = operation.Auxiliary;
                result = (left >> operation.Immediate) & (count >= 64 ? ~std::uint64_t{ 0 } : (std::uint64_t{ 1 } << count) - 1);
            }
            else
            {
                const auto found = std::ranges::find_if(FoldTable, [&](const auto& entry)
                {
                    return entry.first == operation.Code;
                });
                if (found == std::end(FoldTable))
                {
                    return;
                }
                result = found->second(left, operandCount > 1 ? constantOf(block, operation.Operands[1]) : 0, widthOf(operation));
            }
            operation = { .Code = Opcode::Const, .DataType = operation.DataType, .Operands = {}, .Immediate = result & maskOf(operation), .Auxiliary = 0, .Source = operation.Source };
        }

        // A condition or a flag of the flags an operation of constants leaves, as the i1
        // constant it is, in place, where no flag it reads is one the operation leaves
        // unspecified or takes from the flags before it.
        void foldFlags(bil::Block& block, std::uint32_t at)
        {
            Operation& operation = block.Operations[at];
            if (operation.Code != Opcode::Condition && operation.Code != Opcode::FlagBit)
            {
                return;
            }
            const Operation& flags = block.Operations[operation.Operands[0]];
            if (flags.Code != Opcode::FlagsOf)
            {
                return;
            }
            const bil::FlagsDefinition& definition = bil::definitionOf(bil::kindOf(flags.Auxiliary));
            const Type width = bil::widthOf(flags.Auxiliary);
            if (!bil::isIn(width, bil::IntegerTypeMask))
            {
                return;
            }
            for (std::uint32_t i = 0; i < definition.DataOperands; i++)
            {
                if (!isConstant(block, flags.Operands[i]))
                {
                    return;
                }
            }
            const std::uint64_t a = constantOf(block, flags.Operands[0]);
            const std::uint64_t b = definition.DataOperands > 1 ? constantOf(block, flags.Operands[1]) : 0;
            const bil::FlagsValue left = bil::flagsOf(definition.Kind, width, a, b, bil::FlagsValue{ .Flags = 0, .Undefined = bil::StatusMask });
            const auto condition = static_cast<std::uint32_t>(operation.Immediate);
            const std::uint32_t read = operation.Code == Opcode::Condition ? bil::conditionFlags(condition) : std::uint32_t{ 1 } << operation.Immediate;
            if ((read & left.Undefined) != 0)
            {
                return;
            }
            const bool holds = operation.Code == Opcode::Condition ? bil::conditionHolds(condition, left.Flags) : (left.Flags & read) != 0;
            operation = { .Code = Opcode::Const, .DataType = Type::I1, .Operands = {}, .Immediate = holds ? 1u : 0u, .Auxiliary = 0, .Source = operation.Source };
        }

        // A constant as the second operand of a logical operation, where forms take it as an
        // immediate: its flags are of its result, which the order does not change.
        void orderConstant(bil::Block& block, std::uint32_t at)
        {
            Operation& operation = block.Operations[at];
            const bool logical = operation.Code == Opcode::And || operation.Code == Opcode::Or || operation.Code == Opcode::Xor;
            if (logical && isConstant(block, operation.Operands[0]) && !isConstant(block, operation.Operands[1]))
            {
                std::swap(operation.Operands[0], operation.Operands[1]);
            }
        }

        // A branch on a constant as a jump to where it goes.
        void foldBranch(bil::Block& block, std::uint32_t at)
        {
            Operation& operation = block.Operations[at];
            if (operation.Code != Opcode::Branch || !isConstant(block, operation.Operands[0]))
            {
                return;
            }
            const std::uint64_t target = constantOf(block, operation.Operands[0]) != 0 ? operation.Immediate : operation.Auxiliary;
            operation = { .Code = Opcode::Jump, .DataType = operation.DataType, .Operands = {}, .Immediate = target, .Auxiliary = 0, .Source = operation.Source };
        }

        // select(c, a, b) of a constant c: a or b.
        std::uint32_t select(bil::Block& block, std::uint32_t at)
        {
            const Operation& operation = block.Operations[at];
            if (!isConstant(block, operation.Operands[0]))
            {
                return Unchanged;
            }
            return constantOf(block, operation.Operands[0]) != 0 ? operation.Operands[1] : operation.Operands[2];
        }

        // The operand an integer operation of a constant that changes nothing leaves:
        // x of add(x, 0), add(0, x), sub(x, 0), or(x, 0), xor(x, 0), a shift of x by 0,
        // and and(x, c) of a c with every bit of the type; Unchanged where it is none.
        std::uint32_t identity(const bil::Block& block, std::uint32_t at)
        {
            const Operation& operation = block.Operations[at];
            if (!bil::isIn(operation.DataType, bil::IntegerTypeMask) || bil::operandCount(operation) != 2)
            {
                return Unchanged;
            }
            const std::uint32_t width = widthOf(operation);
            const std::uint64_t whole = width >= 64 ? ~std::uint64_t{ 0 } : (std::uint64_t{ 1 } << width) - 1;
            const auto is = [&](std::uint32_t value, std::uint64_t wanted)
            {
                return isConstant(block, value) && (constantOf(block, value) & whole) == wanted;
            };
            if (operation.Code == Opcode::Add && is(operation.Operands[0], 0))
            {
                return operation.Operands[1];
            }
            if (operation.Code == Opcode::And)
            {
                return is(operation.Operands[1], whole) ? operation.Operands[0] : Unchanged;
            }
            return is(operation.Operands[1], 0) ? operation.Operands[0] : Unchanged;
        }

        // sub(0, zext(b)) of an i1 b: sext(b), all ones where b is set, rewritten in place;
        // i386's SBB of a register from itself is sub(sub(x, x), zext(CF)), whose sub(x, x)
        // is zero too where it stays, which the SBB's flags describe. Of a value a flag's
        // computation reads too: its value is the same, and the lowering's SBB of the
        // result from itself, with the flags of it, is of sext(CF).
        std::uint32_t borrow(bil::Block& block, std::uint32_t at)
        {
            Operation& operation = block.Operations[at];
            const Operation& minuend = block.Operations[operation.Operands[0]];
            const Operation& subtracted = block.Operations[operation.Operands[1]];
            const bool itself = minuend.Code == Opcode::Sub && minuend.Operands[0] == minuend.Operands[1];
            const bool zero = itself || (isConstant(block, operation.Operands[0]) && constantOf(block, operation.Operands[0]) == 0);
            if (zero && subtracted.Code == Opcode::ZeroExtend && block.Operations[subtracted.Operands[0]].DataType == Type::I1)
            {
                const std::uint32_t bit = subtracted.Operands[0];
                operation.Code = Opcode::SignExtend;
                operation.Operands = {};
                operation.Operands[0] = bit;
            }
            return Unchanged;
        }

        // sub(x, x): zero, rewritten in place; else as borrow.
        std::uint32_t difference(bil::Block& block, std::uint32_t at)
        {
            Operation& operation = block.Operations[at];
            if (operation.Operands[0] == operation.Operands[1])
            {
                operation = { .Code = Opcode::Const, .DataType = operation.DataType, .Operands = {}, .Immediate = 0, .Auxiliary = 0, .Source = operation.Source };
                return Unchanged;
            }
            if (const std::uint32_t same = identity(block, at); same != Unchanged)
            {
                return same;
            }
            return borrow(block, at);
        }

        // and(and(x, a), b) where b keeps every bit of a: and(x, a). The x87's register
        // indices are masked so at each read.
        std::uint32_t mask(bil::Block& block, std::uint32_t at)
        {
            const Operation& operation = block.Operations[at];
            const std::uint32_t inner = operation.Operands[0];
            const Operation& innerOperation = block.Operations[inner];
            if (!isConstant(block, operation.Operands[1]) || innerOperation.Code != Opcode::And || !isConstant(block, innerOperation.Operands[1]))
            {
                return Unchanged;
            }
            const std::uint64_t kept = constantOf(block, innerOperation.Operands[1]);
            return (kept & constantOf(block, operation.Operands[1])) == kept ? inner : Unchanged;
        }

        // x of or(x, other) or or(other, x); Unchanged where value is no such or.
        std::uint32_t besideOf(const bil::Block& block, std::uint32_t value, std::uint32_t other)
        {
            const Operation& operation = block.Operations[value];
            if (operation.Code != Opcode::Or)
            {
                return Unchanged;
            }
            if (operation.Operands[1] == other)
            {
                return operation.Operands[0];
            }
            if (operation.Operands[0] == other)
            {
                return operation.Operands[1];
            }
            return Unchanged;
        }

        // or(x, x): x. or(or(x, m), m): or(x, m), as each x87 push sets the tag of the
        // register it fills.
        std::uint32_t disjunction(bil::Block& block, std::uint32_t at)
        {
            const Operation& operation = block.Operations[at];
            if (const std::uint32_t same = identity(block, at); same != Unchanged)
            {
                return same;
            }
            if (operation.Operands[0] == operation.Operands[1])
            {
                return operation.Operands[0];
            }
            for (std::uint32_t i = 0; i < 2; i++)
            {
                if (besideOf(block, operation.Operands[i], operation.Operands[1 - i]) != Unchanged)
                {
                    return operation.Operands[i];
                }
            }
            return Unchanged;
        }

        // As identity, of a rule.
        std::uint32_t unchanging(bil::Block& block, std::uint32_t at)
        {
            return identity(block, at);
        }

        // and(or(x, m), not m): and(x, not m), as an x87 pop clears the tag its push set.
        // Then and(x, x) and mask's rule.
        std::uint32_t conjunction(bil::Block& block, std::uint32_t at)
        {
            Operation& operation = block.Operations[at];
            for (std::uint32_t i = 0; i < 2; i++)
            {
                const Operation& other = block.Operations[operation.Operands[1 - i]];
                if (other.Code != Opcode::Not)
                {
                    continue;
                }
                const std::uint32_t kept = besideOf(block, operation.Operands[i], other.Operands[0]);
                if (kept != Unchanged)
                {
                    operation.Operands[i] = kept;
                }
            }
            if (operation.Operands[0] == operation.Operands[1])
            {
                return operation.Operands[0];
            }
            if (const std::uint32_t same = identity(block, at); same != Unchanged)
            {
                return same;
            }
            return mask(block, at);
        }

        // unpackf80(packf80lo(x), packf80hi(x)): x, as FRSTOR reads what FNSAVE wrote.
        std::uint32_t unpack(bil::Block& block, std::uint32_t at)
        {
            const Operation& operation = block.Operations[at];
            const Operation& low = block.Operations[operation.Operands[0]];
            const Operation& high = block.Operations[operation.Operands[1]];
            if (low.Code != Opcode::PackF80Low || high.Code != Opcode::PackF80High || low.Operands[0] != high.Operands[0])
            {
                return Unchanged;
            }
            return low.Operands[0];
        }

        // extractlane(insertlane(v, x, j), k), the lanes of one format: x where j is k, else
        // the lane of v, operand 0 rewritten to it, through every such insertion.
        std::uint32_t extractLane(bil::Block& block, std::uint32_t at)
        {
            Operation& operation = block.Operations[at];
            while (true)
            {
                const Operation& inserted = block.Operations[operation.Operands[0]];
                if (inserted.Code != Opcode::InsertLane || inserted.Auxiliary != operation.Auxiliary)
                {
                    return Unchanged;
                }
                if (inserted.Immediate == operation.Immediate)
                {
                    return inserted.Operands[1];
                }
                operation.Operands[0] = inserted.Operands[0];
            }
        }

        // insertlane(insertlane(v, a, k), b, k), the lanes of one format: insertlane(v, b,
        // k), operand 0 rewritten, as a scalar operation's lane is written over again.
        std::uint32_t insertLane(bil::Block& block, std::uint32_t at)
        {
            Operation& operation = block.Operations[at];
            while (true)
            {
                const Operation& inserted = block.Operations[operation.Operands[0]];
                if (inserted.Code != Opcode::InsertLane || inserted.Auxiliary != operation.Auxiliary || inserted.Immediate != operation.Immediate)
                {
                    return Unchanged;
                }
                operation.Operands[0] = inserted.Operands[0];
            }
        }

        // trunc(x) of an operation whose low bits are its operands' own, each an
        // extension of a value of the truncation's type: that operation of the type, the
        // truncation rewritten in place. An addition, subtraction, product or logic of any
        // extensions; a shift left by a count below the type's bits; a logical shift
        // right so of a zero extension, an arithmetic one so of a sign extension.
        void narrow(bil::Block& block, std::uint32_t at)
        {
            const Operation& truncation = block.Operations[at];
            const Type type = truncation.DataType;
            const std::uint32_t width = widthOf(truncation);
            const Operation wide = block.Operations[truncation.Operands[0]];
            if (wide.DataType != Type::I64)
            {
                return;
            }
            // The value of the type an operand extends, by the extension required, any
            // where it is Const.
            const auto extended = [&](std::uint32_t value, Opcode required) -> std::optional<std::uint32_t>
            {
                const Operation& operation = block.Operations[value];
                const bool extends = operation.Code == Opcode::ZeroExtend || operation.Code == Opcode::SignExtend;
                if (extends && block.Operations[operation.Operands[0]].DataType == type && (required == Opcode::Const || operation.Code == required))
                {
                    return operation.Operands[0];
                }
                return std::nullopt;
            };
            Opcode required = Opcode::Const;
            switch (wide.Code)
            {
            case Opcode::Add:
            case Opcode::Sub:
            case Opcode::Mul:
            case Opcode::And:
            case Opcode::Or:
            case Opcode::Xor:
            case Opcode::ShiftLeft:
                break;
            case Opcode::ShiftRight:
                required = Opcode::ZeroExtend;
                break;
            case Opcode::ShiftRightArithmetic:
                required = Opcode::SignExtend;
                break;
            default:
                return;
            }
            const std::optional<std::uint32_t> left = extended(wide.Operands[0], required);
            const std::optional<std::uint32_t> right = extended(wide.Operands[1], Opcode::Const);
            if (!left || !right)
            {
                return;
            }
            const bool shifts = wide.Code == Opcode::ShiftLeft || wide.Code == Opcode::ShiftRight || wide.Code == Opcode::ShiftRightArithmetic;
            if (shifts && (!isConstant(block, *right) || constantOf(block, *right) >= width))
            {
                return;
            }
            Operation& rewritten = block.Operations[at];
            rewritten.Code = wide.Code;
            rewritten.Operands = {};
            rewritten.Operands[0] = *left;
            rewritten.Operands[1] = *right;
        }

        // froundprecision(x, c) of a constant control word c whose PC, its bits 8 and 9,
        // is not 00: x, which it leaves as it is.
        std::uint32_t precision(bil::Block& block, std::uint32_t at)
        {
            constexpr std::uint32_t PrecisionShift = 8;
            const Operation& operation = block.Operations[at];
            if (!isConstant(block, operation.Operands[1]) || ((constantOf(block, operation.Operands[1]) >> PrecisionShift) & 3) == 0)
            {
                return Unchanged;
            }
            return operation.Operands[0];
        }

        struct RuleEntry
        {
            Opcode Code;
            Rule Apply;
            // Whether it applies to values a flag's computation reads, whose idioms name
            // the operation they describe.
            bool Described;
        };

        constexpr RuleEntry RuleTable[] = {
            { Opcode::Select, select, true },
            { Opcode::Truncate, truncate, true },
            { Opcode::Extract, extract, true },
            { Opcode::ZeroExtend, extend, true },
            { Opcode::SignExtend, extend, true },
            { Opcode::And, conjunction, false },
            { Opcode::Or, disjunction, false },
            { Opcode::Add, unchanging, false },
            { Opcode::Xor, unchanging, false },
            { Opcode::ShiftLeft, unchanging, false },
            { Opcode::ShiftRight, unchanging, false },
            { Opcode::ShiftRightArithmetic, unchanging, false },
            { Opcode::Sub, difference, false },
            { Opcode::Sub, borrow, true },
            { Opcode::UnpackF80, unpack, true },
            { Opcode::ExtractLane, extractLane, true },
            { Opcode::InsertLane, insertLane, true },
            { Opcode::FRoundPrecision, precision, true },
        };

        Rule ruleOf(Opcode code, bool described)
        {
            for (const RuleEntry& entry : RuleTable)
            {
                if (entry.Code == code && (entry.Described || !described))
                {
                    return entry.Apply;
                }
            }
            return nullptr;
        }
    }

    void simplify(bil::Block& block)
    {
        thread_local std::vector<std::uint32_t> s_Replacement;
        thread_local std::vector<bool> s_Described;
        std::vector<std::uint32_t>& replacement = s_Replacement;
        std::vector<bool>& described = s_Described;
        replacement.resize(block.Operations.size());
        // The values a flag's computation reads, from the i1s back: those that stay operations.
        described.assign(block.Operations.size(), false);
        for (std::uint32_t at = static_cast<std::uint32_t>(block.Operations.size()); at-- > 0;)
        {
            const Operation& operation = block.Operations[at];
            if (operation.DataType != Type::I1 && !described[at])
            {
                continue;
            }
            const std::uint32_t operandCount = bil::operandCount(operation);
            for (std::uint32_t i = 0; i < operandCount; i++)
            {
                described[operation.Operands[i]] = true;
            }
        }
        // Truncations narrowed first, while the extensions of constants they read are
        // still extensions: the folds below make them wide constants. Described ones
        // too: the narrow operation is the same value, and no flag's idiom names a
        // truncation.
        for (std::uint32_t at = 0; at < block.Operations.size(); at++)
        {
            if (block.Operations[at].Code == Opcode::Truncate)
            {
                narrow(block, at);
            }
        }
        for (std::uint32_t at = 0; at < block.Operations.size(); at++)
        {
            Operation& operation = block.Operations[at];
            replacement[at] = at;
            const std::uint32_t operandCount = bil::operandCount(operation);
            for (std::uint32_t i = 0; i < operandCount; i++)
            {
                operation.Operands[i] = replacement[operation.Operands[i]];
            }
            if (operation.Code != Opcode::Store && operation.Code != Opcode::SetState)
            {
                fold(block, at);
                orderConstant(block, at);
                foldFlags(block, at);
                foldBranch(block, at);
            }
            if (const Rule rule = ruleOf(operation.Code, described[at]))
            {
                const std::uint32_t same = rule(block, at);
                if (same != Unchanged && block.Operations[same].DataType == operation.DataType)
                {
                    replacement[at] = same;
                }
            }
        }
    }
}

#include "magnum/BlockPass.hpp"

#include "bil/ValueForm.hpp"

#include <algorithm>
#include <cstdint>
#include <vector>

namespace bjit::magnum
{
    namespace
    {
        using bil::Op;
        using bil::Opcode;
        using bil::Type;

        constexpr std::uint32_t Unchanged = 0xFFFFFFFF;

        std::uint32_t widthOf(const Op& op)
        {
            return bil::bitWidth(op.DataType);
        }

        // Each rule gives the value op at is the same as, or Unchanged, and may rewrite op
        // into a simpler one of the same value.
        using Rule = std::uint32_t (*)(bil::Block& block, std::uint32_t at);

        // trunc(x): x's low bits where an op already has them. A truncation of a wider
        // one stays as it is: flag idioms, parity's among them, name the value they
        // describe through it.
        std::uint32_t truncate(bil::Block& block, std::uint32_t at)
        {
            const Op& op = block.Ops[at];
            return bil::lowBits(block, op.Operands[0], widthOf(op));
        }

        bool isConstant(const bil::Block& block, std::uint32_t value)
        {
            return block.Ops[value].Code == Opcode::Const;
        }

        std::uint64_t constantOf(const bil::Block& block, std::uint32_t value)
        {
            return block.Ops[value].Immediate;
        }

        // Whether the bits of value from offset, count of them, are known to be zero: a
        // constant's, those above a zero extension's operand, those under a shift left by
        // a constant or of the bits shifted up that are, or both of an or's.
        bool zeroAt(const bil::Block& block, std::uint32_t value, std::uint32_t offset, std::uint32_t count)
        {
            const Op& op = block.Ops[value];
            if (op.Code == Opcode::Const)
            {
                const std::uint64_t mask = count >= 64 ? ~std::uint64_t{ 0 } : (std::uint64_t{ 1 } << count) - 1;
                return offset >= 64 || ((op.Immediate >> offset) & mask) == 0;
            }
            if (op.Code == Opcode::ZeroExtend)
            {
                return offset >= widthOf(block.Ops[op.Operands[0]]) || zeroAt(block, op.Operands[0], offset, count);
            }
            if (op.Code == Opcode::Truncate)
            {
                return zeroAt(block, op.Operands[0], offset, count);
            }
            if (op.Code == Opcode::And)
            {
                return zeroAt(block, op.Operands[0], offset, count) || zeroAt(block, op.Operands[1], offset, count);
            }
            if (op.Code == Opcode::ShiftLeft && isConstant(block, op.Operands[1]) && constantOf(block, op.Operands[1]) < widthOf(op))
            {
                const auto shift = static_cast<std::uint32_t>(constantOf(block, op.Operands[1]));
                if (offset + count <= shift)
                {
                    return true;
                }
                return offset >= shift && zeroAt(block, op.Operands[0], offset - shift, count);
            }
            if (op.Code == Opcode::Or)
            {
                return zeroAt(block, op.Operands[0], offset, count) && zeroAt(block, op.Operands[1], offset, count);
            }
            return false;
        }

        // extract(x, offset, width) of where x's bits came from: of an extract, of an
        // insert's part or what it was inserted into, and within such a packed word, as
        // FNSTSW packs the status word and SAHF unpacks it, of an or's operand where the
        // other's are zero, of what a shift left by a constant or a zero extension moved
        // there. An or that is no packing's, such as an instruction's whose flags read its
        // bits, is left as it is: the flags' idioms name it. Then, of the op's own width,
        // as trunc.
        std::uint32_t extract(bil::Block& block, std::uint32_t at)
        {
            Op& op = block.Ops[at];
            bool packed = false;
            for (;;)
            {
                const Op& from = block.Ops[op.Operands[0]];
                const auto offset = static_cast<std::uint32_t>(op.Immediate);
                const auto count = static_cast<std::uint32_t>(op.Auxiliary);
                if (from.Code == Opcode::Extract)
                {
                    op.Operands[0] = from.Operands[0];
                    op.Immediate += from.Immediate;
                    packed = true;
                    continue;
                }
                if (from.Code == Opcode::Insert)
                {
                    const auto low = static_cast<std::uint32_t>(from.Immediate);
                    const auto high = low + static_cast<std::uint32_t>(from.Auxiliary);
                    if (offset >= low && offset + count <= high)
                    {
                        op.Operands[0] = from.Operands[1];
                        op.Immediate = offset - low;
                    }
                    else if (offset + count <= low || offset >= high)
                    {
                        op.Operands[0] = from.Operands[0];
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
                    op.Operands[0] = from.Operands[1];
                    continue;
                }
                if (from.Code == Opcode::Or && zeroAt(block, from.Operands[1], offset, count))
                {
                    op.Operands[0] = from.Operands[0];
                    continue;
                }
                if (from.Code == Opcode::ShiftLeft && isConstant(block, from.Operands[1]) && constantOf(block, from.Operands[1]) <= offset)
                {
                    op.Immediate = offset - constantOf(block, from.Operands[1]);
                    op.Operands[0] = from.Operands[0];
                    continue;
                }
                if (from.Code == Opcode::ZeroExtend && offset + count <= widthOf(block.Ops[from.Operands[0]]))
                {
                    op.Operands[0] = from.Operands[0];
                    continue;
                }
                break;
            }
            if (op.Immediate != 0 || op.Auxiliary != widthOf(op))
            {
                return Unchanged;
            }
            return bil::lowBits(block, op.Operands[0], widthOf(op));
        }

        // An extension to the width its operand already has: the operand. An extension of
        // an extension stays two: the lifter's wide shapes, such as IMUL's sext(sext(x)),
        // name the value at the instruction's own width through them.
        std::uint32_t extend(bil::Block& block, std::uint32_t at)
        {
            const Op& op = block.Ops[at];
            return widthOf(block.Ops[op.Operands[0]]) == widthOf(op) ? op.Operands[0] : Unchanged;
        }

        std::uint64_t maskOf(const Op& op)
        {
            const std::uint32_t width = widthOf(op);
            return width >= 64 ? ~std::uint64_t{ 0 } : (std::uint64_t{ 1 } << width) - 1;
        }

        // The operation on constants that an integer op is, folded into a constant of its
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

        // An integer op of constants as the constant it computes, in place, where nothing
        // that describes a flag reads it: flag idioms name the op whose flags they are.
        void fold(bil::Block& block, std::uint32_t at)
        {
            Op& op = block.Ops[at];
            const std::uint32_t operandCount = bil::info(op.Code).OperandCount;
            if (!bil::isIn(op.DataType, bil::IntegerTypeMask) || operandCount == 0)
            {
                return;
            }
            for (std::uint32_t i = 0; i < operandCount; i++)
            {
                if (!isConstant(block, op.Operands[i]))
                {
                    return;
                }
            }
            const std::uint64_t left = constantOf(block, op.Operands[0]);
            std::uint64_t result = 0;
            if (op.Code == Opcode::ZeroExtend || op.Code == Opcode::Truncate)
            {
                result = left;
            }
            else if (op.Code == Opcode::SignExtend)
            {
                result = static_cast<std::uint64_t>(signedOf(left, widthOf(block.Ops[op.Operands[0]])));
            }
            else
            {
                const auto found = std::ranges::find_if(FoldTable, [&](const auto& entry)
                {
                    return entry.first == op.Code;
                });
                if (found == std::end(FoldTable))
                {
                    return;
                }
                result = found->second(left, operandCount > 1 ? constantOf(block, op.Operands[1]) : 0, widthOf(op));
            }
            op = { .Code = Opcode::Const, .DataType = op.DataType, .Operands = {}, .Immediate = result & maskOf(op), .Auxiliary = 0, .Source = op.Source };
        }

        // select(c, a, b) of a constant c: a or b.
        std::uint32_t select(bil::Block& block, std::uint32_t at)
        {
            const Op& op = block.Ops[at];
            if (!isConstant(block, op.Operands[0]))
            {
                return Unchanged;
            }
            return constantOf(block, op.Operands[0]) != 0 ? op.Operands[1] : op.Operands[2];
        }

        // and(and(x, a), b) where b keeps every bit of a: and(x, a). The x87's register
        // indices are masked so at each read.
        std::uint32_t mask(bil::Block& block, std::uint32_t at)
        {
            const Op& op = block.Ops[at];
            const std::uint32_t inner = op.Operands[0];
            const Op& innerOp = block.Ops[inner];
            if (!isConstant(block, op.Operands[1]) || innerOp.Code != Opcode::And || !isConstant(block, innerOp.Operands[1]))
            {
                return Unchanged;
            }
            const std::uint64_t kept = constantOf(block, innerOp.Operands[1]);
            return (kept & constantOf(block, op.Operands[1])) == kept ? inner : Unchanged;
        }

        // unpackf80(packf80lo(x), packf80hi(x)): x, as FRSTOR reads what FNSAVE wrote.
        std::uint32_t unpack(bil::Block& block, std::uint32_t at)
        {
            const Op& op = block.Ops[at];
            const Op& low = block.Ops[op.Operands[0]];
            const Op& high = block.Ops[op.Operands[1]];
            if (low.Code != Opcode::PackF80Low || high.Code != Opcode::PackF80High || low.Operands[0] != high.Operands[0])
            {
                return Unchanged;
            }
            return low.Operands[0];
        }

        struct RuleEntry
        {
            Opcode Code;
            Rule Apply;
            // Whether it applies to values a flag's computation reads, whose idioms name
            // the op they describe.
            bool Described;
        };

        constexpr RuleEntry RuleTable[] = {
            { Opcode::Select, select, true },
            { Opcode::Truncate, truncate, true },
            { Opcode::Extract, extract, true },
            { Opcode::ZeroExtend, extend, true },
            { Opcode::SignExtend, extend, true },
            { Opcode::And, mask, false },
            { Opcode::UnpackF80, unpack, true },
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
        replacement.resize(block.Ops.size());
        // The values a flag's computation reads, from the i1s back: those that stay ops.
        described.assign(block.Ops.size(), false);
        for (std::uint32_t at = static_cast<std::uint32_t>(block.Ops.size()); at-- > 0;)
        {
            const Op& op = block.Ops[at];
            if (op.DataType != Type::I1 && !described[at])
            {
                continue;
            }
            const std::uint32_t operandCount = bil::info(op.Code).OperandCount;
            for (std::uint32_t i = 0; i < operandCount; i++)
            {
                described[op.Operands[i]] = true;
            }
        }
        for (std::uint32_t at = 0; at < block.Ops.size(); at++)
        {
            Op& op = block.Ops[at];
            replacement[at] = at;
            const std::uint32_t operandCount = bil::info(op.Code).OperandCount;
            for (std::uint32_t i = 0; i < operandCount; i++)
            {
                op.Operands[i] = replacement[op.Operands[i]];
            }
            if (!described[at] && op.Code != Opcode::Store && op.Code != Opcode::SetState)
            {
                fold(block, at);
            }
            if (const Rule rule = ruleOf(op.Code, described[at]))
            {
                const std::uint32_t same = rule(block, at);
                if (same != Unchanged && block.Ops[same].DataType == op.DataType)
                {
                    replacement[at] = same;
                }
            }
        }
    }
}

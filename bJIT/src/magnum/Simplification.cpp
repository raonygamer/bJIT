#include "magnum/BlockPass.hpp"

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

        // value's low width bits, where an op already computes them: value itself where it
        // is that wide, the value an extension or truncation took them from, or the part
        // an insert put there.
        std::uint32_t lowBits(const bil::Block& block, std::uint32_t value, std::uint32_t width)
        {
            const Op& op = block.Ops[value];
            if (widthOf(op) == width)
            {
                return value;
            }
            const bool extends = op.Code == Opcode::ZeroExtend || op.Code == Opcode::SignExtend;
            if ((extends || op.Code == Opcode::Truncate) && widthOf(block.Ops[op.Operands[0]]) >= width)
            {
                return lowBits(block, op.Operands[0], width);
            }
            if (op.Code == Opcode::Insert && op.Immediate == 0 && op.Auxiliary >= width && widthOf(block.Ops[op.Operands[1]]) >= width)
            {
                return lowBits(block, op.Operands[1], width);
            }
            return Unchanged;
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
            return lowBits(block, op.Operands[0], widthOf(op));
        }

        // extract(x, 0, width) of the op's own width: as trunc.
        std::uint32_t extract(bil::Block& block, std::uint32_t at)
        {
            const Op& op = block.Ops[at];
            if (op.Immediate != 0 || op.Auxiliary != widthOf(op))
            {
                return Unchanged;
            }
            return lowBits(block, op.Operands[0], widthOf(op));
        }

        // zext(zext(y)) as zext(y), sext(sext(y)) as sext(y).
        std::uint32_t extend(bil::Block& block, std::uint32_t at)
        {
            Op& op = block.Ops[at];
            const Op& source = block.Ops[op.Operands[0]];
            if (widthOf(source) == widthOf(op))
            {
                return op.Operands[0];
            }
            if (source.Code == op.Code)
            {
                op.Operands[0] = source.Operands[0];
            }
            return Unchanged;
        }

        constexpr std::pair<Opcode, Rule> RuleTable[] = {
            { Opcode::Truncate, truncate },
            { Opcode::Extract, extract },
            { Opcode::ZeroExtend, extend },
            { Opcode::SignExtend, extend },
        };

        Rule ruleOf(Opcode code)
        {
            for (const auto& [ruled, rule] : RuleTable)
            {
                if (ruled == code)
                {
                    return rule;
                }
            }
            return nullptr;
        }
    }

    void simplify(bil::Block& block)
    {
        thread_local std::vector<std::uint32_t> s_Replacement;
        std::vector<std::uint32_t>& replacement = s_Replacement;
        replacement.resize(block.Ops.size());
        for (std::uint32_t at = 0; at < block.Ops.size(); at++)
        {
            Op& op = block.Ops[at];
            replacement[at] = at;
            const std::uint32_t operandCount = bil::info(op.Code).OperandCount;
            for (std::uint32_t i = 0; i < operandCount; i++)
            {
                op.Operands[i] = replacement[op.Operands[i]];
            }
            if (const Rule rule = ruleOf(op.Code))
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

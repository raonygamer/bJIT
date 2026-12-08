#include "magnum/BlockPass.hpp"

#include <algorithm>
#include <cstdint>
#include <iterator>
#include <vector>

namespace bjit::magnum
{
    namespace
    {
        using bil::Op;
        using bil::Opcode;

        // The ops with a value that do something besides computing it: atomic accesses,
        // and divisions, which fault where an i386's do.
        constexpr Opcode EffectTable[] = {
            Opcode::AtomicRMW,
            Opcode::CmpXchg,
            Opcode::DivUnsigned,
            Opcode::DivSigned,
            Opcode::RemUnsigned,
            Opcode::RemSigned,
        };

        bool hasEffect(Opcode code)
        {
            return !bil::info(code).HasResult || std::ranges::find(EffectTable, code) != std::end(EffectTable);
        }
    }

    void eliminateDeadOps(bil::Block& block)
    {
        std::vector<Op>& ops = block.Ops;
        thread_local std::vector<std::uint32_t> s_Number;
        std::vector<std::uint32_t>& number = s_Number;
        // Marks the ops kept, from the last, which are used only by later ones.
        number.assign(ops.size(), 0);
        for (std::uint32_t at = static_cast<std::uint32_t>(ops.size()); at-- > 0;)
        {
            const Op& op = ops[at];
            if (number[at] == 0 && !hasEffect(op.Code))
            {
                continue;
            }
            number[at] = 1;
            const std::uint32_t operandCount = bil::info(op.Code).OperandCount;
            for (std::uint32_t i = 0; i < operandCount; i++)
            {
                number[op.Operands[i]] = 1;
            }
        }
        std::uint32_t kept = 0;
        for (std::uint32_t at = 0; at < ops.size(); at++)
        {
            if (number[at] == 0)
            {
                continue;
            }
            Op op = ops[at];
            const std::uint32_t operandCount = bil::info(op.Code).OperandCount;
            for (std::uint32_t i = 0; i < operandCount; i++)
            {
                op.Operands[i] = number[op.Operands[i]];
            }
            number[at] = kept;
            ops[kept++] = op;
        }
        ops.resize(kept);
    }

}

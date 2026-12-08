#include "magnum/BlockPass.hpp"

#include <algorithm>
#include <cstdint>
#include <vector>

namespace bjit::magnum
{
    void isolateInstructions(bil::Block& block, std::span<const Address> isolated)
    {
        if (isolated.empty())
        {
            return;
        }
        const auto isIsolated = [&](Address source)
        {
            return std::ranges::find(isolated, source) != isolated.end();
        };
        std::vector<bil::Op>& ops = block.Ops;
        thread_local std::vector<bil::Op> s_Ops;
        thread_local std::vector<std::uint32_t> s_Number;
        std::vector<bil::Op>& rewritten = s_Ops;
        std::vector<std::uint32_t>& number = s_Number;
        rewritten.clear();
        number.resize(ops.size());
        const auto barrier = [&](Address source)
        {
            rewritten.push_back({ .Code = bil::Opcode::Barrier, .DataType = bil::Type::I32, .Operands = {}, .Immediate = 0, .Auxiliary = 0, .Source = source });
        };
        for (std::uint32_t at = 0; at < ops.size(); at++)
        {
            bil::Op op = ops[at];
            const bool starts = at == 0 || ops[at - 1].Source != op.Source;
            const bool ends = at + 1 == ops.size() || ops[at + 1].Source != op.Source;
            if (starts && isIsolated(op.Source))
            {
                barrier(op.Source);
            }
            const std::uint32_t operandCount = bil::info(op.Code).OperandCount;
            for (std::uint32_t i = 0; i < operandCount; i++)
            {
                op.Operands[i] = number[op.Operands[i]];
            }
            number[at] = static_cast<std::uint32_t>(rewritten.size());
            rewritten.push_back(op);
            if (ends && isIsolated(op.Source) && !bil::info(op.Code).Terminator)
            {
                barrier(op.Source);
            }
        }
        ops.swap(rewritten);
    }
}

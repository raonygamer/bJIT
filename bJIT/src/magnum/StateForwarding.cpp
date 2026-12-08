#include "magnum/BlockPass.hpp"

#include <algorithm>
#include <cstdint>
#include <vector>

namespace bjit::magnum
{
    namespace
    {
        using bil::Op;
        using bil::Opcode;

        constexpr std::uint32_t Unknown = 0xFFFFFFFF;

        // A getstateat or setstateat at a constant index, as the getstate or setstate of
        // the slot it indexes; setstateat's value becomes its only operand.
        void resolveIndex(Op& op, const bil::Block& block)
        {
            const Op& index = block.Ops[op.Operands[0]];
            if (index.Code != Opcode::Const)
            {
                return;
            }
            const bil::SlotArray* array = block.Layout->arrayAt(static_cast<std::uint32_t>(op.Immediate));
            const std::uint32_t slot = array->First + static_cast<std::uint32_t>(index.Immediate) % array->Length;
            if (op.Code == Opcode::GetStateAt)
            {
                op = { .Code = Opcode::GetState, .DataType = op.DataType, .Operands = {}, .Immediate = slot, .Auxiliary = 0, .Source = op.Source };
            }
            else
            {
                op = { .Code = Opcode::SetState, .DataType = op.DataType, .Operands = { op.Operands[1] }, .Immediate = slot, .Auxiliary = 0, .Source = op.Source };
            }
        }
    }

    void forwardState(bil::Block& block)
    {
        const std::uint32_t slotCount = block.Layout->size();
        thread_local std::vector<std::uint32_t> s_Known;
        thread_local std::vector<std::uint32_t> s_Replacement;
        std::vector<std::uint32_t>& known = s_Known;
        std::vector<std::uint32_t>& replacement = s_Replacement;
        known.assign(slotCount, Unknown);
        replacement.resize(block.Ops.size());
        const auto forget = [&](std::uint32_t first, std::uint32_t count)
        {
            std::fill_n(known.begin() + first, count, Unknown);
        };
        for (std::uint32_t at = 0; at < block.Ops.size(); at++)
        {
            Op& op = block.Ops[at];
            replacement[at] = at;
            const std::uint32_t operandCount = bil::info(op.Code).OperandCount;
            for (std::uint32_t i = 0; i < operandCount; i++)
            {
                op.Operands[i] = replacement[op.Operands[i]];
            }
            if (op.Code == Opcode::GetStateAt || op.Code == Opcode::SetStateAt)
            {
                resolveIndex(op, block);
            }
            const auto slot = static_cast<std::uint32_t>(op.Immediate);
            if (op.Code == Opcode::GetState)
            {
                if (known[slot] != Unknown)
                {
                    replacement[at] = known[slot];
                }
                else
                {
                    known[slot] = at;
                }
            }
            else if (op.Code == Opcode::SetState)
            {
                known[slot] = op.Operands[0];
            }
            else if (op.Code == Opcode::SetStateAt)
            {
                const bil::SlotArray* array = block.Layout->arrayAt(slot);
                forget(array->First, array->Length);
            }
            else if (op.Code == Opcode::Barrier)
            {
                // A hook may read or change anything it names, as may an instruction run as
                // it is.
                for (std::uint32_t named = 0; named < slotCount; named++)
                {
                    if (bil::namesSlot(op, named))
                    {
                        known[named] = Unknown;
                    }
                }
            }
            else if (op.Code == Opcode::Call || op.Code == Opcode::CallIndirect)
            {
                // A call's return comes back to another block.
                forget(0, slotCount);
            }
        }
    }
}

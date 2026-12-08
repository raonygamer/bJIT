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

        // The ops where every slot is seen at its home: side exits, faults raised and the
        // ways out of the block. A barrier sees those it names.
        bool seesAllState(Opcode code)
        {
            return code == Opcode::ExitIf || code == Opcode::FaultIf || bil::info(code).Terminator;
        }
    }

    void eliminateDeadState(bil::Block& block)
    {
        const std::uint32_t slotCount = block.Layout->size();
        thread_local std::vector<bool> s_Read;
        std::vector<bool>& read = s_Read;
        read.assign(slotCount, true);
        for (std::uint32_t at = static_cast<std::uint32_t>(block.Ops.size()); at-- > 0;)
        {
            Op& op = block.Ops[at];
            const auto slot = static_cast<std::uint32_t>(op.Immediate);
            if (op.Code == Opcode::SetState)
            {
                if (!read[slot])
                {
                    // A constant nothing uses takes its place, for eliminateDeadOps to
                    // remove.
                    op = { .Code = Opcode::Const, .DataType = bil::Type::I1, .Operands = {}, .Immediate = 0, .Auxiliary = 0, .Source = op.Source };
                }
                read[slot] = false;
            }
            else if (op.Code == Opcode::GetState)
            {
                read[slot] = true;
            }
            else if (op.Code == Opcode::GetStateAt)
            {
                const bil::SlotArray* array = block.Layout->arrayAt(slot);
                std::fill_n(read.begin() + array->First, array->Length, true);
            }
            else if (op.Code == Opcode::Barrier)
            {
                for (std::uint32_t named = 0; named < slotCount; named++)
                {
                    read[named] = read[named] || bil::namesSlot(op, named);
                }
            }
            else if (seesAllState(op.Code))
            {
                std::fill(read.begin(), read.end(), true);
            }
        }
    }
}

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

        // The ops whose host code may leave the block, or stop the thread, partway through
        // an instruction run as it is, with every slot at its home: division's included,
        // whose divide error stops it.
        bool leaves(Opcode code)
        {
            return code == Opcode::FaultIf || code == Opcode::ExitIf || code == Opcode::DivUnsigned || code == Opcode::DivSigned || code == Opcode::RemUnsigned || code == Opcode::RemSigned || bil::info(code).Terminator;
        }

        // The slots an instruction's ops read and write, as barriers name them.
        struct Access
        {
            std::uint64_t Read = 0;
            std::uint64_t Written = 0;
        };

        // Those of the ops from first up to end: every slot both ways where they may leave.
        Access accessOf(const bil::Block& block, std::uint32_t first, std::uint32_t end)
        {
            Access access;
            const auto name = [](std::uint64_t& named, std::uint32_t slot, std::uint32_t count)
            {
                for (std::uint32_t i = slot; i < slot + count && i < 64; i++)
                {
                    named |= std::uint64_t{ 1 } << i;
                }
            };
            for (std::uint32_t at = first; at < end; at++)
            {
                const Op& op = block.Ops[at];
                const auto slot = static_cast<std::uint32_t>(op.Immediate);
                if (leaves(op.Code))
                {
                    return { .Read = bil::AllSlots, .Written = bil::AllSlots };
                }
                const bool reads = op.Code == Opcode::GetState || op.Code == Opcode::GetStateAt;
                std::uint64_t& named = reads ? access.Read : access.Written;
                if (op.Code == Opcode::GetState || op.Code == Opcode::SetState)
                {
                    name(named, slot, 1);
                }
                else if (op.Code == Opcode::GetStateAt || op.Code == Opcode::SetStateAt)
                {
                    const bil::SlotArray* array = block.Layout->arrayAt(slot);
                    name(named, array->First, array->Length);
                }
            }
            return access;
        }
    }

    void isolateInstructions(bil::Block& block, std::span<const Address> isolated, std::span<const Address> hosted, std::uint64_t values)
    {
        if (isolated.empty() && hosted.empty())
        {
            return;
        }
        const auto isHosted = [&](Address source)
        {
            return std::ranges::find(hosted, source) != hosted.end();
        };
        const auto isIsolated = [&](Address source)
        {
            return std::ranges::find(isolated, source) != isolated.end() || isHosted(source);
        };
        std::vector<bil::Op>& ops = block.Ops;
        thread_local std::vector<bil::Op> s_Ops;
        thread_local std::vector<std::uint32_t> s_Number;
        std::vector<bil::Op>& rewritten = s_Ops;
        std::vector<std::uint32_t>& number = s_Number;
        rewritten.clear();
        number.resize(ops.size());
        const auto barrier = [&](Address source, std::uint64_t named)
        {
            rewritten.push_back({ .Code = bil::Opcode::Barrier, .DataType = bil::Type::I32, .Operands = {}, .Immediate = named, .Auxiliary = 0, .Source = source });
        };
        Access access;
        for (std::uint32_t at = 0; at < ops.size(); at++)
        {
            bil::Op op = ops[at];
            const bool starts = at == 0 || ops[at - 1].Source != op.Source;
            const bool ends = at + 1 == ops.size() || ops[at + 1].Source != op.Source;
            if (starts && isIsolated(op.Source))
            {
                std::uint32_t end = at;
                while (end < ops.size() && ops[end].Source == op.Source)
                {
                    end++;
                }
                access = accessOf(block, at, end);
                if (isHosted(op.Source))
                {
                    access.Read &= ~values;
                    access.Written &= ~values;
                }
                barrier(op.Source, access.Read);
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
                // Its reads too, so that nothing forwards a value out of its ops.
                barrier(op.Source, access.Read | access.Written);
            }
        }
        ops.swap(rewritten);
    }
}

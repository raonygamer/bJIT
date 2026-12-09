#include "magnum/BlockPass.hpp"

#include <algorithm>
#include <cstdint>
#include <vector>

namespace bjit::magnum
{
    namespace
    {
        using bil::Opcode;
        using bil::Operation;

        // The operations whose host code may leave the block, or stop the thread, partway through
        // an instruction run as it is, with every slot at its home: division's included,
        // whose divide error stops it.
        bool leaves(Opcode code)
        {
            return code == Opcode::FaultIf || code == Opcode::ExitIf || code == Opcode::DivUnsigned || code == Opcode::DivSigned || code == Opcode::RemUnsigned || code == Opcode::RemSigned || bil::info(code).Terminator;
        }

        // The slots an instruction's operations read and write, as barriers name them.
        struct Access
        {
            std::uint64_t Read = 0;
            std::uint64_t Written = 0;
        };

        // Those of the operations from first up to end: every slot both ways where they may leave.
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
                const Operation& operation = block.Operations[at];
                const auto slot = static_cast<std::uint32_t>(operation.Immediate);
                if (leaves(operation.Code))
                {
                    return { .Read = bil::AllSlots, .Written = bil::AllSlots };
                }
                const bool reads = operation.Code == Opcode::GetState || operation.Code == Opcode::GetStateAt;
                std::uint64_t& named = reads ? access.Read : access.Written;
                if (operation.Code == Opcode::GetState || operation.Code == Opcode::SetState)
                {
                    name(named, slot, 1);
                }
                else if (operation.Code == Opcode::GetStateAt || operation.Code == Opcode::SetStateAt)
                {
                    const bil::SlotArray* array = block.Layout->arrayAt(slot);
                    name(named, array->First, array->Length);
                }
            }
            return access;
        }
    }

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
        std::vector<bil::Operation>& operations = block.Operations;
        thread_local std::vector<bil::Operation> s_Ops;
        thread_local std::vector<std::uint32_t> s_Number;
        std::vector<bil::Operation>& rewritten = s_Ops;
        std::vector<std::uint32_t>& number = s_Number;
        rewritten.clear();
        number.resize(operations.size());
        const auto barrier = [&](Address source, std::uint64_t named)
        {
            rewritten.push_back({ .Code = bil::Opcode::Barrier, .DataType = bil::Type::I32, .Operands = {}, .Immediate = named, .Auxiliary = 0, .Source = source });
        };
        Access access;
        for (std::uint32_t at = 0; at < operations.size(); at++)
        {
            bil::Operation operation = operations[at];
            const bool starts = at == 0 || operations[at - 1].Source != operation.Source;
            const bool ends = at + 1 == operations.size() || operations[at + 1].Source != operation.Source;
            if (starts && isIsolated(operation.Source))
            {
                std::uint32_t end = at;
                while (end < operations.size() && operations[end].Source == operation.Source)
                {
                    end++;
                }
                access = accessOf(block, at, end);
                barrier(operation.Source, access.Read);
            }
            const std::uint32_t operandCount = bil::info(operation.Code).OperandCount;
            for (std::uint32_t i = 0; i < operandCount; i++)
            {
                operation.Operands[i] = number[operation.Operands[i]];
            }
            number[at] = static_cast<std::uint32_t>(rewritten.size());
            rewritten.push_back(operation);
            if (ends && isIsolated(operation.Source) && !bil::info(operation.Code).Terminator)
            {
                // Its reads too, so that nothing forwards a value out of its operations.
                barrier(operation.Source, access.Read | access.Written);
            }
        }
        operations.swap(rewritten);
    }
}

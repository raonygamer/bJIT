#include "magnum/BlockPass.hpp"

#include "bil/ValueForm.hpp"

#include <algorithm>
#include <cstdint>
#include <vector>

namespace bjit::magnum
{
    namespace
    {
        using bil::Opcode;
        using bil::Operation;

        using Location = bil::Offset;

        // What memory at a location holds, as a value of the block: what a store put there,
        // or a load found.
        struct Known
        {
            Location Where;
            std::uint32_t Size = 0;
            bil::Type DataType = bil::Type::I32;
            std::uint32_t Value = 0;
        };

        // Whether size bytes at a and those at b may overlap: always where their bases
        // differ, which may be the same address.
        bool mayOverlap(Location a, std::uint32_t aSize, Location b, std::uint32_t bSize)
        {
            if (a.Base != b.Base)
            {
                return true;
            }
            const auto delta = static_cast<std::int32_t>(a.Constant - b.Constant);
            return delta > -static_cast<std::int32_t>(aSize) && delta < static_cast<std::int32_t>(bSize);
        }

        std::uint32_t sizeOf(bil::Type type)
        {
            return bil::bitWidth(type) / 8;
        }
    }

    void forwardMemory(bil::Block& block)
    {
        thread_local std::vector<Known> s_Known;
        thread_local std::vector<std::uint32_t> s_Replacement;
        std::vector<Known>& known = s_Known;
        std::vector<std::uint32_t>& replacement = s_Replacement;
        known.clear();
        replacement.resize(block.Operations.size());
        for (std::uint32_t at = 0; at < block.Operations.size(); at++)
        {
            Operation& operation = block.Operations[at];
            replacement[at] = at;
            const std::uint32_t operandCount = bil::operandCount(operation);
            for (std::uint32_t i = 0; i < operandCount; i++)
            {
                operation.Operands[i] = replacement[operation.Operands[i]];
            }
            switch (operation.Code)
            {
            case Opcode::Load: {
                const Location where = bil::offsetOf(block, operation.Operands[0]);
                const std::uint32_t size = sizeOf(operation.DataType);
                const auto found = std::ranges::find_if(known, [&](const Known& entry)
                {
                    return entry.Where.Base == where.Base && entry.Where.Constant == where.Constant && entry.Size == size && entry.DataType == operation.DataType;
                });
                if (found != known.end())
                {
                    replacement[at] = found->Value;
                }
                else if (size != 0 && bil::orderingOf(operation.Auxiliary) == bil::Ordering::Local)
                {
                    // Another thread may change shared memory between two loads of it.
                    known.push_back({ .Where = where, .Size = size, .DataType = operation.DataType, .Value = at });
                }
                break;
            }
            case Opcode::Store: {
                const Location where = bil::offsetOf(block, operation.Operands[0]);
                const std::uint32_t size = sizeOf(operation.DataType);
                std::erase_if(known, [&](const Known& entry)
                {
                    return mayOverlap(entry.Where, entry.Size, where, size);
                });
                if (size != 0)
                {
                    known.push_back({ .Where = where, .Size = size, .DataType = operation.DataType, .Value = operation.Operands[1] });
                }
                break;
            }
            case Opcode::AtomicRMW:
            case Opcode::CmpXchg:
            case Opcode::CopyMemory:
            case Opcode::FillMemory:
            case Opcode::Fence:
            case Opcode::Barrier:
            case Opcode::Call:
            case Opcode::CallIndirect:
                known.clear();
                break;
            default:
                break;
            }
        }
    }
}

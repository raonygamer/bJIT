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

        // An address as a value plus a constant: Absolute for a constant address.
        constexpr std::uint32_t Absolute = 0xFFFFFFFF;

        struct Location
        {
            std::uint32_t Base = Absolute;
            std::uint32_t Offset = 0;
        };

        // What memory at a location holds, as a value of the block: what a store put there,
        // or a load found.
        struct Known
        {
            Location Where;
            std::uint32_t Size = 0;
            bil::Type DataType = bil::Type::I32;
            std::uint32_t Value = 0;
        };

        Location locationOf(const bil::Block& block, std::uint32_t value)
        {
            Location location{ .Base = value, .Offset = 0 };
            for (;;)
            {
                const Op& op = block.Ops[location.Base];
                if (op.Code == Opcode::Const)
                {
                    location.Offset += static_cast<std::uint32_t>(op.Immediate);
                    location.Base = Absolute;
                    return location;
                }
                if (op.DataType != bil::Type::I32 || (op.Code != Opcode::Add && op.Code != Opcode::Sub))
                {
                    return location;
                }
                const Op& right = block.Ops[op.Operands[1]];
                const Op& left = block.Ops[op.Operands[0]];
                if (right.Code == Opcode::Const)
                {
                    const auto constant = static_cast<std::uint32_t>(right.Immediate);
                    location.Offset += op.Code == Opcode::Add ? constant : 0u - constant;
                    location.Base = op.Operands[0];
                }
                else if (left.Code == Opcode::Const && op.Code == Opcode::Add)
                {
                    location.Offset += static_cast<std::uint32_t>(left.Immediate);
                    location.Base = op.Operands[1];
                }
                else
                {
                    return location;
                }
            }
        }

        // Whether size bytes at a and those at b may overlap: always where their bases
        // differ, which may be the same address.
        bool mayOverlap(Location a, std::uint32_t aSize, Location b, std::uint32_t bSize)
        {
            if (a.Base != b.Base)
            {
                return true;
            }
            const auto delta = static_cast<std::int32_t>(a.Offset - b.Offset);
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
            switch (op.Code)
            {
            case Opcode::Load: {
                const Location where = locationOf(block, op.Operands[0]);
                const std::uint32_t size = sizeOf(op.DataType);
                const auto found = std::ranges::find_if(known, [&](const Known& entry)
                {
                    return entry.Where.Base == where.Base && entry.Where.Offset == where.Offset && entry.Size == size && entry.DataType == op.DataType;
                });
                if (found != known.end())
                {
                    replacement[at] = found->Value;
                }
                else if (size != 0 && static_cast<bil::Ordering>(op.Auxiliary) == bil::Ordering::Local)
                {
                    // Another thread may change shared memory between two loads of it.
                    known.push_back({ .Where = where, .Size = size, .DataType = op.DataType, .Value = at });
                }
                break;
            }
            case Opcode::Store: {
                const Location where = locationOf(block, op.Operands[0]);
                const std::uint32_t size = sizeOf(op.DataType);
                std::erase_if(known, [&](const Known& entry)
                {
                    return mayOverlap(entry.Where, entry.Size, where, size);
                });
                if (size != 0)
                {
                    known.push_back({ .Where = where, .Size = size, .DataType = op.DataType, .Value = op.Operands[1] });
                }
                break;
            }
            case Opcode::AtomicRMW:
            case Opcode::CmpXchg:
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

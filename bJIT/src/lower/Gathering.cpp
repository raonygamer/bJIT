#include "lower/Gathering.hpp"

#include "bil/Opcode.hpp"

namespace bjit::lower
{
    namespace
    {
        using bil::Opcode;
        using bil::Operation;

        constexpr std::uint32_t NoValue = UINT32_MAX;

        // Whether no operation after value but user reads it.
        bool readOnlyBy(const bil::Block& code, std::uint32_t value, std::uint32_t user)
        {
            for (std::uint32_t later = value + 1; later < code.Operations.size(); later++)
            {
                const Operation& operation = code.Operations[later];
                const std::uint32_t operands = bil::operandCount(operation);
                for (std::uint32_t operand = 0; later != user && operand < operands; operand++)
                {
                    if (operation.Operands[operand] == value)
                    {
                        return false;
                    }
                }
            }
            return true;
        }

        // A leaf of flag bit: the zero extension of a flag bit to the tree's type, or that
        // shifted left by a constant, each read only by what reads it next.
        struct FlagLeaf
        {
            std::uint32_t Flags = NoValue;
            std::uint32_t Bit = 0;
            std::uint32_t Shift = 0;
            std::uint32_t Extension = NoValue;
            std::uint32_t Shifted = NoValue;
        };

        FlagLeaf flagLeafOf(const bil::Block& code, std::uint32_t value, std::uint32_t user, bil::Type type)
        {
            const Operation& operation = code.Operations[value];
            if (operation.DataType != type || !readOnlyBy(code, value, user))
            {
                return {};
            }
            FlagLeaf leaf{};
            std::uint32_t extended = value;
            if (operation.Code == Opcode::ShiftLeft)
            {
                const Operation& count = code.Operations[operation.Operands[1]];
                extended = operation.Operands[0];
                if (count.Code != Opcode::Const || count.Immediate >= bil::bitWidth(type) || !readOnlyBy(code, extended, value))
                {
                    return {};
                }
                leaf.Shift = static_cast<std::uint32_t>(count.Immediate);
                leaf.Shifted = value;
            }
            const Operation& extension = code.Operations[extended];
            if (extension.Code != Opcode::ZeroExtend || extension.DataType != type)
            {
                return {};
            }
            const Operation& bit = code.Operations[extension.Operands[0]];
            if (bit.Code != Opcode::FlagBit)
            {
                return {};
            }
            leaf.Flags = bit.Operands[0];
            leaf.Bit = static_cast<std::uint32_t>(bit.Immediate);
            leaf.Extension = extended;
            return leaf;
        }
    }

    GatheredBits gatheredBitsOf(const bil::Block& code, std::uint32_t root)
    {
        const Operation& top = code.Operations[root];
        const bil::Type type = top.DataType;
        if (top.Code != Opcode::Or || !bil::isIn(type, bil::IntegerTypeMask))
        {
            return {};
        }
        const std::uint32_t width = bil::bitWidth(type);
        GatheredBits found{};
        std::uint32_t leaves = 0;
        // The values to visit, each with the operation of the tree that reads it.
        std::array<std::pair<std::uint32_t, std::uint32_t>, GatheredBits::MaxInner + 2> pending{};
        std::uint32_t pendingCount = 0;
        const auto visit = [&](std::uint32_t parent)
        {
            for (std::uint32_t side = 0; side < 2; side++)
            {
                if (pendingCount == pending.size())
                {
                    return false;
                }
                pending[pendingCount++] = { code.Operations[parent].Operands[side], parent };
            }
            return true;
        };
        const auto inner = [&](std::uint32_t value)
        {
            if (found.InnerCount == found.Inner.size())
            {
                return false;
            }
            found.Inner[found.InnerCount++] = value;
            return true;
        };
        if (!visit(root))
        {
            return {};
        }
        while (pendingCount != 0)
        {
            const auto [value, parent] = pending[--pendingCount];
            const Operation& operation = code.Operations[value];
            if (operation.Code == Opcode::Or && operation.DataType == type && readOnlyBy(code, value, parent))
            {
                if (!inner(value) || !visit(value))
                {
                    return {};
                }
                continue;
            }
            const FlagLeaf leaf = flagLeafOf(code, value, parent, type);
            const std::int32_t distance = static_cast<std::int32_t>(leaf.Shift) - static_cast<std::int32_t>(leaf.Bit);
            if (leaf.Flags != NoValue && (leaves == 0 || (leaf.Flags == found.Flags && distance == found.Distance)) && leaf.Bit + distance < width)
            {
                if (!inner(leaf.Extension) || (leaf.Shifted != NoValue && !inner(leaf.Shifted)))
                {
                    return {};
                }
                found.Flags = leaf.Flags;
                found.Distance = distance;
                found.Mask |= std::uint64_t{ 1 } << leaf.Bit;
                leaves++;
                continue;
            }
            if (found.OtherCount == found.Others.size())
            {
                return {};
            }
            found.Others[found.OtherCount++] = value;
        }
        found.Found = leaves >= 2;
        return found.Found ? found : GatheredBits{};
    }
}

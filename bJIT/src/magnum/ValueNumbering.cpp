#include "magnum/BlockPass.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <unordered_map>
#include <vector>

namespace bjit::magnum
{
    namespace
    {
        using bil::Opcode;
        using bil::Operation;

        // What an operation computes from: two operations of one key compute the same value.
        struct Key
        {
            Opcode Code = Opcode::Const;
            bil::Type DataType = bil::Type::I1;
            std::array<std::uint32_t, bil::MaxOperandCount> Operands{};
            std::uint64_t Immediate = 0;
            std::uint32_t Auxiliary = 0;

            bool operator==(const Key&) const = default;
        };

        struct KeyHash
        {
            std::size_t operator()(const Key& key) const noexcept
            {
                std::uint64_t hash = static_cast<std::uint64_t>(key.Code) * 0x9E3779B97F4A7C15ull ^ static_cast<std::uint64_t>(key.DataType);
                for (const std::uint32_t operand : key.Operands)
                {
                    hash = (hash ^ operand) * 0x100000001B3ull;
                }
                hash = (hash ^ key.Immediate) * 0x100000001B3ull;
                return static_cast<std::size_t>((hash ^ key.Auxiliary) * 0x100000001B3ull);
            }
        };

        // Operations whose value is not theirs alone to compute from their operands: guest state
        // and memory as they are where the operation is, atomic accesses, and divisions, which
        // fault where the guest's instruction does.
        constexpr Opcode ImpureTable[] = {
            Opcode::GetState,
            Opcode::GetStateAt,
            Opcode::GetStateFromTop,
            Opcode::Load,
            Opcode::AtomicRMW,
            Opcode::CmpXchg,
            Opcode::DivUnsigned,
            Opcode::DivSigned,
            Opcode::RemUnsigned,
            Opcode::RemSigned,
        };

        // Operations whose operands may swap: their key takes them in order.
        constexpr Opcode CommutativeTable[] = {
            Opcode::Add,
            Opcode::Mul,
            Opcode::MulHighUnsigned,
            Opcode::MulHighSigned,
            Opcode::And,
            Opcode::Or,
            Opcode::Xor,
            Opcode::Equal,
            Opcode::NotEqual,
        };
    }

    void numberValues(bil::Block& block)
    {
        thread_local std::unordered_map<Key, std::uint32_t, KeyHash> s_First;
        thread_local std::vector<std::uint32_t> s_Same;
        std::unordered_map<Key, std::uint32_t, KeyHash>& first = s_First;
        std::vector<std::uint32_t>& same = s_Same;
        first.clear();
        same.resize(block.Operations.size());
        for (std::uint32_t at = 0; at < block.Operations.size(); at++)
        {
            Operation& operation = block.Operations[at];
            same[at] = at;
            const bil::OpcodeInfo& info = bil::info(operation.Code);
            for (std::uint32_t i = 0; i < info.OperandCount; i++)
            {
                operation.Operands[i] = same[operation.Operands[i]];
            }
            // A barrier's operations are run apart from those around them.
            if (operation.Code == Opcode::Barrier)
            {
                first.clear();
                continue;
            }
            if (!info.HasResult || std::ranges::find(ImpureTable, operation.Code) != std::end(ImpureTable))
            {
                continue;
            }
            Key key{ .Code = operation.Code, .DataType = operation.DataType, .Immediate = operation.Immediate, .Auxiliary = operation.Auxiliary };
            std::copy_n(operation.Operands.begin(), info.OperandCount, key.Operands.begin());
            if (std::ranges::find(CommutativeTable, operation.Code) != std::end(CommutativeTable) && key.Operands[0] > key.Operands[1])
            {
                std::swap(key.Operands[0], key.Operands[1]);
            }
            const auto [found, added] = first.try_emplace(key, at);
            if (!added)
            {
                same[at] = found->second;
            }
        }
    }
}

#include "magnum/BlockPass.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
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

        // The first operation of each key since the block's start or its last barrier: by
        // open addressing, each key at its hash or the first free slot after, in a table
        // kept from block to block whose slots are of a generation, those of an older
        // one free. So that a block, or a barrier, frees them all at once.
        class FirstTable
        {
        public:
            void start(std::size_t operations)
            {
                std::size_t capacity = 16;
                while (capacity < operations * 2)
                {
                    capacity *= 2;
                }
                if (capacity > m_Slots.size())
                {
                    m_Slots.assign(capacity, Slot{});
                    m_Generation = 0;
                }
                forget();
            }

            // Frees every slot.
            void forget()
            {
                if (++m_Generation == 0)
                {
                    std::ranges::fill(m_Slots, Slot{});
                    m_Generation = 1;
                }
            }

            // The first operation of key, which is at where it is the first.
            std::uint32_t firstOf(const Key& key, std::uint32_t at)
            {
                const std::size_t mask = m_Slots.size() - 1;
                for (std::size_t index = KeyHash{}(key)&mask;; index = (index + 1) & mask)
                {
                    Slot& slot = m_Slots[index];
                    if (slot.Generation != m_Generation)
                    {
                        slot = { .Of = key, .First = at, .Generation = m_Generation };
                        return at;
                    }
                    if (slot.Of == key)
                    {
                        return slot.First;
                    }
                }
            }

        private:
            struct Slot
            {
                Key Of{};
                std::uint32_t First = 0;
                std::uint32_t Generation = 0;
            };

            std::vector<Slot> m_Slots;
            std::uint32_t m_Generation = 0;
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

        constexpr std::array<bool, bil::OpcodeCount> opcodeSet(std::span<const Opcode> opcodes) noexcept
        {
            std::array<bool, bil::OpcodeCount> set{};
            for (const Opcode code : opcodes)
            {
                set[static_cast<std::size_t>(code)] = true;
            }
            return set;
        }

        constexpr std::array<bool, bil::OpcodeCount> IsImpure = opcodeSet(ImpureTable);
        constexpr std::array<bool, bil::OpcodeCount> IsCommutative = opcodeSet(CommutativeTable);
    }

    bool numberValues(bil::Block& block)
    {
        thread_local FirstTable s_First;
        thread_local std::vector<std::uint32_t> s_Same;
        FirstTable& first = s_First;
        std::vector<std::uint32_t>& same = s_Same;
        first.start(block.Operations.size());
        same.resize(block.Operations.size());
        bool numbered = false;
        for (std::uint32_t at = 0; at < block.Operations.size(); at++)
        {
            Operation& operation = block.Operations[at];
            same[at] = at;
            for (std::uint32_t i = 0; i < bil::operandCount(operation); i++)
            {
                operation.Operands[i] = same[operation.Operands[i]];
            }
            // A barrier's operations are run apart from those around them.
            if (operation.Code == Opcode::Barrier)
            {
                first.forget();
                continue;
            }
            if (!bil::info(operation.Code).HasResult || IsImpure[static_cast<std::size_t>(operation.Code)])
            {
                continue;
            }
            Key key{ .Code = operation.Code, .DataType = operation.DataType, .Immediate = operation.Immediate, .Auxiliary = operation.Auxiliary };
            std::copy_n(operation.Operands.begin(), bil::operandCount(operation), key.Operands.begin());
            if (IsCommutative[static_cast<std::size_t>(operation.Code)] && key.Operands[0] > key.Operands[1])
            {
                std::swap(key.Operands[0], key.Operands[1]);
            }
            if (const std::uint32_t found = first.firstOf(key, at); found != at)
            {
                same[at] = found;
                numbered = true;
            }
        }
        return numbered;
    }
}

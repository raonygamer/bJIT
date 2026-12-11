#include "magnum/BlockPass.hpp"

#include "bil/Builder.hpp"

#include <algorithm>
#include <cstdint>
#include <utility>
#include <vector>

namespace bjit::magnum
{
    namespace
    {
        using bil::Opcode;
        using bil::Operation;
        using bil::Type;
        using bil::Value;

        bool isFromTop(Opcode code)
        {
            return code == Opcode::GetStateFromTop || code == Opcode::SetStateFromTop || code == Opcode::PushState || code == Opcode::PopState || code == Opcode::HoldState;
        }

        // A stack's operations as the ones they are made of, appended to a block.
        class Expansion
        {
        public:
            Expansion(bil::Builder& out, const bil::StateLayout& layout, const bil::SlotArray& array) :
                m_Out(out),
                m_Layout(layout),
                m_Array(array)
            {
            }

            // The top's entry is the cached top's slot, where the stack has one.
            Value read(std::uint32_t position)
            {
                if (cachesTop(position))
                {
                    return m_Out.getState(m_Array.Cached);
                }
                return m_Out.getStateAt(m_Array.First, entry(top(), position));
            }

            void write(std::uint32_t position, Value value)
            {
                const Value at = entry(top(), position);
                cachesTop(position) ? m_Out.setState(m_Array.Cached, value) : m_Out.setStateAt(m_Array.First, at, value);
                hold(at, true);
            }

            // With a cached top, the old top's entry is stored to its slot first.
            void push(Value value)
            {
                const Value from = top();
                if (m_Array.Cached != bil::NoSlot)
                {
                    m_Out.setStateAt(m_Array.First, from, m_Out.getState(m_Array.Cached));
                }
                const Value at = moveTop(from, m_Array.Length - 1);
                cachesTop(0) ? m_Out.setState(m_Array.Cached, value) : m_Out.setStateAt(m_Array.First, at, value);
                hold(at, true);
            }

            // With a cached top, the new top's entry is loaded from its slot.
            void pop(std::uint32_t count)
            {
                const Value from = top();
                for (std::uint32_t i = 0; i < count; i++)
                {
                    hold(entry(from, i), false);
                }
                const Value at = moveTop(from, count);
                if (m_Array.Cached != bil::NoSlot)
                {
                    m_Out.setState(m_Array.Cached, m_Out.getStateAt(m_Array.First, at));
                }
            }

            // The count entries from the top hold a value, the others none: count bits
            // from the top's, wrapping at the length, the bits past it kept. The bits
            // twice over, shifted right by the length less the top, are them rotated
            // left by the top; no shift reaches the 64 bits.
            void holdOnly(std::uint32_t count)
            {
                const Type type = m_Layout.slot(m_Array.Held).DataType;
                const std::uint64_t entries = (std::uint64_t{ 1 } << m_Array.Length) - 1;
                const std::uint64_t all = ~std::uint64_t{ 0 } >> (64 - bitWidth(type));
                // None or every entry: the same bits wherever the top is, and with no bit
                // past the stack's to keep, a constant.
                if (count == 0 || count == m_Array.Length)
                {
                    const std::uint64_t bits = count == 0 ? 0 : entries;
                    if (entries == all)
                    {
                        m_Out.setState(m_Array.Held, m_Out.constant(type, bits));
                        return;
                    }
                    const Value kept = m_Out.binary(Opcode::And, m_Out.getState(m_Array.Held), m_Out.constant(type, all & ~entries));
                    m_Out.setState(m_Array.Held, m_Out.binary(Opcode::Or, kept, m_Out.constant(type, bits)));
                    return;
                }
                const std::uint64_t held = (std::uint64_t{ 1 } << count) - 1;
                const Value twice = m_Out.constant(Type::I64, held | (held << m_Array.Length));
                const Value rest = m_Out.binary(Opcode::Sub, m_Out.constant(Type::I32, m_Array.Length), reduce(top()));
                const Value rotated = m_Out.binary(Opcode::ShiftRight, twice, m_Out.convert(Opcode::ZeroExtend, Type::I64, rest));
                const Value bits = type == Type::I64 ? rotated : m_Out.convert(Opcode::Truncate, type, rotated);
                const Value kept = m_Out.binary(Opcode::And, m_Out.getState(m_Array.Held), m_Out.constant(type, all & ~entries));
                m_Out.setState(m_Array.Held, m_Out.binary(Opcode::Or, kept, m_Out.binary(Opcode::And, bits, m_Out.constant(type, entries))));
            }

        private:
            bool cachesTop(std::uint32_t position) const noexcept
            {
                return position == 0 && m_Array.Cached != bil::NoSlot;
            }

            Value top()
            {
                return m_Out.getState(m_Array.Top);
            }

            // The index of the entry position entries from top, which getstateat and
            // setstateat take modulo the length.
            Value entry(Value top, std::uint32_t position)
            {
                return position == 0 ? top : m_Out.binary(Opcode::Add, top, m_Out.constant(Type::I32, position));
            }

            Value reduce(Value index)
            {
                return m_Out.binary(Opcode::And, index, m_Out.constant(Type::I32, m_Array.Length - 1));
            }

            // The top by entries further, modulo the length: by the length less one, one
            // entry down.
            Value moveTop(Value top, std::uint32_t by)
            {
                const Value moved = reduce(m_Out.binary(Opcode::Add, top, m_Out.constant(Type::I32, by)));
                m_Out.setState(m_Array.Top, moved);
                return moved;
            }

            // The entry at index holds a value, or none.
            void hold(Value index, bool held)
            {
                const Type type = m_Layout.slot(m_Array.Held).DataType;
                const Value bits = m_Out.getState(m_Array.Held);
                const Value number = reduce(index);
                const Value count = type == Type::I32 ? number : m_Out.convert(Opcode::Truncate, type, number);
                const Value bit = m_Out.binary(Opcode::ShiftLeft, m_Out.constant(type, 1), count);
                m_Out.setState(m_Array.Held, held ? m_Out.binary(Opcode::Or, bits, bit) : m_Out.binary(Opcode::And, bits, m_Out.unary(Opcode::Not, bit)));
            }

            bil::Builder& m_Out;
            const bil::StateLayout& m_Layout;
            const bil::SlotArray& m_Array;
        };
    }

    bool hasStackOperations(const bil::Block& block)
    {
        return std::ranges::any_of(block.Operations, &isFromTop, &Operation::Code);
    }

    void expandStackOperations(bil::Block& block)
    {
        if (!hasStackOperations(block))
        {
            return;
        }
        bil::Block expanded{ .Layout = block.Layout, .Start = block.Start, .Operations = {} };
        expanded.Operations.reserve(block.Operations.size() * 2);
        bil::Builder out(expanded);
        // Where each operation's value is in the expanded block.
        std::vector<std::uint32_t> number(block.Operations.size(), 0);
        for (std::uint32_t at = 0; at < block.Operations.size(); at++)
        {
            Operation operation = block.Operations[at];
            const std::uint32_t operandCount = bil::operandCount(operation);
            for (std::uint32_t i = 0; i < operandCount; i++)
            {
                operation.Operands[i] = number[operation.Operands[i]];
            }
            if (!isFromTop(operation.Code))
            {
                number[at] = static_cast<std::uint32_t>(expanded.Operations.size());
                expanded.Operations.push_back(operation);
                continue;
            }
            out.setSource(operation.Source);
            Expansion stack(out, *block.Layout, *block.Layout->arrayAt(static_cast<std::uint32_t>(operation.Immediate)));
            const Value value{ operation.Operands[0] };
            switch (operation.Code)
            {
            case Opcode::GetStateFromTop:
                number[at] = stack.read(operation.Auxiliary).Index;
                break;
            case Opcode::SetStateFromTop:
                stack.write(operation.Auxiliary, value);
                break;
            case Opcode::PushState:
                stack.push(value);
                break;
            case Opcode::HoldState:
                stack.holdOnly(operation.Auxiliary);
                break;
            default:
                stack.pop(operation.Auxiliary);
                break;
            }
        }
        block.Operations = std::move(expanded.Operations);
    }
}

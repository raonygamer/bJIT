#include "lower/amd64/StackCover.hpp"

#include "lower/Boundary.hpp"
#include "lower/amd64/Host.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <optional>
#include <vector>

namespace bjit::lower::amd64
{
    namespace
    {
        constexpr std::string_view NoStack = "the layout has no stack the host keeps";
        constexpr std::string_view NoIdiom = "no instruction does it in place";
        constexpr std::string_view NotTaken = "read where no instruction takes it in place";

        // Finds the role of each of one block's operations.
        class StackCovering
        {
        public:
            StackCovering(const bil::Block& code, std::span<const Marker> markers, const bil::SlotArray& stack) :
                m_Code(code),
                m_Markers(markers),
                m_Stack(stack),
                m_Uses(code.Operations.size(), 0),
                m_Taken(code.Operations.size(), 0)
            {
            }

            std::expected<StackCover, StackRefusal> run();

        private:
            const bil::Operation& at(std::uint32_t index) const
            {
                return m_Code.Operations[index];
            }

            // Whether the operation's value is one of the stack's registers', or it
            // computes with such a value.
            bool isValued(const bil::Operation& operation) const
            {
                const bil::OpcodeInfo& shape = bil::info(operation.Code);
                if (classOf(operation.DataType) == RegisterClass::Float)
                {
                    return true;
                }
                for (std::uint32_t i = 0; i < shape.OperandCount; i++)
                {
                    if (classOf(at(operation.Operands[i]).DataType) == RegisterClass::Float)
                    {
                        return true;
                    }
                }
                return false;
            }

            // Whether the operation may write the stack: one that names it and writes
            // guest state, and whatever else writes guest state but by a slot's or an
            // array's own operations, which then are another's.
            bool writesStack(const bil::Operation& operation) const
            {
                if (!bil::has(bil::effects(operation.Code), bil::Effect::WritesState))
                {
                    return false;
                }
                constexpr std::array Named = { bil::Opcode::SetState, bil::Opcode::SetStateAt, bil::Opcode::SetStateFromTop, bil::Opcode::PushState, bil::Opcode::PopState };
                return namesStack(operation, m_Stack) || std::ranges::find(Named, operation.Code) == Named.end();
            }

            // Whether the stack is where the operation at root runs as it was where the
            // one at read did: nothing between the two writes it, and no instruction a
            // hook or a watch may see starts after the read's, up to the root's own.
            bool isUnchanged(std::uint32_t read, std::uint32_t root) const
            {
                for (std::uint32_t between = read + 1; between < root; between++)
                {
                    if (writesStack(at(between)))
                    {
                        return false;
                    }
                }
                for (const Marker& marker : m_Markers)
                {
                    if ((marker.Hooked || marker.Watched) && marker.At > at(read).Source && marker.At <= at(root).Source)
                    {
                        return false;
                    }
                }
                return true;
            }

            // The entry, numbered from the top, that value is a read of, where it is
            // still that entry's value at root.
            std::optional<std::uint32_t> entryAt(std::uint32_t value, std::uint32_t root) const
            {
                const bil::Operation& operation = at(value);
                if (operation.Code != bil::Opcode::GetStateFromTop || !namesStack(operation, m_Stack) || value >= root || !isUnchanged(value, root))
                {
                    return std::nullopt;
                }
                return operation.Auxiliary;
            }

            // The root at index reads value in place: one of value's uses.
            void take(std::uint32_t value)
            {
                m_Taken[value]++;
            }

            std::optional<StackIdiom> drop(std::uint32_t index)
            {
                return namesStack(at(index), m_Stack) ? std::optional(StackIdiom::Drop) : std::nullopt;
            }

            bool isFloat(std::uint32_t value) const
            {
                return at(value).DataType == bil::Type::F80;
            }

            // What the x87 makes an f80 of from memory, by the type of the operation's
            // operand 0.
            bool widens(const bil::Operation& operation) const
            {
                constexpr bil::TypeMask Narrower = bil::maskOf(bil::Type::F32) | bil::maskOf(bil::Type::F64);
                return operation.Code == bil::Opcode::FConvert && operation.DataType == bil::Type::F80 && bil::isIn(at(operation.Operands[0]).DataType, Narrower);
            }

            bool converts(const bil::Operation& operation) const
            {
                constexpr bil::TypeMask Integer = bil::maskOf(bil::Type::I16) | bil::maskOf(bil::Type::I32) | bil::maskOf(bil::Type::I64);
                return operation.Code == bil::Opcode::IntToFloat && operation.DataType == bil::Type::F80 && bil::isIn(at(operation.Operands[0]).DataType, Integer);
            }

            static bool isConstant(const bil::Operation& operation)
            {
                return operation.Code == bil::Opcode::Const && operation.DataType == bil::Type::F80;
            }

            // Whether the operation's value is nowhere of its own: an entry where it
            // is, or one a push makes of what it reads, each taken by the roots that
            // read it.
            bool isTaken(const bil::Operation& operation) const
            {
                const bool entry = operation.Code == bil::Opcode::GetStateFromTop && namesStack(operation, m_Stack);
                return entry || widens(operation) || converts(operation) || isConstant(operation);
            }

            // The push that makes an entry of the value, by what the value is.
            std::optional<StackIdiom> pushOf(std::uint32_t value, std::uint32_t root) const
            {
                const bil::Operation& pushed = at(value);
                if (entryAt(value, root))
                {
                    return StackIdiom::PushEntry;
                }
                if (widens(pushed))
                {
                    return StackIdiom::PushWidened;
                }
                if (converts(pushed))
                {
                    return StackIdiom::PushConverted;
                }
                return isConstant(pushed) ? std::optional(StackIdiom::PushConstant) : std::nullopt;
            }

            std::optional<StackIdiom> push(std::uint32_t index)
            {
                const std::uint32_t value = at(index).Operands[0];
                const std::optional<StackIdiom> idiom = namesStack(at(index), m_Stack) ? pushOf(value, index) : std::nullopt;
                if (idiom)
                {
                    take(value);
                }
                return idiom;
            }

            // An f80 made an f32 or an f64: the top's, read in place.
            std::optional<StackIdiom> narrow(std::uint32_t index)
            {
                const std::uint32_t value = at(index).Operands[0];
                if (at(index).DataType == bil::Type::F80 || !isFloat(value) || entryAt(value, index) != 0u)
                {
                    return std::nullopt;
                }
                take(value);
                return StackIdiom::NarrowTop;
            }

            std::optional<StackIdiom> store(std::uint32_t index)
            {
                const std::uint32_t value = at(index).Operands[0];
                if (!namesStack(at(index), m_Stack) || entryAt(value, index) != 0u)
                {
                    return std::nullopt;
                }
                take(value);
                return StackIdiom::StoreTop;
            }

            using Root = std::optional<StackIdiom> (StackCovering::*)(std::uint32_t index);

            // The idiom an operation that names the stack or computes with its values
            // may be the root of, by its opcode: none for every other.
            static constexpr std::array<Root, bil::OpcodeCount> makeRootTable() noexcept
            {
                std::array<Root, bil::OpcodeCount> table{};
                table[static_cast<std::size_t>(bil::Opcode::PopState)] = &StackCovering::drop;
                table[static_cast<std::size_t>(bil::Opcode::PushState)] = &StackCovering::push;
                table[static_cast<std::size_t>(bil::Opcode::SetStateFromTop)] = &StackCovering::store;
                table[static_cast<std::size_t>(bil::Opcode::FConvert)] = &StackCovering::narrow;
                return table;
            }

            const bil::Block& m_Code;
            std::span<const Marker> m_Markers;
            const bil::SlotArray& m_Stack;
            // How many operands of the block's operations each value is, and how many
            // of those an idiom's root reads in place.
            std::vector<std::uint32_t> m_Uses;
            std::vector<std::uint32_t> m_Taken;
        };

        std::expected<StackCover, StackRefusal> StackCovering::run()
        {
            static constexpr std::array<Root, bil::OpcodeCount> RootTable = makeRootTable();
            const auto count = static_cast<std::uint32_t>(m_Code.Operations.size());
            for (const bil::Operation& operation : m_Code.Operations)
            {
                for (std::uint32_t i = 0; i < bil::info(operation.Code).OperandCount; i++)
                {
                    m_Uses[operation.Operands[i]]++;
                }
            }
            StackCover cover{ .Of = std::vector<StackRole>(count, NoStackRole) };
            for (std::uint32_t index = 0; index < count; index++)
            {
                const bil::Operation& operation = at(index);
                const bool named = namesStack(operation, m_Stack);
                if (!named && !isValued(operation))
                {
                    continue;
                }
                // A read of an entry is where it is until the roots that read it run,
                // and what a push makes an entry of is made by the push.
                if (isTaken(operation))
                {
                    cover.Of[index] = TakenOnStack;
                    continue;
                }
                const Root root = RootTable[static_cast<std::size_t>(operation.Code)];
                const std::optional<StackIdiom> idiom = root != nullptr ? (this->*root)(index) : std::nullopt;
                if (!idiom)
                {
                    return std::unexpected(StackRefusal{ .Operation = index, .Reason = NoIdiom });
                }
                cover.Of[index] = roleOf(*idiom);
            }
            for (std::uint32_t index = 0; index < count; index++)
            {
                if (cover.Of[index] == TakenOnStack && m_Taken[index] != m_Uses[index])
                {
                    return std::unexpected(StackRefusal{ .Operation = index, .Reason = NotTaken });
                }
            }
            return cover;
        }
    }

    std::expected<StackCover, StackRefusal> coverStack(const bil::Block& code, std::span<const Marker> markers)
    {
        const bil::SlotArray* const stack = stackOf(code, host());
        if (stack == nullptr)
        {
            return std::unexpected(StackRefusal{ .Operation = NoOperation, .Reason = NoStack });
        }
        return StackCovering(code, markers, *stack).run();
    }
}

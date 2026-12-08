#include "lift/i386/StringIdiom.hpp"

#include "bil/FlagIdiom.hpp"
#include "lift/i386/TitleLayout.hpp"

#include <array>
#include <vector>

namespace bjit::lift
{
    using bil::Op;
    using bil::Opcode;
    using bil::Type;

    namespace
    {
        constexpr std::uint32_t Nothing = ~std::uint32_t{ 0 };

        // What each operation's shape holds, beyond the steps that the registers it
        // advances take: its store, the element it loads from ESI and from EDI, AL, AX or
        // EAX written, and the flags of the comparison.
        struct Shape
        {
            bool Stores = false;
            bool LoadsSource = false;
            bool LoadsDestination = false;
            bool AdvancesSource = false;
            bool AdvancesDestination = false;
            bool WritesAccumulator = false;
            bool Compares = false;
        };

        constexpr std::array<Shape, 5> ShapeTable = { {
            { .Stores = true, .LoadsSource = true, .AdvancesSource = true, .AdvancesDestination = true },
            { .Stores = true, .AdvancesDestination = true },
            { .LoadsSource = true, .AdvancesSource = true, .WritesAccumulator = true },
            { .LoadsSource = true, .LoadsDestination = true, .AdvancesSource = true, .AdvancesDestination = true, .Compares = true },
            { .LoadsDestination = true, .AdvancesDestination = true, .Compares = true },
        } };

        constexpr std::array<std::uint32_t, 6> ComparedFlag = { slots::CF, slots::PF, slots::AF, slots::ZF, slots::SF, slots::OF };

        class Matcher
        {
        public:
            Matcher(const bil::Block& block, Address next) noexcept :
                m_Block(block),
                m_Next(next)
            {
            }

            std::optional<StringMatch> match()
            {
                if (m_Block.Ops.empty() || !collect())
                {
                    return std::nullopt;
                }
                StringMatch found;
                if (!classify(found))
                {
                    return std::nullopt;
                }
                const Shape& shape = ShapeTable[static_cast<std::size_t>(found.Operation)];
                m_Size = found.Size;
                const std::size_t setCount = std::size_t{ shape.AdvancesSource } + shape.AdvancesDestination + shape.WritesAccumulator + (shape.Compares ? ComparedFlag.size() : 0) + (found.Repeat != StringRepeat::None);
                if (m_Set.size() != setCount || m_Stored.size() != std::size_t{ shape.Stores })
                {
                    return std::nullopt;
                }
                if ((shape.AdvancesSource && !advances(slots::ESI)) || (shape.AdvancesDestination && !advances(slots::EDI)))
                {
                    return std::nullopt;
                }
                if (shape.Stores && !stores(shape.LoadsSource))
                {
                    return std::nullopt;
                }
                if (shape.WritesAccumulator && !loadsAccumulator())
                {
                    return std::nullopt;
                }
                if (shape.Compares && !compares(shape.LoadsSource))
                {
                    return std::nullopt;
                }
                if (!ends(found.Repeat))
                {
                    return std::nullopt;
                }
                return found;
            }

        private:
            // The side effects: stores, and the slots set, in order, before the terminator,
            // after a repeated instruction's skip.
            bool collect()
            {
                const std::uint32_t last = static_cast<std::uint32_t>(m_Block.Ops.size() - 1);
                for (std::uint32_t i = 0; i < last; i++)
                {
                    const Op& op = m_Block.Ops[i];
                    switch (op.Code)
                    {
                    case Opcode::SetState:
                        if (setAt(static_cast<std::uint32_t>(op.Immediate)) != Nothing)
                        {
                            return false;
                        }
                        m_Set.push_back({ .Slot = static_cast<std::uint32_t>(op.Immediate), .Value = op.Operands[0], .At = i });
                        m_FirstSet = m_FirstSet == Nothing ? i : m_FirstSet;
                        break;
                    case Opcode::Store:
                        // Stored before any register moves on, so that a store that faults
                        // leaves them as they were.
                        if (m_FirstSet != Nothing)
                        {
                            return false;
                        }
                        m_Stored.push_back(i);
                        break;
                    case Opcode::ExitIf:
                        if (m_Skip != Nothing || !m_Stored.empty() || m_FirstSet != Nothing)
                        {
                            return false;
                        }
                        m_Skip = i;
                        break;
                    default:
                        // Values only: nothing else with an effect of its own.
                        if (!bil::OpcodeTable[static_cast<std::size_t>(op.Code)].HasResult || op.Code == Opcode::AtomicRMW || op.Code == Opcode::CmpXchg)
                        {
                            return false;
                        }
                        break;
                    }
                }
                return true;
            }

            bool classify(StringMatch& found)
            {
                const bool repeated = m_Skip != Nothing;
                if (repeated)
                {
                    const Op& skip = m_Block.Ops[m_Skip];
                    const Op& zero = m_Block.Ops[skip.Operands[0]];
                    if (skip.Immediate != m_Next || zero.Code != Opcode::Equal || !original(zero.Operands[0], slots::ECX) || !bil::isConstant(m_Block, zero.Operands[1], 0))
                    {
                        return false;
                    }
                }
                Type element = Type::I1;
                if (!m_Stored.empty())
                {
                    const Op& store = m_Block.Ops[m_Stored.front()];
                    element = store.DataType;
                    found.Operation = m_Block.Ops[store.Operands[1]].Code == Opcode::Load ? StringOperation::Move : StringOperation::Store;
                }
                else if (const std::uint32_t accumulator = setOf(slots::EAX); accumulator != Nothing)
                {
                    found.Operation = StringOperation::Load;
                    const Op& written = m_Block.Ops[accumulator];
                    element = written.Code == Opcode::Insert ? m_Block.typeOf({ written.Operands[1] }) : written.DataType;
                }
                else if (const std::uint32_t zero = setOf(slots::ZF); zero != Nothing)
                {
                    const bil::FlagMatch result = bil::matchFlag(m_Block, zero);
                    if (result.Idiom != bil::FlagIdiom::Zero || m_Block.Ops[result.Root].Code != Opcode::Sub)
                    {
                        return false;
                    }
                    const Op& difference = m_Block.Ops[result.Root];
                    element = difference.DataType;
                    found.Operation = m_Block.Ops[difference.Operands[0]].Code == Opcode::Load ? StringOperation::Compare : StringOperation::Scan;
                }
                else
                {
                    return false;
                }
                if (element != Type::I8 && element != Type::I16 && element != Type::I32)
                {
                    return false;
                }
                found.Size = bil::bitWidth(element) / 8;
                found.Repeat = StringRepeat::None;
                if (repeated)
                {
                    found.Repeat = StringRepeat::Always;
                    const Op& terminator = m_Block.Ops.back();
                    if (terminator.Code == Opcode::Branch && m_Block.Ops[terminator.Operands[0]].Code == Opcode::And)
                    {
                        const Op& again = m_Block.Ops[terminator.Operands[0]];
                        found.Repeat = m_Block.Ops[again.Operands[1]].Code == Opcode::Not ? StringRepeat::WhileNotEqual : StringRepeat::WhileEqual;
                    }
                }
                return true;
            }

            // The value slot is set to, and the op that sets it.
            std::uint32_t setOf(std::uint32_t slot) const noexcept
            {
                for (const Set& set : m_Set)
                {
                    if (set.Slot == slot)
                    {
                        return set.Value;
                    }
                }
                return Nothing;
            }

            std::uint32_t setAt(std::uint32_t slot) const noexcept
            {
                for (const Set& set : m_Set)
                {
                    if (set.Slot == slot)
                    {
                        return set.At;
                    }
                }
                return Nothing;
            }

            // Whether value is slot as the instruction found it.
            bool original(std::uint32_t value, std::uint32_t slot) const noexcept
            {
                const Op& op = m_Block.Ops[value];
                return op.Code == Opcode::GetState && op.Immediate == slot && value < setAt(slot);
            }

            bool constant(std::uint32_t value, std::uint32_t low) const noexcept
            {
                const Op& op = m_Block.Ops[value];
                return op.Code == Opcode::Const && op.DataType == Type::I32 && static_cast<std::uint32_t>(op.Immediate) == low;
            }

            // The element's address: ESI's, or EDI's.
            bool source(std::uint32_t value) const noexcept
            {
                const Op& op = m_Block.Ops[value];
                if (op.Code == Opcode::Add)
                {
                    return original(op.Operands[0], slots::ESI) && constant(op.Operands[1], 0);
                }
                return original(value, slots::ESI);
            }

            bool element(std::uint32_t value, bool fromSource) const noexcept
            {
                const Op& op = m_Block.Ops[value];
                return op.Code == Opcode::Load && bil::bitWidth(op.DataType) == m_Size * 8 && (fromSource ? source(op.Operands[0]) : original(op.Operands[0], slots::EDI));
            }

            // AL, AX or EAX.
            bool accumulator(std::uint32_t value) const noexcept
            {
                if (m_Size == 4)
                {
                    return original(value, slots::EAX);
                }
                const Op& op = m_Block.Ops[value];
                return op.Code == Opcode::Extract && op.Immediate == 0 && op.Auxiliary == m_Size * 8 && original(op.Operands[0], slots::EAX);
            }

            // slot + select(DF, -size, size).
            bool advances(std::uint32_t slot) const noexcept
            {
                const std::uint32_t value = setOf(slot);
                if (value == Nothing)
                {
                    return false;
                }
                const Op& sum = m_Block.Ops[value];
                if (sum.Code != Opcode::Add || !original(sum.Operands[0], slot))
                {
                    return false;
                }
                const Op& step = m_Block.Ops[sum.Operands[1]];
                return step.Code == Opcode::Select && original(step.Operands[0], slots::DF) && constant(step.Operands[1], static_cast<std::uint32_t>(-static_cast<std::int32_t>(m_Size))) && constant(step.Operands[2], m_Size);
            }

            bool stores(bool moves) const noexcept
            {
                const Op& store = m_Block.Ops[m_Stored.front()];
                if (!original(store.Operands[0], slots::EDI))
                {
                    return false;
                }
                return moves ? element(store.Operands[1], true) : accumulator(store.Operands[1]);
            }

            bool loadsAccumulator() const noexcept
            {
                const Op& written = m_Block.Ops[setOf(slots::EAX)];
                if (m_Size == 4)
                {
                    return element(setOf(slots::EAX), true);
                }
                return written.Code == Opcode::Insert && written.Immediate == 0 && written.Auxiliary == m_Size * 8 && original(written.Operands[0], slots::EAX) && element(written.Operands[1], true);
            }

            // The flags of left - right, as Lifter::string's compare sets them.
            bool compares(bool fromSource) const noexcept
            {
                const bil::FlagMatch zero = bil::matchFlag(m_Block, setOf(slots::ZF));
                const Op& difference = m_Block.Ops[zero.Root];
                const std::uint32_t left = difference.Operands[0];
                const std::uint32_t right = difference.Operands[1];
                if ((fromSource ? !element(left, true) : !accumulator(left)) || !element(right, false))
                {
                    return false;
                }
                const bil::FlagMatch carry = bil::matchFlag(m_Block, setOf(slots::CF));
                const bil::FlagMatch overflow = bil::matchFlag(m_Block, setOf(slots::OF));
                const bil::FlagMatch adjust = bil::matchFlag(m_Block, setOf(slots::AF));
                const bil::FlagMatch sign = bil::matchFlag(m_Block, setOf(slots::SF));
                const bil::FlagMatch parity = bil::matchFlag(m_Block, setOf(slots::PF));
                const auto ofDifference = [&](const bil::FlagMatch& flag, bil::FlagIdiom idiom, Opcode code)
                {
                    return flag.Idiom == idiom && flag.Code == code && flag.Left == left && flag.Right == right && bil::isConstant(m_Block, flag.Carry, 0);
                };
                return ofDifference(carry, bil::FlagIdiom::Carry, Opcode::SubBorrow) && ofDifference(overflow, bil::FlagIdiom::Overflow, Opcode::SubOverflow) &&
                       adjust.Idiom == bil::FlagIdiom::Adjust && adjust.Left == left && adjust.Right == right && adjust.Root == zero.Root &&
                       sign.Idiom == bil::FlagIdiom::Bit && sign.Root == zero.Root && sign.Index == m_Size * 8 - 1 &&
                       parity.Idiom == bil::FlagIdiom::Parity && parity.Root == zero.Root;
            }

            // A jump to next, or for a repeated one: ECX - 1 into ECX, and a branch back to
            // itself while it is not zero and, for REPE and REPNE, while ZF says to repeat.
            bool ends(StringRepeat repeat) const noexcept
            {
                const Op& terminator = m_Block.Ops.back();
                if (repeat == StringRepeat::None)
                {
                    return terminator.Code == Opcode::Jump && terminator.Immediate == m_Next;
                }
                const std::uint32_t remaining = setOf(slots::ECX);
                if (remaining == Nothing || terminator.Code != Opcode::Branch || terminator.Immediate != m_Block.Start || terminator.Auxiliary != m_Next)
                {
                    return false;
                }
                const Op& decrement = m_Block.Ops[remaining];
                if (decrement.Code != Opcode::Sub || !original(decrement.Operands[0], slots::ECX) || !constant(decrement.Operands[1], 1))
                {
                    return false;
                }
                std::uint32_t condition = terminator.Operands[0];
                if (repeat != StringRepeat::Always)
                {
                    const Op& both = m_Block.Ops[condition];
                    std::uint32_t zero = both.Operands[1];
                    if (repeat == StringRepeat::WhileNotEqual)
                    {
                        zero = m_Block.Ops[zero].Operands[0];
                    }
                    const Op& read = m_Block.Ops[zero];
                    // ZF as the comparison left it.
                    if (read.Code != Opcode::GetState || read.Immediate != slots::ZF || zero < setAt(slots::ZF) || setAt(slots::ZF) == Nothing)
                    {
                        return false;
                    }
                    condition = both.Operands[0];
                }
                const Op& again = m_Block.Ops[condition];
                return again.Code == Opcode::NotEqual && again.Operands[0] == remaining && bil::isConstant(m_Block, again.Operands[1], 0);
            }

            const bil::Block& m_Block;
            Address m_Next;

            struct Set
            {
                std::uint32_t Slot = 0;
                std::uint32_t Value = 0;
                std::uint32_t At = 0;
            };

            std::vector<Set> m_Set;
            std::vector<std::uint32_t> m_Stored;
            std::uint32_t m_Skip = Nothing;
            std::uint32_t m_FirstSet = Nothing;
            std::uint32_t m_Size = 0;
        };
    }

    std::optional<StringMatch> matchString(const bil::Block& block, Address next)
    {
        return Matcher(block, next).match();
    }
}

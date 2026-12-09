#include "lift/i386/StringIdiom.hpp"

#include "bil/FlagIdiom.hpp"
#include "bil/ValueForm.hpp"
#include "lift/i386/GuestLayout.hpp"

#include <algorithm>
#include <array>
#include <vector>

namespace bjit::lift
{
    using bil::Opcode;
    using bil::Operation;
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
            Matcher(const bil::Block& block, std::uint32_t first, std::uint32_t end, Address next, const EntryTest* entry) noexcept :
                m_Block(block),
                m_First(first),
                m_End(end),
                m_Next(next),
                m_Entry(entry)
            {
            }

            std::optional<StringMatch> match()
            {
                if (m_First >= m_End || !collect())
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
                // What it may set: writes nothing reads after may be gone.
                for (const Set& set : m_Set)
                {
                    const bool compared = shape.Compares && std::ranges::find(ComparedFlag, set.Slot) != ComparedFlag.end();
                    const bool allowed = (shape.AdvancesSource && set.Slot == slots::ESI) || (shape.AdvancesDestination && set.Slot == slots::EDI) || (shape.WritesAccumulator && set.Slot == slots::EAX) || (found.Repeat != StringRepeat::None && set.Slot == slots::ECX) || compared;
                    if (!allowed)
                    {
                        return std::nullopt;
                    }
                }
                if (m_Stored.size() != std::size_t{ shape.Stores })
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
                m_Last = m_End;
                if (bil::info(m_Block.Operations[m_End - 1].Code).Terminator)
                {
                    m_Last = m_End - 1;
                }
                for (std::uint32_t i = m_First; i < m_Last; i++)
                {
                    const Operation& operation = m_Block.Operations[i];
                    switch (operation.Code)
                    {
                    case Opcode::Barrier:
                        break;
                    case Opcode::SetState:
                        if (setAt(static_cast<std::uint32_t>(operation.Immediate)) != Nothing)
                        {
                            return false;
                        }
                        m_Set.push_back({ .Slot = static_cast<std::uint32_t>(operation.Immediate), .Value = operation.Operands[0], .At = i });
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
                        if (!bil::OpcodeTable[static_cast<std::size_t>(operation.Code)].HasResult || operation.Code == Opcode::AtomicRMW || operation.Code == Opcode::CmpXchg)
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
                    const Operation& skip = m_Block.Operations[m_Skip];
                    const Operation& zero = m_Block.Operations[skip.Operands[0]];
                    if (skip.Immediate != m_Next || zero.Code != Opcode::Equal || !original(zero.Operands[0], slots::ECX) || !bil::isConstant(m_Block, zero.Operands[1], 0))
                    {
                        return false;
                    }
                }
                Type element = Type::I1;
                if (!m_Stored.empty())
                {
                    const Operation& store = m_Block.Operations[m_Stored.front()];
                    element = store.DataType;
                    found.Operation = m_Block.Operations[store.Operands[1]].Code == Opcode::Load ? StringOperation::Move : StringOperation::Store;
                }
                else if (const std::uint32_t accumulator = setOf(slots::EAX); accumulator != Nothing)
                {
                    found.Operation = StringOperation::Load;
                    const Operation& written = m_Block.Operations[accumulator];
                    element = written.Code == Opcode::Insert ? m_Block.typeOf({ written.Operands[1] }) : written.DataType;
                }
                else if (const std::uint32_t zero = setOf(slots::ZF); zero != Nothing)
                {
                    const bil::FlagMatch result = bil::matchFlag(m_Block, zero);
                    if (result.Idiom != bil::FlagIdiom::Zero || m_Block.Operations[result.Root].Code != Opcode::Sub)
                    {
                        return false;
                    }
                    const Operation& difference = m_Block.Operations[result.Root];
                    element = difference.DataType;
                    // CMPS loads both of its elements; a load before it is AL, AX or EAX forwarded.
                    const bool loadsBoth = difference.Operands[0] >= m_First && m_Block.Operations[difference.Operands[0]].Code == Opcode::Load;
                    found.Operation = loadsBoth ? StringOperation::Compare : StringOperation::Scan;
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
                    if (m_Last == m_End)
                    {
                        return false;
                    }
                    found.Repeat = StringRepeat::Always;
                    const Operation& terminator = m_Block.Operations[m_Last];
                    if (terminator.Code == Opcode::Branch && m_Block.Operations[terminator.Operands[0]].Code == Opcode::And)
                    {
                        const Operation& again = m_Block.Operations[terminator.Operands[0]];
                        found.Repeat = m_Block.Operations[again.Operands[1]].Code == Opcode::Not ? StringRepeat::WhileNotEqual : StringRepeat::WhileEqual;
                    }
                }
                return true;
            }

            // The value slot is set to, and the operation that sets it.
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

            // Whether value is slot as the instruction found it: read by its operations before they
            // set it, or forwarded from before them.
            bool original(std::uint32_t value, std::uint32_t slot) const
            {
                if (value < m_First)
                {
                    return m_Entry != nullptr && (*m_Entry)(value, slot);
                }
                const Operation& operation = m_Block.Operations[value];
                return operation.Code == Opcode::GetState && operation.Immediate == slot && value < setAt(slot);
            }

            // The slot's value as the instruction starts, where the block set it before.
            std::uint32_t valueAt(std::uint32_t slot) const
            {
                for (std::uint32_t i = m_First; i-- > 0;)
                {
                    const Operation& operation = m_Block.Operations[i];
                    if (operation.Code == Opcode::SetState && operation.Immediate == slot)
                    {
                        return original(operation.Operands[0], slot) ? operation.Operands[0] : Nothing;
                    }
                }
                return Nothing;
            }

            bool constant(std::uint32_t value, std::uint32_t low) const noexcept
            {
                const Operation& operation = m_Block.Operations[value];
                return operation.Code == Opcode::Const && operation.DataType == Type::I32 && static_cast<std::uint32_t>(operation.Immediate) == low;
            }

            // The element's address: ESI's, or EDI's.
            bool source(std::uint32_t value) const
            {
                const Operation& operation = m_Block.Operations[value];
                if (operation.Code == Opcode::Add && value >= m_First && original(operation.Operands[0], slots::ESI) && constant(operation.Operands[1], 0))
                {
                    return true;
                }
                return original(value, slots::ESI);
            }

            bool element(std::uint32_t value, bool fromSource) const
            {
                const Operation& operation = m_Block.Operations[value];
                return value >= m_First && operation.Code == Opcode::Load && bil::bitWidth(operation.DataType) == m_Size * 8 && (fromSource ? source(operation.Operands[0]) : original(operation.Operands[0], slots::EDI));
            }

            // AL, AX or EAX.
            bool accumulator(std::uint32_t value) const
            {
                if (m_Size == 4)
                {
                    return original(value, slots::EAX);
                }
                const Operation& operation = m_Block.Operations[value];
                if (operation.Code == Opcode::Extract && operation.Immediate == 0 && operation.Auxiliary == m_Size * 8 && original(operation.Operands[0], slots::EAX))
                {
                    return true;
                }
                // Where the passes took it from what computed EAX.
                const std::uint32_t whole = valueAt(slots::EAX);
                return whole != Nothing && bil::lowBits(m_Block, whole, m_Size * 8) == value;
            }

            // slot + select(DF, -size, size), or the step where DF was known, the one way of
            // both registers. Nothing where nothing reads it after.
            bool advances(std::uint32_t slot)
            {
                const std::uint32_t value = setOf(slot);
                if (value == Nothing)
                {
                    // Gone where the passes found it dead; as lifted, it is there.
                    return m_Entry != nullptr;
                }
                const Operation& sum = m_Block.Operations[value];
                const std::uint32_t backward = static_cast<std::uint32_t>(-static_cast<std::int32_t>(m_Size));
                if (sum.Code != Opcode::Add || !original(sum.Operands[0], slot))
                {
                    // Where the passes folded it: the step is what it is past the value
                    // the register had: of one pass, where it repeats, which a lowering
                    // taking the repetition whole does not take for the register after it.
                    const std::uint32_t start = valueAt(slot);
                    if (start == Nothing)
                    {
                        return false;
                    }
                    const bil::Offset from = bil::offsetOf(m_Block, start);
                    const bil::Offset to = bil::offsetOf(m_Block, value);
                    const std::uint32_t step = to.Constant - from.Constant;
                    const Direction direction = step == m_Size ? Direction::Forward : step == backward ? Direction::Backward
                                                                                                       : Direction::Either;
                    if (from.Base != to.Base || direction == Direction::Either || (m_Direction != Direction::Either && direction != m_Direction))
                    {
                        return false;
                    }
                    m_Direction = direction;
                    return true;
                }
                const Operation& step = m_Block.Operations[sum.Operands[1]];
                Direction direction = Direction::Either;
                if (constant(sum.Operands[1], m_Size))
                {
                    direction = Direction::Forward;
                }
                else if (constant(sum.Operands[1], backward))
                {
                    direction = Direction::Backward;
                }
                else if (step.Code != Opcode::Select || !original(step.Operands[0], slots::DF) || !constant(step.Operands[1], backward) || !constant(step.Operands[2], m_Size))
                {
                    return false;
                }
                if (m_Direction != Direction::Either && direction != Direction::Either && direction != m_Direction)
                {
                    return false;
                }
                m_Direction = direction == Direction::Either ? m_Direction : direction;
                return true;
            }

            bool stores(bool moves) const
            {
                const Operation& store = m_Block.Operations[m_Stored.front()];
                if (!original(store.Operands[0], slots::EDI))
                {
                    return false;
                }
                return moves ? element(store.Operands[1], true) : accumulator(store.Operands[1]);
            }

            bool loadsAccumulator() const
            {
                const Operation& written = m_Block.Operations[setOf(slots::EAX)];
                if (m_Size == 4)
                {
                    return element(setOf(slots::EAX), true);
                }
                return written.Code == Opcode::Insert && written.Immediate == 0 && written.Auxiliary == m_Size * 8 && original(written.Operands[0], slots::EAX) && element(written.Operands[1], true);
            }

            // The flags of left - right, as Lifter::string's compare sets them, but those
            // nothing reads after.
            bool compares(bool fromSource) const
            {
                const bil::FlagMatch zero = bil::matchFlag(m_Block, setOf(slots::ZF));
                const Operation& difference = m_Block.Operations[zero.Root];
                const std::uint32_t left = difference.Operands[0];
                const std::uint32_t right = difference.Operands[1];
                if ((fromSource ? !element(left, true) : !accumulator(left)) || !element(right, false))
                {
                    return false;
                }
                const auto written = [&](std::uint32_t slot, auto&& matches)
                {
                    const std::uint32_t value = setOf(slot);
                    return value == Nothing || matches(bil::matchFlag(m_Block, value));
                };
                const auto ofDifference = [&](bil::FlagIdiom idiom, Opcode code)
                {
                    return [=, this](const bil::FlagMatch& flag)
                    {
                        return flag.Idiom == idiom && flag.Code == code && flag.Left == left && flag.Right == right && bil::isConstant(m_Block, flag.Carry, 0);
                    };
                };
                return written(slots::CF, ofDifference(bil::FlagIdiom::Carry, Opcode::SubBorrow)) && written(slots::OF, ofDifference(bil::FlagIdiom::Overflow, Opcode::SubOverflow)) &&
                       written(slots::AF, [&](const bil::FlagMatch& adjust)
                {
                    return adjust.Idiom == bil::FlagIdiom::Adjust && adjust.Left == left && adjust.Right == right && adjust.Root == zero.Root;
                }) && written(slots::SF, [&](const bil::FlagMatch& sign)
                {
                    return sign.Idiom == bil::FlagIdiom::Bit && sign.Root == zero.Root && sign.Index == m_Size * 8 - 1;
                }) && written(slots::PF, [&](const bil::FlagMatch& parity)
                {
                    return parity.Idiom == bil::FlagIdiom::Parity && parity.Root == zero.Root;
                });
            }

            // A jump to next where its operations end the block, or for a repeated one: ECX - 1,
            // into ECX where anything reads it after, and a branch back to the instruction
            // while it is not zero and, for REPE and REPNE, while ZF says to repeat.
            bool ends(StringRepeat repeat) const
            {
                if (repeat == StringRepeat::None)
                {
                    return m_Last == m_End || (m_Block.Operations[m_Last].Code == Opcode::Jump && m_Block.Operations[m_Last].Immediate == m_Next);
                }
                const Operation& terminator = m_Block.Operations[m_Last];
                if (terminator.Code != Opcode::Branch || terminator.Immediate != m_Block.Operations[m_First].Source || terminator.Auxiliary != m_Next)
                {
                    return false;
                }
                std::uint32_t condition = terminator.Operands[0];
                if (repeat != StringRepeat::Always)
                {
                    const Operation& both = m_Block.Operations[condition];
                    std::uint32_t zero = both.Operands[1];
                    if (repeat == StringRepeat::WhileNotEqual)
                    {
                        zero = m_Block.Operations[zero].Operands[0];
                    }
                    // ZF as the comparison left it, read back or forwarded.
                    const Operation& read = m_Block.Operations[zero];
                    const bool readBack = read.Code == Opcode::GetState && read.Immediate == slots::ZF && setAt(slots::ZF) != Nothing && zero > setAt(slots::ZF);
                    if (setOf(slots::ZF) == Nothing || (zero != setOf(slots::ZF) && !readBack))
                    {
                        return false;
                    }
                    condition = both.Operands[0];
                }
                const Operation& again = m_Block.Operations[condition];
                if (again.Code != Opcode::NotEqual || !bil::isConstant(m_Block, again.Operands[1], 0))
                {
                    return false;
                }
                const std::uint32_t remaining = again.Operands[0];
                const Operation& decrement = m_Block.Operations[remaining];
                const std::uint32_t kept = setOf(slots::ECX);
                return decrement.Code == Opcode::Sub && original(decrement.Operands[0], slots::ECX) && constant(decrement.Operands[1], 1) && (kept == Nothing || kept == remaining);
            }

            enum class Direction : std::uint8_t
            {
                Either,
                Forward,
                Backward
            };

            const bil::Block& m_Block;
            std::uint32_t m_First;
            std::uint32_t m_End;
            Address m_Next;
            const EntryTest* m_Entry;

            struct Set
            {
                std::uint32_t Slot = 0;
                std::uint32_t Value = 0;
                std::uint32_t At = 0;
            };

            std::vector<Set> m_Set;
            std::vector<std::uint32_t> m_Stored;
            std::uint32_t m_Last = 0;
            std::uint32_t m_Skip = Nothing;
            std::uint32_t m_FirstSet = Nothing;
            std::uint32_t m_Size = 0;
            Direction m_Direction = Direction::Either;
        };
    }

    std::optional<StringMatch> matchString(const bil::Block& block, Address next)
    {
        if (block.Operations.empty())
        {
            return std::nullopt;
        }
        return Matcher(block, 0, static_cast<std::uint32_t>(block.Operations.size()), next, nullptr).match();
    }

    std::optional<StringMatch> matchString(const bil::Block& block, std::uint32_t first, std::uint32_t end, Address next, const EntryTest& entry)
    {
        return Matcher(block, first, end, next, &entry).match();
    }
}

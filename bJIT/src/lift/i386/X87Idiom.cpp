#include "lift/i386/X87Idiom.hpp"

#include "bil/FlagIdiom.hpp"
#include "lift/i386/GuestLayout.hpp"
#include "lift/i386/X87Constant.hpp"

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

        struct ConstantPlace
        {
            X87Constant Value;
            X87Place Place;
        };

        // What each FLD constant pushes, as Lifter::x87 has it.
        constexpr std::array<ConstantPlace, 7> ConstantPlaceTable = { {
            { x87constants::Zero, X87Place::Zero },
            { x87constants::One, X87Place::One },
            { x87constants::Pi, X87Place::Pi },
            { x87constants::Log2E, X87Place::Log2E },
            { x87constants::Log2Ten, X87Place::Log2Ten },
            { x87constants::Log10Two, X87Place::Log10Two },
            { x87constants::Ln2, X87Place::Ln2 },
        } };

        struct Arithmetic
        {
            Opcode Code;
            X87Operation Operation;
        };

        constexpr std::array<Arithmetic, 4> ArithmeticTable = { {
            { Opcode::FAdd, X87Operation::Add },
            { Opcode::FSub, X87Operation::Subtract },
            { Opcode::FMul, X87Operation::Multiply },
            { Opcode::FDiv, X87Operation::Divide },
        } };

        struct Source
        {
            X87Place Place = X87Place::Stack;
            std::uint32_t Index = 0;
            std::uint32_t Address = Nothing;
        };

        class Matcher
        {
        public:
            Matcher(const bil::Block& block, Address next) noexcept :
                m_Block(block),
                m_Next(next)
            {
            }

            std::optional<X87Match> match()
            {
                const Operation& terminator = m_Block.Operations.back();
                if (terminator.Code != Opcode::Jump || terminator.Immediate != m_Next || !collect())
                {
                    return std::nullopt;
                }
                std::int32_t delta = 0;
                if (m_Top != Nothing)
                {
                    const std::optional<std::int32_t> moved = position(m_Top);
                    if (!moved || opOf(m_Top).Code != Opcode::And || *moved < -1 || *moved > 2)
                    {
                        return std::nullopt;
                    }
                    delta = *moved;
                }
                X87Match found;
                found.Pops = delta > 0 ? static_cast<std::uint32_t>(delta) : 0;
                bool matched = false;
                if (m_Control != Nothing)
                {
                    matched = loadsControl(found);
                }
                else if (!m_Stored.empty())
                {
                    matched = stores(found);
                }
                else if (m_Accumulator != Nothing)
                {
                    matched = storesStatus(found);
                }
                else if (m_Written.empty() && m_Top == Nothing && noConditions() && m_Tagged.size() == 1)
                {
                    matched = frees(found);
                }
                else if (m_Written.empty() && noConditions())
                {
                    found.Operation = delta < 0 ? X87Operation::DecrementTop : X87Operation::IncrementTop;
                    found.Pops = 0;
                    matched = delta == 1 || delta == -1;
                }
                else if (m_Written.empty())
                {
                    matched = compares(found);
                }
                else if (delta == -1)
                {
                    matched = loads(found);
                }
                else
                {
                    matched = writes(found);
                }
                if (!matched || !allowed(found, delta) || !tagsAsNative(found))
                {
                    return std::nullopt;
                }
                return found;
            }

        private:
            const Operation& opOf(std::uint32_t value) const
            {
                return m_Block.Operations[value];
            }

            bool collect()
            {
                const auto last = static_cast<std::uint32_t>(m_Block.Operations.size() - 1);
                for (std::uint32_t i = 0; i < last; i++)
                {
                    const Operation& operation = m_Block.Operations[i];
                    switch (operation.Code)
                    {
                    case Opcode::SetStateAt:
                        if (operation.Immediate != slots::FPR)
                        {
                            return false;
                        }
                        m_FirstWrite = m_FirstWrite == Nothing ? i : m_FirstWrite;
                        m_Written.push_back({ operation.Operands[0], operation.Operands[1] });
                        break;
                    case Opcode::SetState:
                        if (!set(static_cast<std::uint32_t>(operation.Immediate), operation.Operands[0], i))
                        {
                            return false;
                        }
                        break;
                    case Opcode::Store:
                        m_Stored.push_back(i);
                        break;
                    default:
                        if (!bil::OpcodeTable[static_cast<std::size_t>(operation.Code)].HasResult || operation.Code == Opcode::AtomicRMW || operation.Code == Opcode::CmpXchg)
                        {
                            return false;
                        }
                        break;
                    }
                }
                return true;
            }

            bool set(std::uint32_t slot, std::uint32_t value, std::uint32_t at)
            {
                std::uint32_t* into = nullptr;
                if (slot == slots::FPUTop)
                {
                    into = &m_Top;
                    m_TopAt = at;
                }
                else if (slot >= slots::C0 && slot <= slots::C3)
                {
                    into = &m_Condition[slot - slots::C0];
                }
                else if (slot == slots::FPUControl)
                {
                    into = &m_Control;
                }
                else if (slot == slots::EAX)
                {
                    into = &m_Accumulator;
                }
                else if (slot == slots::FPUTags)
                {
                    m_Tagged.push_back(value);
                    return true;
                }
                if (into == nullptr || *into != Nothing)
                {
                    return false;
                }
                *into = value;
                return true;
            }

            bool isConstant(std::uint32_t value, std::uint64_t constant) const
            {
                return bil::isConstant(m_Block, value, constant);
            }

            // TOP as the instruction found it.
            bool isTop(std::uint32_t value) const
            {
                const Operation& operation = opOf(value);
                return operation.Code == Opcode::GetState && operation.Immediate == slots::FPUTop && (m_Top == Nothing || value < m_TopAt);
            }

            // An index into the stack, relative to TOP as the instruction found it: TOP, TOP
            // plus a constant, or that modulo 8.
            std::optional<std::int32_t> position(std::uint32_t value) const
            {
                if (isTop(value))
                {
                    return 0;
                }
                const Operation* operation = &opOf(value);
                while (operation->Code == Opcode::And && isConstant(operation->Operands[1], 7))
                {
                    if (isTop(operation->Operands[0]))
                    {
                        return 0;
                    }
                    operation = &opOf(operation->Operands[0]);
                }
                const Operation& by = opOf(operation->Operands[1]);
                if (operation->Code != Opcode::Add || !isTop(operation->Operands[0]) || by.Code != Opcode::Const)
                {
                    return std::nullopt;
                }
                return static_cast<std::int32_t>(static_cast<std::uint32_t>(by.Immediate));
            }

            // ST(i), as the instruction found it.
            std::optional<std::uint32_t> read(std::uint32_t value) const
            {
                const Operation& operation = opOf(value);
                if (operation.Code != Opcode::GetStateAt || operation.Immediate != slots::FPR || (m_FirstWrite != Nothing && value > m_FirstWrite))
                {
                    return std::nullopt;
                }
                const std::optional<std::int32_t> at = position(operation.Operands[0]);
                if (!at || *at < 0 || *at > 7)
                {
                    return std::nullopt;
                }
                return static_cast<std::uint32_t>(*at);
            }

            bool isRead(std::uint32_t value, std::uint32_t index) const
            {
                return read(value) == index;
            }

            // A load at address of type.
            std::optional<std::uint32_t> loadOf(std::uint32_t value, Type type) const
            {
                const Operation& operation = opOf(value);
                if (operation.Code != Opcode::Load || operation.DataType != type)
                {
                    return std::nullopt;
                }
                return operation.Operands[0];
            }

            // Where an f80 the instruction reads comes from.
            std::optional<Source> source(std::uint32_t value) const
            {
                if (const std::optional<std::uint32_t> index = read(value))
                {
                    return Source{ .Place = X87Place::Stack, .Index = *index };
                }
                const Operation& operation = opOf(value);
                if (operation.Code == Opcode::FConvert && operation.DataType == Type::F80)
                {
                    if (const std::optional<std::uint32_t> at = loadOf(operation.Operands[0], Type::F64))
                    {
                        return Source{ .Place = X87Place::Real64, .Address = *at };
                    }
                    if (const std::optional<std::uint32_t> at = loadOf(operation.Operands[0], Type::F32))
                    {
                        return Source{ .Place = X87Place::Real32, .Address = *at };
                    }
                }
                if (operation.Code == Opcode::IntToFloat && operation.DataType == Type::F80)
                {
                    constexpr std::array<std::pair<Type, X87Place>, 3> Integers = { { { Type::I16, X87Place::Integer16 }, { Type::I32, X87Place::Integer32 }, { Type::I64, X87Place::Integer64 } } };
                    for (const auto& [type, place] : Integers)
                    {
                        if (const std::optional<std::uint32_t> at = loadOf(operation.Operands[0], type))
                        {
                            return Source{ .Place = place, .Address = *at };
                        }
                    }
                }
                if (operation.Code == Opcode::UnpackF80)
                {
                    const std::optional<std::uint32_t> at = loadOf(operation.Operands[0], Type::I64);
                    const std::optional<std::uint32_t> high = loadOf(operation.Operands[1], Type::I16);
                    if (at && high && isAfter(*high, *at, 8))
                    {
                        return Source{ .Place = X87Place::Real80, .Address = *at };
                    }
                }
                if (operation.Code == Opcode::Const && operation.DataType == Type::F80)
                {
                    for (const ConstantPlace& constant : ConstantPlaceTable)
                    {
                        if (operation.Immediate == constant.Value.Significand && operation.Auxiliary == constant.Value.Top)
                        {
                            return Source{ .Place = constant.Place };
                        }
                    }
                }
                return std::nullopt;
            }

            // Whether address is base plus offset.
            bool isAfter(std::uint32_t address, std::uint32_t base, std::uint32_t offset) const
            {
                const Operation& operation = opOf(address);
                return operation.Code == Opcode::Add && operation.Operands[0] == base && opOf(operation.Operands[1]).Code == Opcode::Const && opOf(operation.Operands[1]).Immediate == offset;
            }

            // Whether value is the control word.
            bool isControl(std::uint32_t value) const
            {
                const Operation& operation = opOf(value);
                return operation.Code == Opcode::GetState && operation.Immediate == slots::FPUControl;
            }

            // value, where it is an f80 operation that rounds in the control word, as the host's
            // x87 rounds in the guest's.
            std::optional<std::uint32_t> rounded(std::uint32_t value) const
            {
                const Operation& operation = opOf(value);
                const std::uint32_t environment = bil::info(operation.Code).OperandCount - 1;
                const bool rounds = bil::info(operation.Code).Shape == bil::Shape::RoundedBinary || bil::info(operation.Code).Shape == bil::Shape::RoundedUnary;
                if (!rounds || operation.DataType != Type::F80 || !isControl(operation.Operands[environment]))
                {
                    return std::nullopt;
                }
                return value;
            }

            // FRound by the control word's rounding control.
            std::optional<std::uint32_t> roundedAsControl(std::uint32_t value) const
            {
                const Operation& operation = opOf(value);
                if (operation.Code != Opcode::FRound)
                {
                    return std::nullopt;
                }
                const Operation& mode = opOf(operation.Operands[1]);
                const Operation& control = opOf(mode.Operands[0]);
                if (mode.Code != Opcode::Extract || mode.Immediate != 10 || mode.Auxiliary != 2 || control.Code != Opcode::GetState || control.Immediate != slots::FPUControl)
                {
                    return std::nullopt;
                }
                return operation.Operands[0];
            }

            bool conditionsCleared() const
            {
                for (const std::uint32_t condition : m_Condition)
                {
                    if (condition == Nothing || !isConstant(condition, 0))
                    {
                        return false;
                    }
                }
                return true;
            }

            bool noConditions() const
            {
                for (const std::uint32_t condition : m_Condition)
                {
                    if (condition != Nothing)
                    {
                        return false;
                    }
                }
                return true;
            }

            // A tag bit: ShiftLeft(1, Truncate(position)), its position relative to TOP as the
            // instruction found it, modulo 8.
            std::optional<std::uint32_t> tagPosition(std::uint32_t value) const
            {
                const Operation& operation = opOf(value);
                const Operation& truncated = opOf(operation.Operands[1]);
                if (operation.Code != Opcode::ShiftLeft || !isConstant(operation.Operands[0], 1) || truncated.Code != Opcode::Truncate)
                {
                    return std::nullopt;
                }
                const std::optional<std::int32_t> at = position(truncated.Operands[0]);
                if (!at)
                {
                    return std::nullopt;
                }
                return static_cast<std::uint32_t>(*at) & 7;
            }

            enum class Tag : std::uint8_t
            {
                Kept,
                Valid,
                Empty
            };

            using TagEffect = std::array<Tag, 8>;

            // What a tag write does, after what the writes before it did: bits set and
            // cleared on the tags it reads, or all of them.
            bool applyTags(std::uint32_t value, TagEffect& effect) const
            {
                const Operation& operation = opOf(value);
                if (operation.Code == Opcode::GetState && operation.Immediate == slots::FPUTags)
                {
                    return true;
                }
                if (operation.Code == Opcode::Const && (operation.Immediate == 0 || operation.Immediate == 0xFF))
                {
                    effect.fill(operation.Immediate == 0 ? Tag::Empty : Tag::Valid);
                    return true;
                }
                std::uint32_t bit = operation.Operands[1];
                Tag tag = Tag::Valid;
                if (operation.Code == Opcode::And && opOf(bit).Code == Opcode::Not)
                {
                    bit = opOf(bit).Operands[0];
                    tag = Tag::Empty;
                }
                else if (operation.Code != Opcode::Or)
                {
                    return false;
                }
                const std::optional<std::uint32_t> at = tagPosition(bit);
                if (!at || !applyTags(operation.Operands[0], effect))
                {
                    return false;
                }
                effect[*at] = tag;
                return true;
            }

            // Whether the tag writes do what the host's instruction does to the tags: what it
            // writes valid, then what it pops empty.
            bool tagsAsNative(const X87Match& found) const
            {
                TagEffect lifted{};
                for (const std::uint32_t value : m_Tagged)
                {
                    if (!applyTags(value, lifted))
                    {
                        return false;
                    }
                }
                TagEffect native{};
                switch (found.Operation)
                {
                case X87Operation::Load:
                    native[7] = Tag::Valid;
                    break;
                case X87Operation::Store:
                    if (found.Place == X87Place::Stack)
                    {
                        native[found.Index] = Tag::Valid;
                    }
                    break;
                case X87Operation::Add:
                case X87Operation::Subtract:
                case X87Operation::Multiply:
                case X87Operation::Divide:
                    native[found.Target] = Tag::Valid;
                    break;
                case X87Operation::Negate:
                case X87Operation::Absolute:
                case X87Operation::SquareRoot:
                case X87Operation::Round:
                case X87Operation::Sine:
                case X87Operation::Cosine:
                    native[0] = Tag::Valid;
                    break;
                case X87Operation::Exchange:
                    native[0] = Tag::Valid;
                    native[found.Index] = Tag::Valid;
                    break;
                case X87Operation::Free:
                    native[found.Index] = Tag::Empty;
                    break;
                case X87Operation::FreeAll:
                    native.fill(Tag::Empty);
                    break;
                default:
                    break;
                }
                for (std::uint32_t i = 0; i < found.Pops; i++)
                {
                    native[i] = Tag::Empty;
                }
                return lifted == native;
            }

            // FFREE and EMMS: a tag, or all of them, emptied, and nothing else.
            bool frees(X87Match& found) const
            {
                const Operation& operation = opOf(m_Tagged.front());
                if (operation.Code == Opcode::Const)
                {
                    found = { .Operation = X87Operation::FreeAll };
                    return operation.Immediate == 0;
                }
                if (operation.Code != Opcode::And || opOf(operation.Operands[1]).Code != Opcode::Not)
                {
                    return false;
                }
                const std::optional<std::uint32_t> at = tagPosition(opOf(operation.Operands[1]).Operands[0]);
                if (!at)
                {
                    return false;
                }
                found = { .Operation = X87Operation::Free, .Index = *at };
                return true;
            }

            // FLDCW.
            bool loadsControl(X87Match& found) const
            {
                const std::optional<std::uint32_t> at = loadOf(m_Control, Type::I16);
                if (!at || !m_Written.empty() || !m_Stored.empty() || m_Accumulator != Nothing || m_Top != Nothing || !noConditions())
                {
                    return false;
                }
                found = { .Operation = X87Operation::LoadControl, .Address = *at };
                return true;
            }

            // FST, FSTP, FIST, FISTP and FISTTP to memory; FNSTSW and FNSTCW to memory.
            bool stores(X87Match& found) const
            {
                if (!m_Written.empty() || m_Accumulator != Nothing || !noConditions())
                {
                    return false;
                }
                const Operation& store = opOf(m_Stored.front());
                const std::uint32_t at = store.Operands[0];
                const std::uint32_t value = store.Operands[1];
                const Operation& stored = opOf(value);
                found.Address = at;
                if (m_Stored.size() == 2)
                {
                    const Operation& high = opOf(m_Stored.back());
                    found.Operation = X87Operation::Store;
                    found.Place = X87Place::Real80;
                    return stored.Code == Opcode::PackF80Low && isRead(stored.Operands[0], 0) && opOf(high.Operands[1]).Code == Opcode::PackF80High && isRead(opOf(high.Operands[1]).Operands[0], 0) && isAfter(high.Operands[0], at, 8);
                }
                if (m_Stored.size() != 1)
                {
                    return false;
                }
                if (store.DataType == Type::I16 && stored.Code == Opcode::GetState && stored.Immediate == slots::FPUControl)
                {
                    found.Operation = X87Operation::StoreControl;
                    return true;
                }
                if (store.DataType == Type::I16 && isStatusWord(value))
                {
                    found.Operation = X87Operation::StoreStatus;
                    found.Place = X87Place::Integer16;
                    return true;
                }
                found.Operation = X87Operation::Store;
                if (stored.Code == Opcode::FConvert && store.DataType == Type::F64 && isRead(stored.Operands[0], 0) && isControl(stored.Operands[1]))
                {
                    found.Place = X87Place::Real64;
                    return true;
                }
                if (stored.Code == Opcode::FConvert && store.DataType == Type::F32 && isRead(stored.Operands[0], 0) && isControl(stored.Operands[1]))
                {
                    found.Place = X87Place::Real32;
                    return true;
                }
                if (stored.Code != Opcode::FloatToInt)
                {
                    return false;
                }
                constexpr std::array<std::pair<Type, X87Place>, 3> Integers = { { { Type::I16, X87Place::Integer16 }, { Type::I32, X87Place::Integer32 }, { Type::I64, X87Place::Integer64 } } };
                bool sized = false;
                for (const auto& [type, place] : Integers)
                {
                    if (store.DataType == type)
                    {
                        found.Place = place;
                        sized = true;
                    }
                }
                if (const std::optional<std::uint32_t> inner = roundedAsControl(stored.Operands[0]))
                {
                    return sized && isRead(*inner, 0);
                }
                found.Operation = X87Operation::StoreTruncated;
                return sized && isRead(stored.Operands[0], 0);
            }

            // ShiftLeft(ZeroExtend(slot), shift), at 16 bits.
            bool isBitAt(std::uint32_t value, std::uint32_t slot, std::uint32_t shift) const
            {
                const Operation& operation = opOf(value);
                const Operation& extended = opOf(operation.Operands[0]);
                return operation.Code == Opcode::ShiftLeft && operation.DataType == Type::I16 && isConstant(operation.Operands[1], shift) && extended.Code == Opcode::ZeroExtend && opOf(extended.Operands[0]).Code == Opcode::GetState && opOf(extended.Operands[0]).Immediate == slot;
            }

            // Lifter::statusWord's: C0, C1, C2, C3 and TOP at their bits.
            bool isStatusWord(std::uint32_t value) const
            {
                constexpr std::array<std::pair<std::uint32_t, std::uint32_t>, 3> Later = { { { slots::C1, 9 }, { slots::C2, 10 }, { slots::C3, 14 } } };
                const Operation& whole = opOf(value);
                if (whole.Code != Opcode::Or)
                {
                    return false;
                }
                const Operation& top = opOf(whole.Operands[1]);
                const Operation& truncated = opOf(top.Operands[0]);
                if (top.Code != Opcode::ShiftLeft || !isConstant(top.Operands[1], 11) || truncated.Code != Opcode::Truncate || !isTop(truncated.Operands[0]))
                {
                    return false;
                }
                std::uint32_t rest = whole.Operands[0];
                for (std::size_t i = Later.size(); i-- > 0;)
                {
                    const Operation& combined = opOf(rest);
                    if (combined.Code != Opcode::Or || !isBitAt(combined.Operands[1], Later[i].first, Later[i].second))
                    {
                        return false;
                    }
                    rest = combined.Operands[0];
                }
                return isBitAt(rest, slots::C0, 8);
            }

            // FNSTSW AX.
            bool storesStatus(X87Match& found) const
            {
                const Operation& written = opOf(m_Accumulator);
                const Operation& accumulator = opOf(written.Operands[0]);
                if (!m_Written.empty() || m_Top != Nothing || !noConditions() || written.Code != Opcode::Insert || written.Immediate != 0 || written.Auxiliary != 16)
                {
                    return false;
                }
                if (accumulator.Code != Opcode::GetState || accumulator.Immediate != slots::EAX || !isStatusWord(written.Operands[1]))
                {
                    return false;
                }
                found = { .Operation = X87Operation::StoreStatus, .Place = X87Place::Accumulator };
                return true;
            }

            // FCOM, FUCOM, FICOM and FTST, and their pops: Lifter::compareStatus.
            bool compares(X87Match& found) const
            {
                const std::uint32_t c0 = m_Condition[0];
                const std::uint32_t c2 = m_Condition[2];
                const std::uint32_t c3 = m_Condition[3];
                if (c0 == Nothing || c2 == Nothing || c3 == Nothing || m_Condition[1] == Nothing || !isConstant(m_Condition[1], 0))
                {
                    return false;
                }
                const Operation& unordered = opOf(c2);
                const Operation& less = opOf(c0);
                const Operation& equal = opOf(c3);
                if (unordered.Code != Opcode::FCmpUnordered || less.Code != Opcode::Or || equal.Code != Opcode::Or || less.Operands[1] != c2 || equal.Operands[1] != c2)
                {
                    return false;
                }
                const std::uint32_t left = unordered.Operands[0];
                const std::uint32_t right = unordered.Operands[1];
                const auto ofBoth = [&](const Operation& compare, Opcode code)
                {
                    return compare.Code == code && compare.Operands[0] == left && compare.Operands[1] == right;
                };
                if (!ofBoth(opOf(less.Operands[0]), Opcode::FCmpLess) || !ofBoth(opOf(equal.Operands[0]), Opcode::FCmpEqual) || !isRead(left, 0))
                {
                    return false;
                }
                const std::optional<Source> compared = source(right);
                if (!compared)
                {
                    return false;
                }
                found.Operation = X87Operation::Compare;
                found.Place = compared->Place;
                found.Index = compared->Index;
                found.Address = compared->Address;
                return true;
            }

            // FLD, FILD and the FLD constants.
            bool loads(X87Match& found) const
            {
                if (m_Written.size() != 1 || position(m_Written.front().first) != -1 || !noConditions())
                {
                    return false;
                }
                const std::optional<Source> loaded = source(m_Written.front().second);
                if (!loaded)
                {
                    return false;
                }
                found.Operation = X87Operation::Load;
                found.Place = loaded->Place;
                found.Index = loaded->Index;
                found.Address = loaded->Address;
                return true;
            }

            // What writes the stack in place: FST and FSTP to a register, FXCH, arithmetic,
            // and the unary operations.
            bool writes(X87Match& found) const
            {
                if (m_Written.size() == 2)
                {
                    return exchanges(found);
                }
                const std::optional<std::int32_t> at = position(m_Written.front().first);
                if (!at || *at < 0 || *at > 7)
                {
                    return false;
                }
                const auto target = static_cast<std::uint32_t>(*at);
                const std::uint32_t value = m_Written.front().second;
                if (isRead(value, 0))
                {
                    found = { .Operation = X87Operation::Store, .Place = X87Place::Stack, .Index = target, .Pops = found.Pops };
                    return noConditions();
                }
                if (const std::optional<std::uint32_t> inner = rounded(value))
                {
                    return arithmetic(found, target, *inner) || (target == 0 && opOf(*inner).Code == Opcode::FSqrt && isRead(opOf(*inner).Operands[0], 0) && unary(found, X87Operation::SquareRoot));
                }
                const Operation& operation = opOf(value);
                if (target != 0)
                {
                    return false;
                }
                if (const std::optional<std::uint32_t> inner = roundedAsControl(value))
                {
                    return isRead(*inner, 0) && unary(found, X87Operation::Round);
                }
                if (!isRead(operation.Operands[0], 0))
                {
                    return false;
                }
                switch (operation.Code)
                {
                case Opcode::FNeg:
                    return unary(found, X87Operation::Negate);
                case Opcode::FAbs:
                    return unary(found, X87Operation::Absolute);
                case Opcode::FSin:
                    return conditionsCleared() && transcendental(found, X87Operation::Sine);
                case Opcode::FCos:
                    return conditionsCleared() && transcendental(found, X87Operation::Cosine);
                default:
                    return false;
                }
            }

            bool unary(X87Match& found, X87Operation operation) const
            {
                found.Operation = operation;
                return noConditions();
            }

            bool transcendental(X87Match& found, X87Operation operation) const
            {
                found.Operation = operation;
                return true;
            }

            bool exchanges(X87Match& found) const
            {
                const std::optional<std::int32_t> first = position(m_Written[0].first);
                const std::optional<std::int32_t> second = position(m_Written[1].first);
                if (first != 0 || !second || *second <= 0 || *second > 7 || !noConditions())
                {
                    return false;
                }
                const auto other = static_cast<std::uint32_t>(*second);
                found.Operation = X87Operation::Exchange;
                found.Index = other;
                return isRead(m_Written[0].second, other) && isRead(m_Written[1].second, 0);
            }

            // ST(target) = ST(target) operation source, or reversed.
            bool arithmetic(X87Match& found, std::uint32_t target, std::uint32_t value) const
            {
                const Operation& operation = opOf(value);
                bool known = false;
                for (const Arithmetic& entry : ArithmeticTable)
                {
                    if (entry.Code == operation.Code)
                    {
                        found.Operation = entry.Operation;
                        known = true;
                    }
                }
                if (!known || !noConditions())
                {
                    return false;
                }
                const std::uint32_t left = operation.Operands[0];
                const std::uint32_t right = operation.Operands[1];
                found.Target = target;
                found.Reversed = !isRead(left, target);
                const std::optional<Source> other = source(found.Reversed ? left : right);
                if (!other || (found.Reversed && !isRead(right, target)))
                {
                    return false;
                }
                found.Place = other->Place;
                found.Index = other->Index;
                found.Address = other->Address;
                // A register operation is between ST(0) and another; one with memory is into ST(0).
                if (other->Place == X87Place::Stack)
                {
                    return target == 0 || other->Index == 0;
                }
                return target == 0;
            }

            // Whether the host has the instruction: some forms exist only popping.
            static bool allowed(const X87Match& found, std::int32_t delta)
            {
                switch (found.Operation)
                {
                case X87Operation::Load:
                    return delta == -1;
                case X87Operation::Store:
                    if (found.Place == X87Place::Real80 || found.Place == X87Place::Integer64)
                    {
                        return delta == 1;
                    }
                    return delta == 0 || delta == 1;
                case X87Operation::StoreTruncated:
                    return delta == 1;
                case X87Operation::Add:
                case X87Operation::Subtract:
                case X87Operation::Multiply:
                case X87Operation::Divide:
                    if (found.Place == X87Place::Stack)
                    {
                        // The popping forms are into ST(i) from ST(0).
                        return delta == 0 || (delta == 1 && found.Target != 0 && found.Index == 0);
                    }
                    return delta == 0 && (found.Place == X87Place::Real32 || found.Place == X87Place::Real64 || found.Place == X87Place::Integer16 || found.Place == X87Place::Integer32);
                case X87Operation::Compare:
                    switch (found.Place)
                    {
                    case X87Place::Stack:
                        return delta == 0 || delta == 1 || (delta == 2 && found.Index == 1);
                    case X87Place::Real32:
                    case X87Place::Real64:
                    case X87Place::Integer16:
                    case X87Place::Integer32:
                        return delta == 0 || delta == 1;
                    case X87Place::Zero:
                        return delta == 0;
                    default:
                        return false;
                    }
                case X87Operation::IncrementTop:
                case X87Operation::DecrementTop:
                    return true;
                default:
                    return delta == 0;
                }
            }

            const bil::Block& m_Block;
            Address m_Next;
            std::vector<std::pair<std::uint32_t, std::uint32_t>> m_Written;
            std::vector<std::uint32_t> m_Stored;
            std::vector<std::uint32_t> m_Tagged;
            std::array<std::uint32_t, 4> m_Condition = { Nothing, Nothing, Nothing, Nothing };
            std::uint32_t m_Top = Nothing;
            std::uint32_t m_TopAt = Nothing;
            std::uint32_t m_Control = Nothing;
            std::uint32_t m_Accumulator = Nothing;
            std::uint32_t m_FirstWrite = Nothing;
        };
    }

    std::optional<X87Match> matchX87(const bil::Block& block, Address next)
    {
        return Matcher(block, next).match();
    }
}

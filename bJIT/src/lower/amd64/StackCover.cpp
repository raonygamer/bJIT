#include "lower/amd64/StackCover.hpp"

#include "lower/Boundary.hpp"
#include "lower/amd64/Host.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <optional>
#include <utility>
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
            StackCovering(const bil::Block& code, std::span<const Marker> markers, const bil::SlotArray& stack, bool transcendentals) :
                m_Code(code),
                m_Markers(markers),
                m_Stack(stack),
                m_Transcendentals(transcendentals),
                m_Uses(code.Operations.size(), 0),
                m_Taken(code.Operations.size(), 0),
                m_Roles(code.Operations.size(), NoStackRole)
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
                if (classOf(operation.DataType) == RegisterClass::Float)
                {
                    return true;
                }
                for (std::uint32_t i = 0; i < bil::operandCount(operation); i++)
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
                constexpr std::array Named = { bil::Opcode::SetState, bil::Opcode::SetStateAt, bil::Opcode::SetStateFromTop, bil::Opcode::PushState, bil::Opcode::PopState, bil::Opcode::HoldState };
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
                return isUnseen(read, root);
            }

            // Whether no instruction a hook or a watch may see starts after the one at
            // from, up to the one at to's own.
            bool isUnseen(std::uint32_t from, std::uint32_t to) const
            {
                for (const Marker& marker : m_Markers)
                {
                    if ((marker.Hooked || marker.Watched) && marker.At > at(from).Source && marker.At <= at(to).Source)
                    {
                        return false;
                    }
                }
                return true;
            }

            // Whether nothing between from and to names the stack or may write it, and
            // no instruction a hook or a watch may see starts after from's, up to to's
            // own: where from's instruction does to's too, nothing sees the stack as
            // it is between the two in bIL.
            bool isQuiet(std::uint32_t from, std::uint32_t to) const
            {
                for (std::uint32_t between = from + 1; between < to; between++)
                {
                    if (namesStack(at(between), m_Stack) || writesStack(at(between)))
                    {
                        return false;
                    }
                }
                return isUnseen(from, to);
            }

            // The next operation after index that names the stack or may write it.
            std::uint32_t nextOfStack(std::uint32_t index) const
            {
                std::uint32_t next = index + 1;
                while (next < m_Code.Operations.size() && !namesStack(at(next), m_Stack) && !writesStack(at(next)))
                {
                    next++;
                }
                return next;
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

            // Every entry freed. The x87 has no instruction that makes an empty one
            // hold a value, so of a depth only none is in place.
            std::optional<StackIdiom> hold(std::uint32_t index)
            {
                return namesStack(at(index), m_Stack) && at(index).Auxiliary == 0 ? std::optional(StackIdiom::FreeEntries) : std::nullopt;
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

            // The f80 arithmetic of two values the x87 computes on an entry, and of
            // one it computes on the top.
            static bool isBinary(const bil::Operation& operation)
            {
                constexpr std::array Binary = { bil::Opcode::FAdd, bil::Opcode::FSub, bil::Opcode::FMul, bil::Opcode::FDiv };
                return operation.DataType == bil::Type::F80 && std::ranges::find(Binary, operation.Code) != Binary.end();
            }

            static bool isUnary(const bil::Operation& operation)
            {
                constexpr std::array Unary = { bil::Opcode::FNeg, bil::Opcode::FAbs, bil::Opcode::FSqrt, bil::Opcode::FRound };
                return operation.DataType == bil::Type::F80 && std::ranges::find(Unary, operation.Code) != Unary.end();
            }

            // The f80 functions the x87 has an instruction of, on the top or on the
            // top and entry 1.
            static bool isFunction(const bil::Operation& operation)
            {
                constexpr std::array Function = { bil::Opcode::FSin, bil::Opcode::FCos, bil::Opcode::FTan, bil::Opcode::FExp2, bil::Opcode::FLog2, bil::Opcode::FAtan2, bil::Opcode::FScale };
                return operation.DataType == bil::Type::F80 && std::ranges::find(Function, operation.Code) != Function.end();
            }

            // The f80 one, which fptan pushes and f2xm1 and fyl2xp1 add.
            static bool isOne(const bil::Operation& operation)
            {
                constexpr std::uint64_t Integer = std::uint64_t{ 1 } << 63;
                constexpr std::uint32_t Exponent = 0x3FFF;
                return isConstant(operation) && operation.Immediate == Integer && operation.Auxiliary == Exponent;
            }

            // Whether the operation's value is nowhere of its own: an entry where it
            // is, one a push makes of what it reads, and one computed on an entry,
            // each taken by the roots that read it.
            bool isTaken(const bil::Operation& operation) const
            {
                const bool entry = operation.Code == bil::Opcode::GetStateFromTop && namesStack(operation, m_Stack);
                return entry || widens(operation) || converts(operation) || isConstant(operation) || isBinary(operation) || isUnary(operation) || isFunction(operation);
            }

            // What the x87's arithmetic takes from memory beside an entry: an f32 or
            // an f64 made an f80, or a signed integer of 16 or 32 bits made one.
            std::optional<StackIdiom> madeOf(std::uint32_t value, bool reversed) const
            {
                constexpr bil::TypeMask Integer = bil::maskOf(bil::Type::I16) | bil::maskOf(bil::Type::I32);
                const bil::Operation& made = at(value);
                if (widens(made))
                {
                    return reversed ? StackIdiom::ComputeFloatReversed : StackIdiom::ComputeFloat;
                }
                if (converts(made) && bil::isIn(at(made.Operands[0]).DataType, Integer))
                {
                    return reversed ? StackIdiom::ComputeIntegerReversed : StackIdiom::ComputeInteger;
                }
                return std::nullopt;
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

            // An entry written: by an exchange, with the top's value, or with what is
            // computed on it. An exchange first: its first write may be of the top's.
            std::optional<StackIdiom> write(std::uint32_t index)
            {
                const std::uint32_t value = at(index).Operands[0];
                if (!namesStack(at(index), m_Stack))
                {
                    return std::nullopt;
                }
                if (std::optional<StackIdiom> exchanged = exchange(index))
                {
                    return exchanged;
                }
                if (entryAt(value, index) == 0u)
                {
                    take(value);
                    return StackIdiom::StoreTop;
                }
                return compute(index);
            }

            // Entry written becomes entry read's value, and the next operation of the
            // stack has entry read become written's, as both were at index: one of the
            // two is the top. Nothing between reads the stack, which has the exchange
            // done there and half done in bIL.
            std::optional<StackIdiom> exchange(std::uint32_t index)
            {
                const bil::Operation& first = at(index);
                const std::uint32_t written = first.Auxiliary;
                const std::optional<std::uint32_t> read = entryAt(first.Operands[0], index);
                if (!read || *read == written || (*read != 0 && written != 0))
                {
                    return std::nullopt;
                }
                const std::uint32_t next = nextOfStack(index);
                if (next == m_Code.Operations.size() || m_Roles[next] != NoStackRole)
                {
                    return std::nullopt;
                }
                const bil::Operation& second = at(next);
                const bool matched = second.Code == bil::Opcode::SetStateFromTop && namesStack(second, m_Stack) && second.Auxiliary == *read;
                if (!matched || entryAt(second.Operands[0], index) != written || !isQuiet(index, next))
                {
                    return std::nullopt;
                }
                take(first.Operands[0]);
                take(second.Operands[0]);
                m_Roles[next] = roleOf(StackIdiom::Exchanged);
                return StackIdiom::Exchange;
            }

            // Entry written becomes what the x87 computes on it, where its operands
            // are entries as they are at index, the top among them, or what it takes
            // from memory; or a function of the x87's of the top, or of the top and
            // entry 1.
            std::optional<StackIdiom> compute(std::uint32_t index)
            {
                const std::uint32_t written = at(index).Auxiliary;
                const std::uint32_t value = at(index).Operands[0];
                const bil::Operation& computed = at(value);
                if (value >= index)
                {
                    return std::nullopt;
                }
                const bool logarithm = computed.Code == bil::Opcode::FMul && computed.DataType == bil::Type::F80 && at(computed.Operands[1]).Code == bil::Opcode::FLog2;
                if (written == 1 && (logarithm || computed.Code == bil::Opcode::FAtan2))
                {
                    return intoSecond(index);
                }
                const bool exponent = computed.Code == bil::Opcode::FSub && computed.DataType == bil::Type::F80 && at(computed.Operands[0]).Code == bil::Opcode::FExp2;
                if (isFunction(computed) || exponent)
                {
                    return written == 0 ? function(index) : std::nullopt;
                }
                if (isUnary(computed))
                {
                    if (written != 0 || entryAt(computed.Operands[0], index) != 0u)
                    {
                        return std::nullopt;
                    }
                    take(computed.Operands[0]);
                    take(value);
                    return StackIdiom::ComputeTop;
                }
                if (!isBinary(computed))
                {
                    return std::nullopt;
                }
                const std::uint32_t left = computed.Operands[0];
                const std::uint32_t right = computed.Operands[1];
                const std::optional<std::uint32_t> first = entryAt(left, index);
                const std::optional<std::uint32_t> second = entryAt(right, index);
                std::optional<StackIdiom> idiom;
                if (written == 0)
                {
                    // The top and the other: an entry, or what is taken from memory.
                    const bool reversed = first != 0u;
                    const std::uint32_t other = reversed ? left : right;
                    const std::optional<std::uint32_t> top = reversed ? second : first;
                    if (top == 0u)
                    {
                        const std::optional<std::uint32_t> entry = reversed ? first : second;
                        idiom = entry ? std::optional(reversed ? StackIdiom::ComputeEntryReversed : StackIdiom::ComputeEntry) : madeOf(other, reversed);
                    }
                }
                else if (first == written && second == 0u)
                {
                    idiom = StackIdiom::ComputeEntry;
                }
                else if (first == 0u && second == written)
                {
                    idiom = StackIdiom::ComputeEntryReversed;
                }
                if (idiom)
                {
                    take(left);
                    take(right);
                    take(value);
                }
                return idiom;
            }

            // The next operation of the stack after index, where it is one of Code that
            // has no role yet, which nothing between sees.
            std::optional<std::uint32_t> nextQuiet(std::uint32_t index, bil::Opcode code) const
            {
                const std::uint32_t next = nextOfStack(index);
                if (next == m_Code.Operations.size() || at(next).Code != code || !namesStack(at(next), m_Stack) || m_Roles[next] != NoStackRole || !isQuiet(index, next))
                {
                    return std::nullopt;
                }
                return next;
            }

            // The top becomes what the x87 computes of it, or of it and entry 1, as
            // they are at index: fscale; and with transcendentals, fsin, fcos, f2xm1,
            // and fptan and fsincos, with the push after them theirs.
            std::optional<StackIdiom> function(std::uint32_t index)
            {
                const std::uint32_t value = at(index).Operands[0];
                const bil::Operation& computed = at(value);
                const std::uint32_t operand = computed.Operands[0];
                if (computed.Code == bil::Opcode::FScale)
                {
                    if (entryAt(operand, index) != 0u || entryAt(computed.Operands[1], index) != 1u)
                    {
                        return std::nullopt;
                    }
                    take(operand);
                    take(computed.Operands[1]);
                    take(value);
                    return StackIdiom::ScaleTop;
                }
                if (!m_Transcendentals)
                {
                    return std::nullopt;
                }
                // f2xm1: the top's 2 to the power, less one.
                if (computed.Code == bil::Opcode::FSub)
                {
                    const bil::Operation& power = at(operand);
                    if (power.DataType != bil::Type::F80 || entryAt(power.Operands[0], index) != 0u || !isOne(at(computed.Operands[1])))
                    {
                        return std::nullopt;
                    }
                    take(power.Operands[0]);
                    take(operand);
                    take(computed.Operands[1]);
                    take(value);
                    return StackIdiom::TranscendentalTop;
                }
                if (entryAt(operand, index) != 0u || computed.Code == bil::Opcode::FExp2 || computed.Code == bil::Opcode::FLog2 || computed.Code == bil::Opcode::FAtan2)
                {
                    return std::nullopt;
                }
                const std::optional<std::uint32_t> push = nextQuiet(index, bil::Opcode::PushState);
                const std::optional<std::uint32_t> pushed = push ? std::optional(at(*push).Operands[0]) : std::nullopt;
                if (computed.Code == bil::Opcode::FTan)
                {
                    if (!pushed || !isOne(at(*pushed)))
                    {
                        return std::nullopt;
                    }
                    take(operand);
                    take(value);
                    take(*pushed);
                    m_Roles[*push] = roleOf(StackIdiom::Pushed);
                    return StackIdiom::TangentPushing;
                }
                take(operand);
                take(value);
                const bool cosine = pushed && computed.Code == bil::Opcode::FSin && at(*pushed).Code == bil::Opcode::FCos && at(*pushed).DataType == bil::Type::F80 && at(*pushed).Operands[0] == operand;
                if (!cosine)
                {
                    return StackIdiom::TranscendentalTop;
                }
                take(operand);
                take(*pushed);
                m_Roles[*push] = roleOf(StackIdiom::Pushed);
                return StackIdiom::SineCosinePushing;
            }

            // With transcendentals, entry 1 becomes what the x87 computes of it and the
            // top, as they are at index, and the next operation of the stack pops the
            // top, as fyl2x, fyl2xp1 and fpatan do.
            std::optional<StackIdiom> intoSecond(std::uint32_t index)
            {
                const std::uint32_t value = at(index).Operands[0];
                const bil::Operation& computed = at(value);
                const std::optional<std::uint32_t> pop = nextQuiet(index, bil::Opcode::PopState);
                if (!m_Transcendentals || !pop || computed.DataType != bil::Type::F80 || entryAt(computed.Operands[0], index) != 1u)
                {
                    return std::nullopt;
                }
                std::array<std::uint32_t, 4> read{};
                std::uint32_t count = 0;
                if (computed.Code == bil::Opcode::FAtan2)
                {
                    if (entryAt(computed.Operands[1], index) != 0u)
                    {
                        return std::nullopt;
                    }
                    read[count++] = computed.Operands[1];
                }
                else if (computed.Code == bil::Opcode::FMul && at(computed.Operands[1]).Code == bil::Opcode::FLog2)
                {
                    const std::uint32_t logarithm = computed.Operands[1];
                    const std::uint32_t argument = at(logarithm).Operands[0];
                    read[count++] = logarithm;
                    const bil::Operation& added = at(argument);
                    // fyl2xp1: of the top plus one.
                    if (added.Code == bil::Opcode::FAdd && added.DataType == bil::Type::F80 && entryAt(added.Operands[0], index) == 0u && isOne(at(added.Operands[1])))
                    {
                        read[count++] = argument;
                        read[count++] = added.Operands[0];
                        read[count++] = added.Operands[1];
                    }
                    else if (entryAt(argument, index) == 0u)
                    {
                        read[count++] = argument;
                    }
                    else
                    {
                        return std::nullopt;
                    }
                }
                else
                {
                    return std::nullopt;
                }
                take(computed.Operands[0]);
                for (std::uint32_t i = 0; i < count; i++)
                {
                    take(read[i]);
                }
                take(value);
                m_Roles[*pop] = roleOf(StackIdiom::Popped);
                return StackIdiom::IntoSecondPopping;
            }

            // Two entries compared, one of them the top, as they are at index; or the
            // top, first, and what the x87 takes from memory.
            std::optional<StackIdiom> compare(std::uint32_t index)
            {
                const bil::Operation& operation = at(index);
                const std::uint32_t left = operation.Operands[0];
                const std::uint32_t right = operation.Operands[1];
                if (!isFloat(left) || !isFloat(right))
                {
                    return std::nullopt;
                }
                const std::optional<std::uint32_t> first = entryAt(left, index);
                const std::optional<std::uint32_t> second = entryAt(right, index);
                if (first == 0u && !second)
                {
                    const std::optional<StackIdiom> made = madeOf(right, false);
                    if (!made)
                    {
                        return std::nullopt;
                    }
                    take(left);
                    take(right);
                    return *made == StackIdiom::ComputeFloat ? StackIdiom::CompareFloat : StackIdiom::CompareInteger;
                }
                if (!first || !second || (*first != 0 && *second != 0))
                {
                    return std::nullopt;
                }
                take(left);
                take(right);
                return *first == 0 ? StackIdiom::CompareTopFirst : StackIdiom::CompareTopSecond;
            }

            // The top made a signed integer: rounded by FRound, as fist and fistp do,
            // or truncated, as fisttp does. The x87 has no fist of 64 bits nor any
            // fisttp that leaves the top, so those take the pop that is the next
            // operation of the stack, which nothing between sees.
            std::optional<StackIdiom> convert(std::uint32_t index)
            {
                constexpr bil::TypeMask Integer = bil::maskOf(bil::Type::I16) | bil::maskOf(bil::Type::I32) | bil::maskOf(bil::Type::I64);
                constexpr bil::TypeMask Narrower = bil::maskOf(bil::Type::I16) | bil::maskOf(bil::Type::I32);
                const bil::Operation& operation = at(index);
                const std::uint32_t value = operation.Operands[0];
                if (!bil::isIn(operation.DataType, Integer) || !isFloat(value))
                {
                    return std::nullopt;
                }
                const bool rounds = at(value).Code == bil::Opcode::FRound;
                const std::uint32_t read = rounds ? at(value).Operands[0] : value;
                if (entryAt(read, index) != 0u)
                {
                    return std::nullopt;
                }
                const std::uint32_t next = nextOfStack(index);
                const bool popped = next < m_Code.Operations.size() && at(next).Code == bil::Opcode::PopState && namesStack(at(next), m_Stack) && m_Roles[next] == NoStackRole && isQuiet(index, next);
                if (!popped && (!rounds || !bil::isIn(operation.DataType, Narrower)))
                {
                    return std::nullopt;
                }
                if (popped)
                {
                    m_Roles[next] = roleOf(StackIdiom::Popped);
                }
                if (rounds)
                {
                    take(value);
                }
                take(read);
                if (!rounds)
                {
                    return StackIdiom::TruncateTopPopped;
                }
                return popped ? StackIdiom::ConvertTopPopped : StackIdiom::ConvertTop;
            }

            // The stack's top read; which entries hold a value is the context's and the
            // host's at once.
            std::optional<StackIdiom> read(std::uint32_t index)
            {
                return at(index).Immediate == m_Stack.Top ? std::optional(StackIdiom::ReadTop) : std::nullopt;
            }

            using Root = std::optional<StackIdiom> (StackCovering::*)(std::uint32_t index);

            // The idiom an operation that names the stack or computes with its values
            // may be the root of, by its opcode: none for every other.
            static constexpr std::array<Root, bil::OpcodeCount> makeRootTable() noexcept
            {
                std::array<Root, bil::OpcodeCount> table{};
                table[static_cast<std::size_t>(bil::Opcode::PopState)] = &StackCovering::drop;
                table[static_cast<std::size_t>(bil::Opcode::HoldState)] = &StackCovering::hold;
                table[static_cast<std::size_t>(bil::Opcode::PushState)] = &StackCovering::push;
                table[static_cast<std::size_t>(bil::Opcode::SetStateFromTop)] = &StackCovering::write;
                table[static_cast<std::size_t>(bil::Opcode::FConvert)] = &StackCovering::narrow;
                table[static_cast<std::size_t>(bil::Opcode::FCmpUnordered)] = &StackCovering::compare;
                table[static_cast<std::size_t>(bil::Opcode::FCmpLess)] = &StackCovering::compare;
                table[static_cast<std::size_t>(bil::Opcode::FCmpLessEqual)] = &StackCovering::compare;
                table[static_cast<std::size_t>(bil::Opcode::FCmpEqual)] = &StackCovering::compare;
                table[static_cast<std::size_t>(bil::Opcode::GetState)] = &StackCovering::read;
                table[static_cast<std::size_t>(bil::Opcode::FloatToInt)] = &StackCovering::convert;
                return table;
            }

            const bil::Block& m_Code;
            std::span<const Marker> m_Markers;
            const bil::SlotArray& m_Stack;
            const bool m_Transcendentals;
            // How many operands of the block's operations each value is, and how many
            // of those an idiom's root reads in place.
            std::vector<std::uint32_t> m_Uses;
            std::vector<std::uint32_t> m_Taken;
            // The role of each operation so far, and of one a root before it made part
            // of its idiom.
            std::vector<StackRole> m_Roles;
        };

        std::expected<StackCover, StackRefusal> StackCovering::run()
        {
            static constexpr std::array<Root, bil::OpcodeCount> RootTable = makeRootTable();
            const auto count = static_cast<std::uint32_t>(m_Code.Operations.size());
            for (const bil::Operation& operation : m_Code.Operations)
            {
                for (std::uint32_t i = 0; i < bil::operandCount(operation); i++)
                {
                    m_Uses[operation.Operands[i]]++;
                }
            }
            for (std::uint32_t index = 0; index < count; index++)
            {
                const bil::Operation& operation = at(index);
                const bool named = namesStack(operation, m_Stack);
                // One a root before it made part of its idiom has its role.
                if ((!named && !isValued(operation)) || m_Roles[index] != NoStackRole)
                {
                    continue;
                }
                // A read of an entry is where it is until the roots that read it run,
                // and what a push makes an entry of, or what is computed on one, is
                // made by its root.
                if (isTaken(operation))
                {
                    m_Roles[index] = TakenOnStack;
                    continue;
                }
                const Root root = RootTable[static_cast<std::size_t>(operation.Code)];
                const std::optional<StackIdiom> idiom = root != nullptr ? (this->*root)(index) : std::nullopt;
                if (!idiom)
                {
                    return std::unexpected(StackRefusal{ .Operation = index, .Reason = NoIdiom });
                }
                m_Roles[index] = roleOf(*idiom);
            }
            for (std::uint32_t index = 0; index < count; index++)
            {
                if (m_Roles[index] == TakenOnStack && m_Taken[index] != m_Uses[index])
                {
                    return std::unexpected(StackRefusal{ .Operation = index, .Reason = NotTaken });
                }
            }
            return StackCover{ .Of = std::move(m_Roles) };
        }
    }

    std::expected<StackCover, StackRefusal> coverStack(const bil::Block& code, std::span<const Marker> markers, bool transcendentals)
    {
        const bil::SlotArray* const stack = stackOf(code, host(false));
        if (stack == nullptr)
        {
            return std::unexpected(StackRefusal{ .Operation = NoOperation, .Reason = NoStack });
        }
        return StackCovering(code, markers, *stack, transcendentals).run();
    }
}

#include "lift/i386/WideIdiom.hpp"

#include "bil/FlagIdiom.hpp"
#include "lift/i386/GuestLayout.hpp"

#include <bjit/Execution.hpp>

namespace bjit::lift
{
    using bil::Op;
    using bil::Opcode;
    using bil::Type;

    namespace
    {
        constexpr std::uint32_t Nothing = ~std::uint32_t{ 0 };

        class Matcher
        {
        public:
            Matcher(const bil::Block& block, Address next) noexcept :
                m_Block(block),
                m_Next(next)
            {
            }

            std::optional<WideMatch> match()
            {
                if (m_Block.Ops.empty() || !collect())
                {
                    return std::nullopt;
                }
                const Op& terminator = m_Block.Ops.back();
                if (terminator.Code != Opcode::Jump || terminator.Immediate != m_Next || m_Low == Nothing || m_High == Nothing)
                {
                    return std::nullopt;
                }
                const Op& low = m_Block.Ops[m_Low];
                const Op& high = m_Block.Ops[m_High];
                if (low.Code != Opcode::Truncate || low.DataType != Type::I32 || high.Code != Opcode::Truncate || high.DataType != Type::I32)
                {
                    return std::nullopt;
                }
                const Op& wide = m_Block.Ops[low.Operands[0]];
                if (wide.Code == Opcode::Mul)
                {
                    return multiply(low.Operands[0]);
                }
                return divide(low.Operands[0]);
            }

        private:
            // EAX times the source into EDX:EAX, CF and OF where the high half is needed.
            std::optional<WideMatch> multiply(std::uint32_t product)
            {
                const Op& wide = m_Block.Ops[product];
                if (wide.DataType != Type::I64 || m_Fault != Nothing || m_Carry == Nothing || m_Carry != m_Overflow)
                {
                    return std::nullopt;
                }
                const Op& accumulator = m_Block.Ops[wide.Operands[0]];
                WideMatch found{ .Operation = WideOperation::Multiply, .Signed = accumulator.Code == Opcode::SignExtend };
                const Opcode extension = found.Signed ? Opcode::SignExtend : Opcode::ZeroExtend;
                if (accumulator.Code != extension || !original(accumulator.Operands[0], slots::EAX) || !source(wide.Operands[1], extension, found))
                {
                    return std::nullopt;
                }
                // EDX the high half.
                const Op& shifted = m_Block.Ops[m_Block.Ops[m_High].Operands[0]];
                if (shifted.Code != Opcode::ShiftRight || shifted.Operands[0] != product || !bil::isConstant(m_Block, shifted.Operands[1], 32))
                {
                    return std::nullopt;
                }
                // Signed: the product is not the low half extended; unsigned: the high half
                // is not zero.
                const Op& overflow = m_Block.Ops[m_Carry];
                if (overflow.Code != Opcode::NotEqual)
                {
                    return std::nullopt;
                }
                if (found.Signed)
                {
                    const Op& extended = m_Block.Ops[overflow.Operands[0]];
                    if (extended.Code != Opcode::SignExtend || extended.Operands[0] != m_Low || overflow.Operands[1] != product)
                    {
                        return std::nullopt;
                    }
                }
                else if (overflow.Operands[0] != m_High || !bil::isConstant(m_Block, overflow.Operands[1], 0))
                {
                    return std::nullopt;
                }
                return found;
            }

            // EDX:EAX by the source: the quotient into EAX, the remainder into EDX, and the
            // #DE fault where the quotient does not fit in 32 bits.
            std::optional<WideMatch> divide(std::uint32_t quotient)
            {
                const Op& divide = m_Block.Ops[quotient];
                const Op& remainder = m_Block.Ops[m_Block.Ops[m_High].Operands[0]];
                WideMatch found{ .Operation = WideOperation::Divide, .Signed = divide.Code == Opcode::DivSigned };
                const Opcode remainderCode = found.Signed ? Opcode::RemSigned : Opcode::RemUnsigned;
                if ((divide.Code != Opcode::DivUnsigned && !found.Signed) || divide.DataType != Type::I64 || remainder.Code != remainderCode || m_Fault == Nothing || m_Carry != Nothing || m_Overflow != Nothing)
                {
                    return std::nullopt;
                }
                if (remainder.Operands[0] != divide.Operands[0] || remainder.Operands[1] != divide.Operands[1] || !dividend(divide.Operands[0]))
                {
                    return std::nullopt;
                }
                const Opcode extension = found.Signed ? Opcode::SignExtend : Opcode::ZeroExtend;
                if (!source(divide.Operands[1], extension, found))
                {
                    return std::nullopt;
                }
                const Op& fault = m_Block.Ops[m_Fault];
                const Op& differs = m_Block.Ops[fault.Operands[0]];
                if (static_cast<FaultKind>(fault.Immediate) != FaultKind::Arithmetic || differs.Code != Opcode::NotEqual || differs.Operands[1] != quotient)
                {
                    return std::nullopt;
                }
                const Op& fits = m_Block.Ops[differs.Operands[0]];
                if (fits.Code != extension || fits.Operands[0] != m_Low)
                {
                    return std::nullopt;
                }
                return found;
            }

            // The source operand: a guest register, or the block's one load, extended to 64
            // bits.
            bool source(std::uint32_t value, Opcode extension, WideMatch& found) const noexcept
            {
                const Op& extended = m_Block.Ops[value];
                const std::uint32_t read = extended.Operands[0];
                const Op& state = m_Block.Ops[read];
                if (extended.Code != extension || state.DataType != Type::I32)
                {
                    return false;
                }
                if (state.Code == Opcode::Load)
                {
                    found.Address = state.Operands[0];
                    return read == m_Load;
                }
                if (m_Load != Nothing || state.Code != Opcode::GetState || state.Immediate > slots::EDI || !original(read, static_cast<std::uint32_t>(state.Immediate)))
                {
                    return false;
                }
                found.Source = static_cast<std::uint32_t>(state.Immediate);
                return true;
            }

            // The fault, then CF and OF, EAX and EDX set, before the terminator, and only
            // values besides.
            bool collect()
            {
                const std::uint32_t last = static_cast<std::uint32_t>(m_Block.Ops.size() - 1);
                for (std::uint32_t i = 0; i < last; i++)
                {
                    const Op& op = m_Block.Ops[i];
                    switch (op.Code)
                    {
                    case Opcode::FaultIf:
                        if (m_Fault != Nothing || m_FirstSet != Nothing)
                        {
                            return false;
                        }
                        m_Fault = i;
                        break;
                    case Opcode::SetState:
                        if (!set(static_cast<std::uint32_t>(op.Immediate), op.Operands[0]))
                        {
                            return false;
                        }
                        m_FirstSet = m_FirstSet == Nothing ? i : m_FirstSet;
                        break;
                    case Opcode::Load:
                        // The source's, before anything is set.
                        if (m_Load != Nothing || m_FirstSet != Nothing)
                        {
                            return false;
                        }
                        m_Load = i;
                        break;
                    default:
                        if (!bil::OpcodeTable[static_cast<std::size_t>(op.Code)].HasResult || op.Code == Opcode::AtomicRMW || op.Code == Opcode::CmpXchg)
                        {
                            return false;
                        }
                        break;
                    }
                }
                return true;
            }

            bool set(std::uint32_t slot, std::uint32_t value) noexcept
            {
                std::uint32_t* written = nullptr;
                switch (slot)
                {
                case slots::EAX:
                    written = &m_Low;
                    break;
                case slots::EDX:
                    written = &m_High;
                    break;
                case slots::CF:
                    written = &m_Carry;
                    break;
                case slots::OF:
                    written = &m_Overflow;
                    break;
                default:
                    return false;
                }
                if (*written != Nothing)
                {
                    return false;
                }
                *written = value;
                return true;
            }

            // A read of slot before the instruction writes anything.
            bool original(std::uint32_t value, std::uint32_t slot) const noexcept
            {
                const Op& op = m_Block.Ops[value];
                return op.Code == Opcode::GetState && op.Immediate == slot && (m_FirstSet == Nothing || value < m_FirstSet);
            }

            // EDX:EAX, zero-extended to 64 bits.
            bool dividend(std::uint32_t value) const noexcept
            {
                const Op& both = m_Block.Ops[value];
                if (both.Code != Opcode::Or)
                {
                    return false;
                }
                const Op& high = m_Block.Ops[both.Operands[0]];
                const Op& low = m_Block.Ops[both.Operands[1]];
                if (high.Code != Opcode::ShiftLeft || !bil::isConstant(m_Block, high.Operands[1], 32) || low.Code != Opcode::ZeroExtend)
                {
                    return false;
                }
                const Op& highExtended = m_Block.Ops[high.Operands[0]];
                return highExtended.Code == Opcode::ZeroExtend && original(highExtended.Operands[0], slots::EDX) && original(low.Operands[0], slots::EAX);
            }

            const bil::Block& m_Block;
            Address m_Next;
            std::uint32_t m_Fault = Nothing;
            std::uint32_t m_Low = Nothing;
            std::uint32_t m_High = Nothing;
            std::uint32_t m_Carry = Nothing;
            std::uint32_t m_Overflow = Nothing;
            std::uint32_t m_FirstSet = Nothing;
            std::uint32_t m_Load = Nothing;
        };
    }

    std::optional<WideMatch> matchWide(const bil::Block& block, Address next)
    {
        return Matcher(block, next).match();
    }
}

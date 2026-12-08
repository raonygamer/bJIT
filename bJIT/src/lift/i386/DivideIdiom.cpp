#include "lift/i386/DivideIdiom.hpp"

#include "bil/FlagIdiom.hpp"
#include "lift/i386/TitleLayout.hpp"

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

            std::optional<DivideMatch> match()
            {
                if (m_Block.Ops.empty() || !collect())
                {
                    return std::nullopt;
                }
                const Op& terminator = m_Block.Ops.back();
                if (terminator.Code != Opcode::Jump || terminator.Immediate != m_Next || m_Fault == Nothing || m_Quotient == Nothing || m_Remainder == Nothing)
                {
                    return std::nullopt;
                }
                // EAX the quotient's low half, EDX the remainder's, of the same operands.
                const Op& quotientLow = m_Block.Ops[m_Quotient];
                const Op& remainderLow = m_Block.Ops[m_Remainder];
                if (quotientLow.Code != Opcode::Truncate || quotientLow.DataType != Type::I32 || remainderLow.Code != Opcode::Truncate || remainderLow.DataType != Type::I32)
                {
                    return std::nullopt;
                }
                const std::uint32_t quotient = quotientLow.Operands[0];
                const Op& divide = m_Block.Ops[quotient];
                const Op& remainder = m_Block.Ops[remainderLow.Operands[0]];
                DivideMatch found;
                found.Signed = divide.Code == Opcode::DivSigned;
                const Opcode remainderCode = found.Signed ? Opcode::RemSigned : Opcode::RemUnsigned;
                if ((divide.Code != Opcode::DivUnsigned && !found.Signed) || divide.DataType != Type::I64 || remainder.Code != remainderCode)
                {
                    return std::nullopt;
                }
                if (remainder.Operands[0] != divide.Operands[0] || remainder.Operands[1] != divide.Operands[1] || !dividend(divide.Operands[0]))
                {
                    return std::nullopt;
                }
                const Opcode extension = found.Signed ? Opcode::SignExtend : Opcode::ZeroExtend;
                const Op& divisor = m_Block.Ops[divide.Operands[1]];
                const std::uint32_t source = divisor.Operands[0];
                const Op& read = m_Block.Ops[source];
                if (divisor.Code != extension || read.Code != Opcode::GetState || read.DataType != Type::I32 || read.Immediate > slots::EDI || !original(source, static_cast<std::uint32_t>(read.Immediate)))
                {
                    return std::nullopt;
                }
                found.Divisor = static_cast<std::uint32_t>(read.Immediate);
                // The #DE fault where the quotient does not fit in 32 bits.
                const Op& fault = m_Block.Ops[m_Fault];
                const Op& differs = m_Block.Ops[fault.Operands[0]];
                if (static_cast<FaultKind>(fault.Immediate) != FaultKind::Arithmetic || differs.Code != Opcode::NotEqual || differs.Operands[1] != quotient)
                {
                    return std::nullopt;
                }
                const Op& fits = m_Block.Ops[differs.Operands[0]];
                if (fits.Code != extension || fits.Operands[0] != m_Quotient)
                {
                    return std::nullopt;
                }
                return found;
            }

        private:
            // The fault, then EAX and EDX set, before the terminator, and only values besides.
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
                    case Opcode::SetState: {
                        const auto slot = static_cast<std::uint32_t>(op.Immediate);
                        std::uint32_t& set = slot == slots::EAX ? m_Quotient : m_Remainder;
                        if ((slot != slots::EAX && slot != slots::EDX) || set != Nothing)
                        {
                            return false;
                        }
                        set = op.Operands[0];
                        m_FirstSet = m_FirstSet == Nothing ? i : m_FirstSet;
                        break;
                    }
                    default:
                        if (!bil::OpcodeTable[static_cast<std::size_t>(op.Code)].HasResult || op.Code == Opcode::Load || op.Code == Opcode::AtomicRMW || op.Code == Opcode::CmpXchg)
                        {
                            return false;
                        }
                        break;
                    }
                }
                return true;
            }

            // A read of slot before the instruction writes it.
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
            std::uint32_t m_Quotient = Nothing;
            std::uint32_t m_Remainder = Nothing;
            std::uint32_t m_FirstSet = Nothing;
        };
    }

    std::optional<DivideMatch> matchDivide(const bil::Block& block, Address next)
    {
        return Matcher(block, next).match();
    }
}

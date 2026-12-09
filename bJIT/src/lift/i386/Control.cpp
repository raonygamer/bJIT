#include "lift/i386/GuestLayout.hpp"
#include "lift/i386/Lifter.hpp"

#include "execute/ThreadContext.hpp"

#include <utility>

// Branches, calls and returns, the stack, and RDTSC.
namespace bjit::lift
{
    using bil::Opcode;
    using bil::Type;
    using bil::Value;

    namespace
    {
        // The flag slots, by their bits in EFLAGS.
        constexpr std::pair<std::uint32_t, std::uint32_t> FlagBitTable[] = { { slots::CF, 0 }, { slots::PF, 2 }, { slots::AF, 4 }, { slots::ZF, 6 }, { slots::SF, 7 }, { slots::DF, 10 }, { slots::OF, 11 } };

        // What PUSHFD pushes besides the slots: bit 1, always set, and IF.
        constexpr std::uint32_t FixedEFLAGS = 0x202;
    }

    std::optional<Address> Lifter::branchTarget() const
    {
        ZyanU64 target = 0;
        if (operand(0).type != ZYDIS_OPERAND_TYPE_IMMEDIATE || !ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(&instruction(), &operand(0), address(), &target)))
        {
            return std::nullopt;
        }
        return static_cast<Address>(target);
    }

    Outcome Lifter::conditionalBranch()
    {
        const std::optional<Address> target = branchTarget();
        if (!target)
        {
            return unsupported();
        }
        Value taken;
        switch (instruction().mnemonic)
        {
        case ZYDIS_MNEMONIC_JECXZ:
            taken = b().compare(Opcode::Equal, b().getState(slots::ECX), constant(32, 0));
            break;
        case ZYDIS_MNEMONIC_LOOP:
        case ZYDIS_MNEMONIC_LOOPE:
        case ZYDIS_MNEMONIC_LOOPNE: {
            // LOOP leaves the flags alone.
            const Value remaining = b().binary(Opcode::Sub, b().getState(slots::ECX), constant(32, 1));
            b().setState(slots::ECX, remaining);
            taken = b().compare(Opcode::NotEqual, remaining, constant(32, 0));
            if (instruction().mnemonic == ZYDIS_MNEMONIC_LOOPE)
            {
                taken = b().binary(Opcode::And, taken, flag(slots::ZF));
            }
            else if (instruction().mnemonic == ZYDIS_MNEMONIC_LOOPNE)
            {
                taken = b().binary(Opcode::And, taken, b().unary(Opcode::Not, flag(slots::ZF)));
            }
            break;
        }
        case ZYDIS_MNEMONIC_JCXZ:
            return unsupported();
        default:
            // Jcc encodes its condition in the low opcode bits.
            taken = condition(instruction().opcode & 0x0F);
            break;
        }
        b().branch(taken, *target, next());
        return Outcome::EndBlock;
    }

    Outcome Lifter::jump()
    {
        if (const std::optional<Address> target = branchTarget())
        {
            b().jump(*target);
        }
        else
        {
            b().indirect(readOperand(0));
        }
        return Outcome::EndBlock;
    }

    Outcome Lifter::call()
    {
        if (const std::optional<Address> target = branchTarget())
        {
            push(constant(32, next()));
            b().call(*target, next());
            return Outcome::EndBlock;
        }
        // The target is read before the push, which may change what it is read through.
        const Value target = readOperand(0);
        push(constant(32, next()));
        b().callIndirect(target, next());
        return Outcome::EndBlock;
    }

    Outcome Lifter::ret()
    {
        const Value target = pop(32);
        if (instruction().operand_count_visible != 0 && operand(0).type == ZYDIS_OPERAND_TYPE_IMMEDIATE && operand(0).imm.value.u != 0)
        {
            b().setState(slots::ESP, b().binary(Opcode::Add, b().getState(slots::ESP), constant(32, operand(0).imm.value.u & 0xFFFF)));
        }
        b().returnTo(target);
        return Outcome::EndBlock;
    }

    Outcome Lifter::pushOperand()
    {
        // The value is read first: PUSH ESP pushes ESP as it was.
        push(readOperand(0, instruction().operand_width));
        return Outcome::Continue;
    }

    Outcome Lifter::popOperand()
    {
        // The destination is reached after ESP moves: POP [ESP] writes where ESP then is.
        const Value value = pop(instruction().operand_width);
        write(place(operand(0)), value);
        return Outcome::Continue;
    }

    Outcome Lifter::pushFlags()
    {
        Value flags = constant(32, FixedEFLAGS);
        for (const auto& [slot, position] : FlagBitTable)
        {
            flags = b().binary(Opcode::Or, flags, b().binary(Opcode::ShiftLeft, fromBit(flag(slot), 32), constant(32, position)));
        }
        push(truncate(flags, instruction().operand_width));
        return Outcome::Continue;
    }

    Outcome Lifter::popFlags()
    {
        if (instruction().operand_width != 32)
        {
            return unsupported();
        }
        const Value flags = pop(32);
        for (const auto& [slot, position] : FlagBitTable)
        {
            setFlag(slot, bit(flags, position));
        }
        return Outcome::Continue;
    }

    Outcome Lifter::pushAll()
    {
        // EAX, ECX, EDX, EBX, ESP as it was, EBP, ESI, EDI, from the top down.
        if (instruction().operand_width != 32)
        {
            return unsupported();
        }
        const Value top = b().getState(slots::ESP);
        for (std::uint32_t i = 0; i < 8; i++)
        {
            const Value at = b().binary(Opcode::Sub, top, constant(32, (i + 1) * 4));
            b().store(at, i == slots::ESP ? top : b().getState(i), bil::Ordering::Local);
        }
        b().setState(slots::ESP, b().binary(Opcode::Sub, top, constant(32, 32)));
        return Outcome::Continue;
    }

    Outcome Lifter::popAll()
    {
        // The other way round, past the ESP that PUSHAD stored.
        if (instruction().operand_width != 32)
        {
            return unsupported();
        }
        const Value top = b().getState(slots::ESP);
        for (std::uint32_t i = 0; i < 8; i++)
        {
            if (i != slots::ESP)
            {
                const Value at = b().binary(Opcode::Add, top, constant(32, (7 - i) * 4));
                b().setState(i, b().load(Type::I32, at, bil::Ordering::Local));
            }
        }
        b().setState(slots::ESP, b().binary(Opcode::Add, top, constant(32, 32)));
        return Outcome::Continue;
    }

    Outcome Lifter::leave()
    {
        const Value frame = b().getState(slots::EBP);
        b().setState(slots::EBP, b().load(Type::I32, frame, bil::Ordering::Local));
        b().setState(slots::ESP, b().binary(Opcode::Add, frame, constant(32, 4)));
        return Outcome::Continue;
    }

    Outcome Lifter::readTimeStampCounter()
    {
        // The dispatcher keeps the counter at the Xbox CPU's rate, and goes on past it.
        b().setState(slots::Service, constant(32, static_cast<std::uint32_t>(ServiceRequest::ReadTimeStampCounter)));
        b().exit(next());
        return Outcome::EndBlock;
    }
}

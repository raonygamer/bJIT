#include "lift/i386/GuestLayout.hpp"
#include "lift/i386/Lifter.hpp"

#include <bit>

// MOVS, STOS, LODS, CMPS and SCAS. A repeated MOVS or STOS is one copy or fill of ECX
// elements, after which ESI and EDI have moved past them and ECX is zero. Any other repeated
// one is one element per pass: its block skips it where ECX is zero, moves one element, and
// goes on at itself while ECX and, for CMPS and SCAS, ZF say to repeat.
namespace bjit::lift
{
    using bil::Opcode;
    using bil::Type;
    using bil::Value;

    Outcome Lifter::string()
    {
        const ZydisMnemonic mnemonic = instruction().mnemonic;
        const std::uint32_t width = instruction().operand_width;
        const auto repeat = instruction().attributes & (ZYDIS_ATTRIB_HAS_REP | ZYDIS_ATTRIB_HAS_REPE | ZYDIS_ATTRIB_HAS_REPNE);
        // ESI's segment may be overridden, to FS; EDI's is ES, flat. Where the source's
        // is flat too, its address is ESI's alone.
        bool overridden = false;
        for (std::uint8_t i = 0; i < instruction().operand_count; i++)
        {
            const ZydisDecodedOperand& memory = operand(i);
            overridden = overridden || (memory.type == ZYDIS_OPERAND_TYPE_MEMORY && memory.mem.base == ZYDIS_REGISTER_ESI && memory.mem.segment == ZYDIS_REGISTER_FS);
        }
        const auto sourceAddress = [&]
        {
            const Value index = b().getState(slots::ESI);
            return overridden ? b().binary(Opcode::Add, index, b().getState(slots::KPCR)) : index;
        };
        const bool moves = mnemonic == ZYDIS_MNEMONIC_MOVSB || mnemonic == ZYDIS_MNEMONIC_MOVSW || mnemonic == ZYDIS_MNEMONIC_MOVSD;
        const bool fills = mnemonic == ZYDIS_MNEMONIC_STOSB || mnemonic == ZYDIS_MNEMONIC_STOSW || mnemonic == ZYDIS_MNEMONIC_STOSD;
        if (repeat != 0 && (moves || fills))
        {
            // The count downward where DF is set; truncated, it is what ESI and EDI move by
            // in elements.
            const Value wide = b().convert(Opcode::ZeroExtend, Type::I64, b().getState(slots::ECX));
            const Value count = b().select(b().getState(slots::DF), b().unary(Opcode::Neg, wide), wide);
            if (moves)
            {
                b().copyMemory(typeOfWidth(width), b().getState(slots::EDI), sourceAddress(), count, bil::Ordering::Shared);
            }
            else
            {
                b().fillMemory(b().getState(slots::EDI), readPart(slots::EAX, width), count, bil::Ordering::Shared);
            }
            const Value moved = b().binary(Opcode::ShiftLeft, b().convert(Opcode::Truncate, Type::I32, count), constant(32, std::countr_zero(width / 8)));
            if (moves)
            {
                b().setState(slots::ESI, b().binary(Opcode::Add, b().getState(slots::ESI), moved));
            }
            b().setState(slots::EDI, b().binary(Opcode::Add, b().getState(slots::EDI), moved));
            b().setState(slots::ECX, constant(32, 0));
            return Outcome::Continue;
        }
        if (repeat != 0)
        {
            b().exitIf(b().compare(Opcode::Equal, b().getState(slots::ECX), constant(32, 0)), next());
        }
        const Value step = b().select(b().getState(slots::DF), constant(32, -static_cast<std::int64_t>(width / 8)), constant(32, width / 8));
        const auto advance = [&](std::uint32_t slot)
        {
            b().setState(slot, b().binary(Opcode::Add, b().getState(slot), step));
        };
        const auto sourceElement = [&]
        {
            return b().load(typeOfWidth(width), sourceAddress(), bil::Ordering::Shared);
        };
        const auto compare = [&](Value left, Value right)
        {
            setFlagsOf(bil::FlagsKind::Sub, { left, right });
        };
        bool compares = false;
        switch (mnemonic)
        {
        case ZYDIS_MNEMONIC_MOVSB:
        case ZYDIS_MNEMONIC_MOVSW:
        case ZYDIS_MNEMONIC_MOVSD:
            b().store(b().getState(slots::EDI), sourceElement(), bil::Ordering::Shared);
            advance(slots::ESI);
            advance(slots::EDI);
            break;
        case ZYDIS_MNEMONIC_STOSB:
        case ZYDIS_MNEMONIC_STOSW:
        case ZYDIS_MNEMONIC_STOSD:
            b().store(b().getState(slots::EDI), readPart(slots::EAX, width), bil::Ordering::Shared);
            advance(slots::EDI);
            break;
        case ZYDIS_MNEMONIC_LODSB:
        case ZYDIS_MNEMONIC_LODSW:
        case ZYDIS_MNEMONIC_LODSD:
            writePart(slots::EAX, sourceElement());
            advance(slots::ESI);
            break;
        case ZYDIS_MNEMONIC_CMPSB:
        case ZYDIS_MNEMONIC_CMPSW:
        case ZYDIS_MNEMONIC_CMPSD: {
            const Value left = sourceElement();
            compare(left, b().load(typeOfWidth(width), b().getState(slots::EDI), bil::Ordering::Shared));
            advance(slots::ESI);
            advance(slots::EDI);
            compares = true;
            break;
        }
        case ZYDIS_MNEMONIC_SCASB:
        case ZYDIS_MNEMONIC_SCASW:
        case ZYDIS_MNEMONIC_SCASD:
            compare(readPart(slots::EAX, width), b().load(typeOfWidth(width), b().getState(slots::EDI), bil::Ordering::Shared));
            advance(slots::EDI);
            compares = true;
            break;
        default:
            return unsupported();
        }
        if (repeat == 0)
        {
            return Outcome::Continue;
        }
        const Value remaining = b().binary(Opcode::Sub, b().getState(slots::ECX), constant(32, 1));
        b().setState(slots::ECX, remaining);
        Value again = b().compare(Opcode::NotEqual, remaining, constant(32, 0));
        if (compares && (repeat & ZYDIS_ATTRIB_HAS_REPE) != 0)
        {
            again = b().binary(Opcode::And, again, condition(4));
        }
        else if (compares && (repeat & ZYDIS_ATTRIB_HAS_REPNE) != 0)
        {
            again = b().binary(Opcode::And, again, condition(5));
        }
        b().branch(again, address(), next());
        return Outcome::EndBlock;
    }
}

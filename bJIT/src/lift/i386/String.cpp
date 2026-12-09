#include "lift/i386/GuestLayout.hpp"
#include "lift/i386/Lifter.hpp"

// MOVS, STOS, LODS, CMPS and SCAS. A repeated one is one element per pass: its block skips
// it where ECX is zero, moves one element, and goes on at itself while ECX and, for CMPS and
// SCAS, ZF say to repeat.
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
        if (repeat != 0)
        {
            b().exitIf(b().compare(Opcode::Equal, b().getState(slots::ECX), constant(32, 0)), next());
        }
        // ESI's segment may be overridden; EDI's is ES, flat.
        Value sourceBase = constant(32, 0);
        for (std::uint8_t i = 0; i < instruction().operand_count; i++)
        {
            const ZydisDecodedOperand& memory = operand(i);
            if (memory.type == ZYDIS_OPERAND_TYPE_MEMORY && memory.mem.base == ZYDIS_REGISTER_ESI && memory.mem.segment == ZYDIS_REGISTER_FS)
            {
                sourceBase = b().getState(slots::KPCR);
            }
        }
        const Value step = b().select(flag(slots::DF), constant(32, -static_cast<std::int64_t>(width / 8)), constant(32, width / 8));
        const auto advance = [&](std::uint32_t slot)
        {
            b().setState(slot, b().binary(Opcode::Add, b().getState(slot), step));
        };
        const auto sourceElement = [&]
        {
            return b().load(typeOfWidth(width), b().binary(Opcode::Add, b().getState(slots::ESI), sourceBase), bil::Ordering::Shared);
        };
        const auto compare = [&](Value left, Value right)
        {
            const Value none = b().constant(Type::I1, 0);
            setFlag(slots::CF, b().flag(Opcode::SubBorrow, left, right, none));
            setFlag(slots::OF, b().flag(Opcode::SubOverflow, left, right, none));
            const Value result = b().binary(Opcode::Sub, left, right);
            setAdjustFlag(left, right, result);
            setResultFlags(result);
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
            again = b().binary(Opcode::And, again, flag(slots::ZF));
        }
        else if (compares && (repeat & ZYDIS_ATTRIB_HAS_REPNE) != 0)
        {
            again = b().binary(Opcode::And, again, b().unary(Opcode::Not, flag(slots::ZF)));
        }
        b().branch(again, address(), next());
        return Outcome::EndBlock;
    }
}

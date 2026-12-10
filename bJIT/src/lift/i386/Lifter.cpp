#include "lift/i386/Lifter.hpp"

#include "lift/i386/GuestLayout.hpp"

#include <bit>

namespace bjit::lift
{
    using bil::Opcode;
    using bil::Type;
    using bil::Value;

    namespace
    {
        // A guest general register as a ZydisRegister names it: its slot, and the bits of it
        // the name covers.
        struct RegisterPart
        {
            std::uint32_t Slot;
            std::uint32_t Shift;
            std::uint32_t Width;
        };

        std::optional<RegisterPart> registerPart(ZydisRegister reg)
        {
            const auto id = static_cast<std::uint32_t>(ZydisRegisterGetId(reg));
            switch (ZydisRegisterGetClass(reg))
            {
            case ZYDIS_REGCLASS_GPR32:
                return RegisterPart{ id, 0, 32 };
            case ZYDIS_REGCLASS_GPR16:
                return RegisterPart{ id, 0, 16 };
            case ZYDIS_REGCLASS_GPR8:
                // AH to BH are the second bytes of EAX to EBX.
                return id < 4 ? RegisterPart{ id, 0, 8 } : RegisterPart{ id - 4, 8, 8 };
            default:
                return std::nullopt;
            }
        }

        // The x87, XMM and MMX registers, which their own instructions name.
        bool isStateRegister(ZydisRegister reg)
        {
            const ZydisRegisterClass kind = ZydisRegisterGetClass(reg);
            return kind == ZYDIS_REGCLASS_X87 || kind == ZYDIS_REGCLASS_XMM || kind == ZYDIS_REGCLASS_MMX;
        }

        bool isGPR32(ZydisRegister reg)
        {
            return ZydisRegisterGetClass(reg) == ZYDIS_REGCLASS_GPR32;
        }
    }

    bil::Type typeOfWidth(std::uint32_t width)
    {
        switch (width)
        {
        case 1:
            return Type::I1;
        case 8:
            return Type::I8;
        case 16:
            return Type::I16;
        case 64:
            return Type::I64;
        default:
            return Type::I32;
        }
    }

    std::uint32_t Lifter::lift(std::span<const DecodedInstruction> instructions, std::span<const RuleRun> rules)
    {
        for (std::uint32_t i = 0; i < instructions.size(); i++)
        {
            m_Decoded = &instructions[i];
            m_Builder.setSource(address());
            if (i == 0)
            {
                m_Block.Start = address();
            }
            if (m_Decoded->barrier())
            {
                b().barrier();
            }
            while (!rules.empty() && rules.front().Index < i)
            {
                rules = rules.subspan(1);
            }
            if (!rules.empty() && rules.front().Index == i)
            {
                const RuleRun& run = rules.front();
                if (const std::optional<Outcome> outcome = liftRule(instructions, run))
                {
                    i += run.Count - 1;
                    if (*outcome == Outcome::EndBlock)
                    {
                        return i + 1;
                    }
                    continue;
                }
                m_Decoded = &instructions[i];
                m_Builder.setSource(address());
            }
            if (liftInstruction(*m_Decoded) == Outcome::EndBlock)
            {
                return i + 1;
            }
        }
        b().jump(instructions.empty() ? m_Block.Start : instructions.back().next());
        return static_cast<std::uint32_t>(instructions.size());
    }

    void Lifter::undecodable(Address address)
    {
        m_Block.Start = address;
        m_Builder.setSource(address);
        b().stop(StopReason::UndecodableInstruction);
    }

    Outcome Lifter::unsupported()
    {
        b().stop(StopReason::UnsupportedInstruction);
        return Outcome::EndBlock;
    }

    bool Lifter::operandsSupported() const
    {
        if (instruction().address_width != 32)
        {
            return false;
        }
        for (std::uint8_t i = 0; i < instruction().operand_count; i++)
        {
            const ZydisDecodedOperand& operand = m_Decoded->Operands[i];
            const bool visible = i < instruction().operand_count_visible;
            switch (operand.type)
            {
            case ZYDIS_OPERAND_TYPE_REGISTER:
                if (visible && !registerPart(operand.reg.value) && !isStateRegister(operand.reg.value))
                {
                    return false;
                }
                break;
            case ZYDIS_OPERAND_TYPE_MEMORY: {
                const ZydisRegister segment = operand.mem.segment;
                if (segment == ZYDIS_REGISTER_GS || (segment == ZYDIS_REGISTER_FS && !visible))
                {
                    return false;
                }
                if ((operand.mem.base != ZYDIS_REGISTER_NONE && !isGPR32(operand.mem.base)) || (operand.mem.index != ZYDIS_REGISTER_NONE && !isGPR32(operand.mem.index)))
                {
                    return false;
                }
                break;
            }
            case ZYDIS_OPERAND_TYPE_IMMEDIATE:
                break;
            default:
                if (visible)
                {
                    return false;
                }
                break;
            }
        }
        return true;
    }

    Outcome Lifter::liftInstruction(const DecodedInstruction& decoded)
    {
        const ZydisDecodedInstruction& instruction = decoded.Instruction;
        // Guests run at ring 0 and write back the CPU's caches before a device reads what
        // they wrote, but the host's memory is already what any reader sees.
        if (instruction.mnemonic == ZYDIS_MNEMONIC_WBINVD)
        {
            return Outcome::Continue;
        }
        if (instruction.mnemonic == ZYDIS_MNEMONIC_RDTSC)
        {
            return readTimeStampCounter();
        }
        if ((instruction.attributes & ZYDIS_ATTRIB_IS_PRIVILEGED) != 0 || instruction.meta.branch_type == ZYDIS_BRANCH_TYPE_FAR || !operandsSupported())
        {
            return unsupported();
        }
        // By category: FISTTP's extension is SSE3.
        if (instruction.meta.category == ZYDIS_CATEGORY_X87_ALU || instruction.meta.isa_ext == ZYDIS_ISA_EXT_X87)
        {
            return x87();
        }
        switch (instruction.meta.category)
        {
        case ZYDIS_CATEGORY_COND_BR:
            return conditionalBranch();
        case ZYDIS_CATEGORY_UNCOND_BR:
            return jump();
        case ZYDIS_CATEGORY_CALL:
            return call();
        case ZYDIS_CATEGORY_RET:
            return ret();
        case ZYDIS_CATEGORY_SETCC:
            return setCondition();
        case ZYDIS_CATEGORY_CMOV:
            return conditionalMove();
        case ZYDIS_CATEGORY_STRINGOP:
            return string();
        case ZYDIS_CATEGORY_INTERRUPT:
        case ZYDIS_CATEGORY_SYSCALL:
        case ZYDIS_CATEGORY_SYSTEM:
            return unsupported();
        default:
            break;
        }
        switch (instruction.mnemonic)
        {
        case ZYDIS_MNEMONIC_NOP:
        case ZYDIS_MNEMONIC_ENDBR32:
        case ZYDIS_MNEMONIC_PAUSE:
        case ZYDIS_MNEMONIC_PREFETCHNTA:
        case ZYDIS_MNEMONIC_PREFETCHT0:
        case ZYDIS_MNEMONIC_PREFETCHT1:
        case ZYDIS_MNEMONIC_PREFETCHT2:
        case ZYDIS_MNEMONIC_PREFETCHW:
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_LFENCE:
        case ZYDIS_MNEMONIC_SFENCE:
        case ZYDIS_MNEMONIC_MFENCE:
            b().fence();
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_MOV:
            return move();
        case ZYDIS_MNEMONIC_MOVZX:
        case ZYDIS_MNEMONIC_MOVSX:
            return extend();
        case ZYDIS_MNEMONIC_LEA:
            return loadAddress();
        case ZYDIS_MNEMONIC_XCHG:
            return exchange();
        case ZYDIS_MNEMONIC_ADD:
        case ZYDIS_MNEMONIC_OR:
        case ZYDIS_MNEMONIC_ADC:
        case ZYDIS_MNEMONIC_SBB:
        case ZYDIS_MNEMONIC_AND:
        case ZYDIS_MNEMONIC_SUB:
        case ZYDIS_MNEMONIC_XOR:
        case ZYDIS_MNEMONIC_CMP:
        case ZYDIS_MNEMONIC_TEST:
            return binary();
        case ZYDIS_MNEMONIC_INC:
        case ZYDIS_MNEMONIC_DEC:
            return increment();
        case ZYDIS_MNEMONIC_NEG:
            return negate();
        case ZYDIS_MNEMONIC_NOT:
            return complement();
        case ZYDIS_MNEMONIC_SHL:
        case ZYDIS_MNEMONIC_SHR:
        case ZYDIS_MNEMONIC_SAR:
            return shift();
        case ZYDIS_MNEMONIC_ROL:
        case ZYDIS_MNEMONIC_ROR:
            return rotate();
        case ZYDIS_MNEMONIC_RCL:
        case ZYDIS_MNEMONIC_RCR:
            return rotateThroughCarry();
        case ZYDIS_MNEMONIC_SHLD:
        case ZYDIS_MNEMONIC_SHRD:
            return doubleShift();
        case ZYDIS_MNEMONIC_IMUL:
            return instruction.operand_count_visible == 1 ? widen(true) : multiply();
        case ZYDIS_MNEMONIC_MUL:
            return widen(false);
        case ZYDIS_MNEMONIC_DIV:
            return divide(false);
        case ZYDIS_MNEMONIC_IDIV:
            return divide(true);
        case ZYDIS_MNEMONIC_XADD:
            return exchangeAdd();
        case ZYDIS_MNEMONIC_CMPXCHG:
            return compareExchange();
        case ZYDIS_MNEMONIC_BT:
        case ZYDIS_MNEMONIC_BTS:
        case ZYDIS_MNEMONIC_BTR:
        case ZYDIS_MNEMONIC_BTC:
            return bitTest();
        case ZYDIS_MNEMONIC_BSF:
        case ZYDIS_MNEMONIC_BSR:
            return bitScan();
        case ZYDIS_MNEMONIC_BSWAP:
            return byteSwap();
        case ZYDIS_MNEMONIC_CBW:
        case ZYDIS_MNEMONIC_CWDE:
        case ZYDIS_MNEMONIC_CWD:
        case ZYDIS_MNEMONIC_CDQ:
            return convertAccumulator();
        case ZYDIS_MNEMONIC_XLAT:
            return translateByte();
        case ZYDIS_MNEMONIC_LAHF:
            return loadFlags();
        case ZYDIS_MNEMONIC_SAHF:
            return storeFlags();
        case ZYDIS_MNEMONIC_CLC:
        case ZYDIS_MNEMONIC_STC:
        case ZYDIS_MNEMONIC_CMC:
            return carryFlag();
        case ZYDIS_MNEMONIC_CLD:
        case ZYDIS_MNEMONIC_STD:
            return directionFlag();
        case ZYDIS_MNEMONIC_PUSH:
            return pushOperand();
        case ZYDIS_MNEMONIC_POP:
            return popOperand();
        case ZYDIS_MNEMONIC_PUSHFD:
            return pushFlags();
        case ZYDIS_MNEMONIC_POPFD:
            return popFlags();
        case ZYDIS_MNEMONIC_PUSHAD:
            return pushAll();
        case ZYDIS_MNEMONIC_POPAD:
            return popAll();
        case ZYDIS_MNEMONIC_LEAVE:
            return leave();
        default:
            return vector();
        }
    }

    Value Lifter::constant(std::uint32_t width, std::uint64_t value)
    {
        const std::uint64_t mask = width >= 64 ? ~std::uint64_t{ 0 } : (std::uint64_t{ 1 } << width) - 1;
        return b().constant(typeOfWidth(width), value & mask);
    }

    std::uint32_t Lifter::widthOf(Value value) const
    {
        return bil::bitWidth(m_Block.typeOf(value));
    }

    Value Lifter::zeroExtend(Value value, std::uint32_t width)
    {
        return widthOf(value) == width ? value : b().convert(Opcode::ZeroExtend, typeOfWidth(width), value);
    }

    Value Lifter::signExtend(Value value, std::uint32_t width)
    {
        return widthOf(value) == width ? value : b().convert(Opcode::SignExtend, typeOfWidth(width), value);
    }

    Value Lifter::truncate(Value value, std::uint32_t width)
    {
        return widthOf(value) == width ? value : b().convert(Opcode::Truncate, typeOfWidth(width), value);
    }

    Value Lifter::bit(Value value, std::uint32_t index)
    {
        return b().extract(Type::I1, value, index, 1);
    }

    Value Lifter::fromBit(Value bit, std::uint32_t width)
    {
        return zeroExtend(bit, width);
    }

    Value Lifter::readPart(std::uint32_t slot, std::uint32_t width)
    {
        const Value value = b().getState(slot);
        return width == 32 ? value : b().extract(typeOfWidth(width), value, 0, width);
    }

    void Lifter::writePart(std::uint32_t slot, Value value)
    {
        const std::uint32_t width = widthOf(value);
        b().setState(slot, width == 32 ? value : b().insert(b().getState(slot), value, 0, width));
    }

    Value Lifter::readRegister(ZydisRegister reg)
    {
        const RegisterPart part = *registerPart(reg);
        const Value value = b().getState(part.Slot);
        return part.Width == 32 ? value : b().extract(typeOfWidth(part.Width), value, part.Shift, part.Width);
    }

    void Lifter::writeRegister(ZydisRegister reg, Value value)
    {
        const RegisterPart part = *registerPart(reg);
        if (part.Width == 32)
        {
            b().setState(part.Slot, value);
            return;
        }
        b().setState(part.Slot, b().insert(b().getState(part.Slot), value, part.Shift, part.Width));
    }

    Value Lifter::flags()
    {
        return b().getState(slots::Status);
    }

    void Lifter::setFlags(Value flags)
    {
        b().setState(slots::Status, flags);
    }

    void Lifter::setFlagsOf(bil::FlagsKind kind, std::initializer_list<Value> data)
    {
        const bool before = bil::definitionOf(kind).TakesFlags;
        setFlags(b().flagsOf(kind, data, before ? std::optional<Value>(flags()) : std::nullopt));
    }

    Value Lifter::flagOf(bil::Flag flag)
    {
        return b().flagBit(flags(), flag);
    }

    void Lifter::setStatusBit(std::uint32_t slot, Value value)
    {
        b().setState(slot, value);
    }

    void Lifter::setStatusBit(std::uint32_t slot, bool value)
    {
        b().setState(slot, b().constant(Type::I1, value ? 1 : 0));
    }

    Value Lifter::withFlags(Value base, std::initializer_list<std::pair<bil::Flag, Value>> replaced)
    {
        Value bits = b().emit(Opcode::FlagsBits, Type::I32, { base });
        for (const auto& [flag, value] : replaced)
        {
            bits = b().insert(bits, b().convert(Opcode::ZeroExtend, Type::I32, value), static_cast<std::uint32_t>(flag), 1);
        }
        return b().emit(Opcode::FlagsFrom, Type::Flags, { bits });
    }

    void Lifter::replaceFlags(std::initializer_list<std::pair<bil::Flag, Value>> replaced)
    {
        setFlags(withFlags(flags(), replaced));
    }

    void Lifter::setFlagsUnlessZero(Value count, Value flags)
    {
        const bil::Operation& operation = m_Block.Operations[count.Index];
        if (operation.Code == Opcode::Const)
        {
            if (operation.Immediate != 0)
            {
                setFlags(flags);
            }
            return;
        }
        setFlags(b().select(b().compare(Opcode::Equal, count, constant(32, 0)), this->flags(), flags));
    }

    Value Lifter::address(const ZydisDecodedOperand& operand)
    {
        std::optional<Value> sum;
        if (operand.mem.base != ZYDIS_REGISTER_NONE)
        {
            sum = readRegister(operand.mem.base);
        }
        if (operand.mem.index != ZYDIS_REGISTER_NONE)
        {
            Value index = readRegister(operand.mem.index);
            if (operand.mem.scale > 1)
            {
                index = b().binary(Opcode::ShiftLeft, index, constant(32, std::countr_zero(static_cast<unsigned>(operand.mem.scale))));
            }
            sum = sum ? b().binary(Opcode::Add, *sum, index) : index;
        }
        const auto displacement = static_cast<std::uint32_t>(operand.mem.disp.value);
        if (!sum || displacement != 0)
        {
            const Value offset = constant(32, displacement);
            sum = sum ? b().binary(Opcode::Add, *sum, offset) : offset;
        }
        if (operand.mem.segment == ZYDIS_REGISTER_FS && operand.mem.type != ZYDIS_MEMOP_TYPE_AGEN)
        {
            sum = b().binary(Opcode::Add, *sum, b().getState(slots::KPCR));
        }
        return *sum;
    }

    std::uint32_t Lifter::facts(const ZydisDecodedOperand& operand)
    {
        return operand.mem.base == ZYDIS_REGISTER_ESP && operand.mem.segment != ZYDIS_REGISTER_FS ? bil::ThroughStackPointer : 0u;
    }

    bil::Ordering Lifter::ordering(const ZydisDecodedOperand& operand)
    {
        // The guest's own stack and frames, which other threads do not share.
        const bool local = operand.mem.segment != ZYDIS_REGISTER_FS && (operand.mem.base == ZYDIS_REGISTER_ESP || operand.mem.base == ZYDIS_REGISTER_EBP);
        return local ? bil::Ordering::Local : bil::Ordering::Shared;
    }

    Lifter::Place Lifter::place(const ZydisDecodedOperand& operand)
    {
        if (operand.type == ZYDIS_OPERAND_TYPE_MEMORY)
        {
            return { &operand, address(operand) };
        }
        return { &operand, std::nullopt };
    }

    Value Lifter::read(const Place& place, std::uint32_t width)
    {
        const ZydisDecodedOperand& operand = *place.Operand;
        switch (operand.type)
        {
        case ZYDIS_OPERAND_TYPE_REGISTER:
            return readRegister(operand.reg.value);
        case ZYDIS_OPERAND_TYPE_MEMORY:
            return b().load(typeOfWidth(width != 0 ? width : operand.size), *place.Address, ordering(operand));
        default:
            // Zydis gives immediates sign-extended to 64 bits where they are signed.
            return constant(width != 0 ? width : operand.size, operand.imm.value.u);
        }
    }

    void Lifter::write(const Place& place, Value value)
    {
        const ZydisDecodedOperand& operand = *place.Operand;
        if (operand.type == ZYDIS_OPERAND_TYPE_REGISTER)
        {
            writeRegister(operand.reg.value, value);
            return;
        }
        b().store(*place.Address, value, ordering(operand), facts(operand));
    }

    Value Lifter::readOperand(std::uint32_t index, std::uint32_t width)
    {
        return read(place(operand(index)), width);
    }

    Value Lifter::condition(std::uint32_t code)
    {
        return b().condition(code, flags());
    }

    void Lifter::push(Value value)
    {
        const Value top = b().binary(Opcode::Sub, b().getState(slots::ESP), constant(32, widthOf(value) / 8));
        b().store(top, value, bil::Ordering::Local, bil::ThroughStackPointer);
        b().setState(slots::ESP, top);
    }

    Value Lifter::pop(std::uint32_t width)
    {
        const Value top = b().getState(slots::ESP);
        const Value value = b().load(typeOfWidth(width), top, bil::Ordering::Local);
        b().setState(slots::ESP, b().binary(Opcode::Add, top, constant(32, width / 8)));
        return value;
    }
}

#include "lift/i386/GuestLayout.hpp"
#include "lift/i386/Lifter.hpp"

// SSE and MMX, the Pentium III's: XMM registers are v128 slots, f32 lanes, and MMX ones i64
// slots, kept apart from the x87 registers, worked on as the low half of a v128 whose high
// half is zero. Scalar arithmetic rounds in MXCSR, as its rounding control, DAZ and FTZ
// say; packed arithmetic rounds to nearest. MXCSR's rounding control is followed where
// results become integers, by CVTSS2SI and CVTPS2PI.
namespace bjit::lift
{
    using bil::LaneFormat;
    using bil::Opcode;
    using bil::Type;
    using bil::Value;

    namespace
    {
        bool isXMM(ZydisRegister reg)
        {
            return reg >= ZYDIS_REGISTER_XMM0 && reg <= ZYDIS_REGISTER_XMM7;
        }

        bool isMM(ZydisRegister reg)
        {
            return reg >= ZYDIS_REGISTER_MM0 && reg <= ZYDIS_REGISTER_MM7;
        }

        bool isRegister(const ZydisDecodedOperand& operand)
        {
            return operand.type == ZYDIS_OPERAND_TYPE_REGISTER;
        }

        // SHUFPS's order as VShuffle's: lanes 0 and 1 from the destination, 2 and 3 from
        // the source.
        std::uint64_t shufflePairs(std::uint32_t order)
        {
            std::uint64_t lanes = 0;
            for (std::uint32_t i = 0; i < 4; i++)
            {
                const std::uint64_t from = ((order >> (i * 2)) & 3) + (i >= 2 ? 4 : 0);
                lanes |= from << (i * 4);
            }
            return lanes;
        }

        // PSHUFW's order as VShuffle's, of the first four of eight i16 lanes; the other
        // four, which PSHUFW leaves out, stay where they are, as SSE2's PSHUFLW keeps them.
        std::uint64_t shuffleWords(std::uint32_t order)
        {
            std::uint64_t lanes = 0;
            for (std::uint32_t i = 0; i < 4; i++)
            {
                lanes |= std::uint64_t{ (order >> (i * 2)) & 3 } << (i * 4);
                lanes |= std::uint64_t{ i + 4 } << ((i + 4) * 4);
            }
            return lanes;
        }
    }

    Value Lifter::readXMM(ZydisRegister reg)
    {
        return b().getState(slots::XMM + static_cast<std::uint32_t>(reg - ZYDIS_REGISTER_XMM0));
    }

    void Lifter::writeXMM(ZydisRegister reg, Value value)
    {
        b().setState(slots::XMM + static_cast<std::uint32_t>(reg - ZYDIS_REGISTER_XMM0), value);
    }

    Value Lifter::readMM(ZydisRegister reg)
    {
        return b().getState(slots::MM + static_cast<std::uint32_t>(reg - ZYDIS_REGISTER_MM0));
    }

    void Lifter::writeMM(ZydisRegister reg, Value value)
    {
        b().setState(slots::MM + static_cast<std::uint32_t>(reg - ZYDIS_REGISTER_MM0), value);
    }

    void Lifter::enterMMX()
    {
        syncTop();
        b().setState(slots::FPUTop, constant(32, 0));
        fillTop();
        b().holdState(slots::FPR, 8);
    }

    Value Lifter::toVector(Value quadword)
    {
        return b().vector(Opcode::InsertLane, LaneFormat::I64x2, { b().constant(Type::V128, 0), quadword }, 0);
    }

    Value Lifter::lowHalf(Value vector)
    {
        return b().vector(Opcode::ExtractLane, LaneFormat::I64x2, { vector }, 0);
    }

    Value Lifter::quadwordOperand(const ZydisDecodedOperand& operand)
    {
        if (isRegister(operand))
        {
            return isMM(operand.reg.value) ? readMM(operand.reg.value) : lowHalf(readXMM(operand.reg.value));
        }
        return b().load(Type::I64, address(operand), ordering(operand));
    }

    Value Lifter::vectorOperand(const ZydisDecodedOperand& operand, std::uint32_t bytes)
    {
        if (isRegister(operand))
        {
            return isXMM(operand.reg.value) ? readXMM(operand.reg.value) : toVector(readMM(operand.reg.value));
        }
        const Value at = address(operand);
        switch (bytes)
        {
        case 4:
            return b().vector(Opcode::InsertLane, LaneFormat::I32x4, { b().constant(Type::V128, 0), b().load(Type::I32, at, ordering(operand)) }, 0);
        case 8:
            return toVector(b().load(Type::I64, at, ordering(operand)));
        default:
            return b().load(Type::V128, at, ordering(operand));
        }
    }

    Value Lifter::floatOperand(const ZydisDecodedOperand& operand)
    {
        if (isRegister(operand))
        {
            return b().vector(Opcode::ExtractLane, LaneFormat::F32x4, { readXMM(operand.reg.value) }, 0);
        }
        return b().load(Type::F32, address(operand), ordering(operand));
    }

    Value Lifter::vectorRoundingMode()
    {
        // RC, MXCSR's bits 13 and 14, in FRound's order.
        return b().extract(Type::I32, b().getState(slots::MXCSR), 13, 2);
    }

    Outcome Lifter::vector()
    {
        const ZydisMnemonic mnemonic = instruction().mnemonic;
        const ZydisDecodedOperand& first = operand(0);
        const ZydisDecodedOperand& second = operand(1);
        for (std::uint8_t i = 0; i < instruction().operand_count_visible; i++)
        {
            if (isRegister(operand(i)) && isMM(operand(i).reg.value))
            {
                enterMMX();
                break;
            }
        }
        const auto order = [&]
        {
            return static_cast<std::uint32_t>(operand(2).imm.value.u);
        };
        const auto lane0 = [&](Value vector)
        {
            return b().vector(Opcode::ExtractLane, LaneFormat::F32x4, { vector }, 0);
        };
        // The low lane of the destination becomes value; the others stay.
        const auto setLane0 = [&](Value value)
        {
            const Value d = readXMM(first.reg.value);
            const LaneFormat lanes = m_Block.typeOf(value) == Type::F32 ? LaneFormat::F32x4 : LaneFormat::I32x4;
            writeXMM(first.reg.value, b().vector(Opcode::InsertLane, lanes, { d, value }, 0));
        };

        // dest operation= source, lane by lane.
        const auto packed = [&](Opcode code, LaneFormat lanes)
        {
            writeXMM(first.reg.value, b().vector(code, lanes, { readXMM(first.reg.value), vectorOperand(second, 16) }));
        };
        // The low lane of dest operation= source; arithmetic that rounds, in MXCSR.
        const auto scalar = [&](Opcode code)
        {
            setLane0(b().binary(code, lane0(readXMM(first.reg.value)), floatOperand(second)));
        };
        const auto scalarRounded = [&](Opcode code)
        {
            setLane0(b().emit(code, Type::F32, { lane0(readXMM(first.reg.value)), floatOperand(second), b().getState(slots::MXCSR) }));
        };
        const auto scalarUnary = [&](Opcode code)
        {
            setLane0(b().unary(code, floatOperand(second)));
        };
        // dest operation= source, a lane at a time, each rounded in MXCSR.
        const auto packedRounded = [&](Opcode code)
        {
            writeXMM(first.reg.value, b().emit(code, Type::V128, { readXMM(first.reg.value), vectorOperand(second, 16), b().getState(slots::MXCSR) }));
        };
        const auto packedUnary = [&](Opcode code)
        {
            writeXMM(first.reg.value, b().vector(code, LaneFormat::F32x4, { vectorOperand(second, 16) }));
        };
        // MMX: dest operation= source, in the low half.
        const auto mmx = [&](Opcode code, LaneFormat lanes)
        {
            const Value result = b().vector(code, lanes, { toVector(readMM(first.reg.value)), vectorOperand(second, 8) });
            writeMM(first.reg.value, lowHalf(result));
        };
        // PUNPCKH: the low halves' interleaving's high half is that of their high halves.
        const auto unpackHigh = [&](LaneFormat lanes)
        {
            const Value result = b().vector(Opcode::VUnpackLow, lanes, { toVector(readMM(first.reg.value)), vectorOperand(second, 8) });
            writeMM(first.reg.value, b().vector(Opcode::ExtractLane, LaneFormat::I64x2, { result }, 1));
        };
        // PACKSSWB, PACKUSWB and PACKSSDW: dest's lanes then source's, narrowed.
        const auto pack = [&](Opcode code, LaneFormat lanes)
        {
            const Value joined = b().vector(Opcode::InsertLane, LaneFormat::I64x2, { toVector(readMM(first.reg.value)), quadwordOperand(second) }, 1);
            writeMM(first.reg.value, lowHalf(b().vector(code, lanes, { joined, joined })));
        };
        // PSLL, PSRL and PSRA: by an immediate, or by the 64-bit count in a register or
        // memory.
        const auto shift = [&](Opcode code, LaneFormat lanes)
        {
            const Value count = second.type == ZYDIS_OPERAND_TYPE_IMMEDIATE ? constant(64, second.imm.value.u & 0xFF) : quadwordOperand(second);
            writeMM(first.reg.value, lowHalf(b().vector(code, lanes, { toVector(readMM(first.reg.value)), count })));
        };
        // CVTPS2PI and CVTTPS2PI: two singles to two doublewords, rounded as MXCSR says or
        // truncated.
        const auto toIntegers = [&](bool truncate)
        {
            const Value mode = truncate ? constant(32, 3) : vectorRoundingMode();
            writeMM(first.reg.value, lowHalf(b().vector(Opcode::VFloatToInt, LaneFormat::F32x4, { vectorOperand(second, 8), mode })));
        };
        // CVTSS2SI and CVTTSS2SI.
        const auto toInteger = [&](bool truncate)
        {
            Value value = floatOperand(second);
            if (!truncate)
            {
                value = b().emit(Opcode::FRound, Type::F32, { value, vectorRoundingMode() });
            }
            writeRegister(first.reg.value, b().emit(Opcode::FloatToInt, Type::I32, { value }));
        };
        // MOVAPS and the others, and MOVQ: register to register, load or store.
        const auto move = [&](Type type)
        {
            const bool xmm = type == Type::V128;
            if (isRegister(first) && isRegister(second))
            {
                xmm ? writeXMM(first.reg.value, readXMM(second.reg.value)) : writeMM(first.reg.value, readMM(second.reg.value));
            }
            else if (isRegister(first))
            {
                const Value value = b().load(type, address(second), ordering(second));
                xmm ? writeXMM(first.reg.value, value) : writeMM(first.reg.value, value);
            }
            else
            {
                b().store(address(first), xmm ? readXMM(second.reg.value) : readMM(second.reg.value), ordering(first), facts(first));
            }
        };
        // MOVLPS and MOVHPS: the low or high quadword, from or to memory.
        const auto moveHalf = [&](std::uint32_t half)
        {
            if (isRegister(first))
            {
                const Value value = b().load(Type::I64, address(second), ordering(second));
                writeXMM(first.reg.value, b().vector(Opcode::InsertLane, LaneFormat::I64x2, { readXMM(first.reg.value), value }, half));
            }
            else
            {
                b().store(address(first), b().vector(Opcode::ExtractLane, LaneFormat::I64x2, { readXMM(second.reg.value) }, half), ordering(first), facts(first));
            }
        };

        switch (mnemonic)
        {
        case ZYDIS_MNEMONIC_EMMS:
            b().holdState(slots::FPR, 0);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_LDMXCSR:
            b().setState(slots::MXCSR, b().load(Type::I32, address(first), ordering(first)));
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_STMXCSR:
            b().store(address(first), b().getState(slots::MXCSR), ordering(first), facts(first));
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_MOVSS:
            // A load zeroes the rest of the register.
            if (isRegister(first) && isRegister(second))
            {
                setLane0(lane0(readXMM(second.reg.value)));
            }
            else if (isRegister(first))
            {
                writeXMM(first.reg.value, vectorOperand(second, 4));
            }
            else
            {
                b().store(address(first), lane0(readXMM(second.reg.value)), ordering(first), facts(first));
            }
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_MOVAPS:
        case ZYDIS_MNEMONIC_MOVUPS:
        case ZYDIS_MNEMONIC_MOVNTPS:
            move(Type::V128);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_MOVQ:
        case ZYDIS_MNEMONIC_MOVNTQ:
            if (!isMM(isRegister(first) ? first.reg.value : second.reg.value))
            {
                return unsupported();
            }
            move(Type::I64);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_MOVD:
            if (isRegister(first) && isMM(first.reg.value))
            {
                writeMM(first.reg.value, zeroExtend(readOperand(1, 32), 64));
                return Outcome::Continue;
            }
            if (isRegister(second) && isMM(second.reg.value))
            {
                write(place(first), truncate(readMM(second.reg.value), 32));
                return Outcome::Continue;
            }
            return unsupported();
        case ZYDIS_MNEMONIC_MOVLPS:
            moveHalf(0);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_MOVHPS:
            moveHalf(1);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_MOVLHPS:
        case ZYDIS_MNEMONIC_MOVHLPS: {
            const bool high = mnemonic == ZYDIS_MNEMONIC_MOVLHPS;
            const Value part = b().vector(Opcode::ExtractLane, LaneFormat::I64x2, { readXMM(second.reg.value) }, high ? 0 : 1);
            writeXMM(first.reg.value, b().vector(Opcode::InsertLane, LaneFormat::I64x2, { readXMM(first.reg.value), part }, high ? 1 : 0));
            return Outcome::Continue;
        }
        case ZYDIS_MNEMONIC_MOVMSKPS:
            writeRegister(first.reg.value, b().vector(Opcode::SignMask, LaneFormat::F32x4, { readXMM(second.reg.value) }));
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_ADDSS:
            scalarRounded(Opcode::FAdd);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_SUBSS:
            scalarRounded(Opcode::FSub);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_MULSS:
            scalarRounded(Opcode::FMul);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_DIVSS:
            scalarRounded(Opcode::FDiv);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_MINSS:
            scalar(Opcode::FMin);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_MAXSS:
            scalar(Opcode::FMax);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_SQRTSS:
            setLane0(b().emit(Opcode::FSqrt, Type::F32, { floatOperand(second), b().getState(slots::MXCSR) }));
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_RCPSS:
            scalarUnary(Opcode::FRecip);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_RSQRTSS:
            scalarUnary(Opcode::FRSqrt);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_ADDPS:
            packedRounded(Opcode::VFAdd);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_SUBPS:
            packedRounded(Opcode::VFSub);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_MULPS:
            packedRounded(Opcode::VFMul);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_DIVPS:
            packedRounded(Opcode::VFDiv);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_MINPS:
            packed(Opcode::VMin, LaneFormat::F32x4);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_MAXPS:
            packed(Opcode::VMax, LaneFormat::F32x4);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_SQRTPS:
            writeXMM(first.reg.value, b().emit(Opcode::VFSqrt, Type::V128, { vectorOperand(second, 16), b().getState(slots::MXCSR) }));
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_RCPPS:
            packedUnary(Opcode::VRecip);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_RSQRTPS:
            packedUnary(Opcode::VRSqrt);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_CMPPS:
            writeXMM(first.reg.value, b().vector(Opcode::VFCmp, LaneFormat::F32x4, { readXMM(first.reg.value), vectorOperand(second, 16) }, order() & 7));
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_CMPSS: {
            const Value mask = b().vector(Opcode::VFCmp, LaneFormat::F32x4, { readXMM(first.reg.value), vectorOperand(second, 4) }, order() & 7);
            setLane0(b().vector(Opcode::ExtractLane, LaneFormat::I32x4, { mask }, 0));
            return Outcome::Continue;
        }
        case ZYDIS_MNEMONIC_ANDPS:
            packed(Opcode::VAnd, LaneFormat::I32x4);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_ORPS:
            packed(Opcode::VOr, LaneFormat::I32x4);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_XORPS:
            packed(Opcode::VXor, LaneFormat::I32x4);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_ANDNPS:
            packed(Opcode::VAndNot, LaneFormat::I32x4);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_UNPCKLPS:
            packed(Opcode::VUnpackLow, LaneFormat::F32x4);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_UNPCKHPS:
            packed(Opcode::VUnpackHigh, LaneFormat::F32x4);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_SHUFPS:
            writeXMM(first.reg.value, b().vector(Opcode::VShuffle, LaneFormat::F32x4, { readXMM(first.reg.value), vectorOperand(second, 16) }, shufflePairs(order())));
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_COMISS:
        case ZYDIS_MNEMONIC_UCOMISS:
            setFlagsOf(bil::FlagsKind::FloatCompare, { lane0(readXMM(first.reg.value)), floatOperand(second) });
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_CVTSI2SS:
            setLane0(b().emit(Opcode::IntToFloat, Type::F32, { readOperand(1, 32), vectorRoundingMode() }));
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_CVTTSS2SI:
            toInteger(true);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_CVTSS2SI:
            toInteger(false);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_CVTPI2PS: {
            const Value converted = b().vector(Opcode::VIntToFloat, LaneFormat::I32x4, { vectorOperand(second, 8), vectorRoundingMode() });
            writeXMM(first.reg.value, b().vector(Opcode::InsertLane, LaneFormat::I64x2, { readXMM(first.reg.value), lowHalf(converted) }, 0));
            return Outcome::Continue;
        }
        case ZYDIS_MNEMONIC_CVTPS2PI:
            toIntegers(false);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_CVTTPS2PI:
            toIntegers(true);
            return Outcome::Continue;

        case ZYDIS_MNEMONIC_PADDB:
            mmx(Opcode::VAdd, LaneFormat::I8x16);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PADDW:
            mmx(Opcode::VAdd, LaneFormat::I16x8);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PADDD:
            mmx(Opcode::VAdd, LaneFormat::I32x4);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PADDQ:
            mmx(Opcode::VAdd, LaneFormat::I64x2);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PADDSB:
            mmx(Opcode::VAddSaturate, LaneFormat::I8x16);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PADDSW:
            mmx(Opcode::VAddSaturate, LaneFormat::I16x8);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PADDUSB:
            mmx(Opcode::VAddSaturateUnsigned, LaneFormat::I8x16);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PADDUSW:
            mmx(Opcode::VAddSaturateUnsigned, LaneFormat::I16x8);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PSUBB:
            mmx(Opcode::VSub, LaneFormat::I8x16);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PSUBW:
            mmx(Opcode::VSub, LaneFormat::I16x8);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PSUBD:
            mmx(Opcode::VSub, LaneFormat::I32x4);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PSUBQ:
            mmx(Opcode::VSub, LaneFormat::I64x2);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PSUBSB:
            mmx(Opcode::VSubSaturate, LaneFormat::I8x16);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PSUBSW:
            mmx(Opcode::VSubSaturate, LaneFormat::I16x8);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PSUBUSB:
            mmx(Opcode::VSubSaturateUnsigned, LaneFormat::I8x16);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PSUBUSW:
            mmx(Opcode::VSubSaturateUnsigned, LaneFormat::I16x8);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PMULLW:
            mmx(Opcode::VMul, LaneFormat::I16x8);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PMULHW:
            mmx(Opcode::VMulHigh, LaneFormat::I16x8);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PMULHUW:
            mmx(Opcode::VMulHighUnsigned, LaneFormat::I16x8);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PMADDWD:
            mmx(Opcode::VMulAddPairs, LaneFormat::I16x8);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PSADBW:
            mmx(Opcode::VSumAbsoluteDifferences, LaneFormat::I8x16);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PAVGB:
            mmx(Opcode::VAverageUnsigned, LaneFormat::I8x16);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PAVGW:
            mmx(Opcode::VAverageUnsigned, LaneFormat::I16x8);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PMAXUB:
            mmx(Opcode::VMaxUnsigned, LaneFormat::I8x16);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PMINUB:
            mmx(Opcode::VMinUnsigned, LaneFormat::I8x16);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PMAXSW:
            mmx(Opcode::VMax, LaneFormat::I16x8);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PMINSW:
            mmx(Opcode::VMin, LaneFormat::I16x8);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PCMPEQB:
            mmx(Opcode::VCmpEqual, LaneFormat::I8x16);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PCMPEQW:
            mmx(Opcode::VCmpEqual, LaneFormat::I16x8);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PCMPEQD:
            mmx(Opcode::VCmpEqual, LaneFormat::I32x4);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PCMPGTB:
            mmx(Opcode::VCmpGreater, LaneFormat::I8x16);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PCMPGTW:
            mmx(Opcode::VCmpGreater, LaneFormat::I16x8);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PCMPGTD:
            mmx(Opcode::VCmpGreater, LaneFormat::I32x4);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PAND:
            mmx(Opcode::VAnd, LaneFormat::I64x2);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_POR:
            mmx(Opcode::VOr, LaneFormat::I64x2);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PXOR:
            mmx(Opcode::VXor, LaneFormat::I64x2);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PANDN:
            mmx(Opcode::VAndNot, LaneFormat::I64x2);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PUNPCKLBW:
            mmx(Opcode::VUnpackLow, LaneFormat::I8x16);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PUNPCKLWD:
            mmx(Opcode::VUnpackLow, LaneFormat::I16x8);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PUNPCKLDQ:
            mmx(Opcode::VUnpackLow, LaneFormat::I32x4);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PUNPCKHBW:
            unpackHigh(LaneFormat::I8x16);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PUNPCKHWD:
            unpackHigh(LaneFormat::I16x8);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PUNPCKHDQ:
            unpackHigh(LaneFormat::I32x4);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PACKSSWB:
            pack(Opcode::VPackSigned, LaneFormat::I16x8);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PACKUSWB:
            pack(Opcode::VPackUnsigned, LaneFormat::I16x8);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PACKSSDW:
            pack(Opcode::VPackSigned, LaneFormat::I32x4);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PSLLW:
            shift(Opcode::VShiftLeft, LaneFormat::I16x8);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PSLLD:
            shift(Opcode::VShiftLeft, LaneFormat::I32x4);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PSLLQ:
            shift(Opcode::VShiftLeft, LaneFormat::I64x2);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PSRLW:
            shift(Opcode::VShiftRight, LaneFormat::I16x8);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PSRLD:
            shift(Opcode::VShiftRight, LaneFormat::I32x4);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PSRLQ:
            shift(Opcode::VShiftRight, LaneFormat::I64x2);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PSRAW:
            shift(Opcode::VShiftRightArithmetic, LaneFormat::I16x8);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PSRAD:
            shift(Opcode::VShiftRightArithmetic, LaneFormat::I32x4);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_PSHUFW: {
            const Value source = vectorOperand(second, 8);
            writeMM(first.reg.value, lowHalf(b().vector(Opcode::VShuffle, LaneFormat::I16x8, { source, source }, shuffleWords(order()))));
            return Outcome::Continue;
        }
        case ZYDIS_MNEMONIC_PEXTRW: {
            const Value word = b().vector(Opcode::ExtractLane, LaneFormat::I16x8, { toVector(readMM(second.reg.value)) }, order() & 3);
            writeRegister(first.reg.value, zeroExtend(word, 32));
            return Outcome::Continue;
        }
        case ZYDIS_MNEMONIC_PINSRW: {
            const Value word = isRegister(second) ? truncate(readRegister(second.reg.value), 16) : b().load(Type::I16, address(second), ordering(second));
            const Value result = b().vector(Opcode::InsertLane, LaneFormat::I16x8, { toVector(readMM(first.reg.value)), word }, order() & 3);
            writeMM(first.reg.value, lowHalf(result));
            return Outcome::Continue;
        }
        default:
            return unsupported();
        }
    }
}

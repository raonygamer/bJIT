#include "lower/amd64/BlockSelector.hpp"

#include "bil/FlagIdiom.hpp"
#include "execute/ThreadContext.hpp"
#include "lift/i386/GuestLayout.hpp"
#include "lift/i386/StringIdiom.hpp"
#include "lift/i386/X87Constant.hpp"
#include "lower/amd64/StringForm.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <optional>
#include <vector>

namespace bjit::lower::amd64
{
    namespace
    {
        using namespace asmjit;
        using bil::FlagIdiom;
        using bil::FlagMatch;
        using bil::Opcode;
        using bil::Operation;
        using bil::Type;
        using Kind = MachineInstruction::Kind;
        namespace slots = lift::slots;

        constexpr std::uint32_t Nothing = 0xFFFFFFFF;
        // A slot's value where the region began, which a copy took from its home.
        constexpr std::uint32_t AtEntry = 0xFFFFFFFE;
        constexpr std::uint32_t RegisterCount = 8;

        // The host register each guest register is kept in, by slot.
        constexpr std::uint8_t HomeTable[RegisterCount] = { 0, 1, 2, 3, 9, 5, 6, 7 };

        // The guest's XMM registers, each in the host's of its number: from bit 16 of a
        // RegisterMask.
        constexpr std::uint32_t VectorCount = 8;
        constexpr std::uint32_t FirstVectorHost = 16;
        constexpr RegisterMask AllVectorHomes = 0xFFu << FirstVectorHost;

        constexpr RegisterMask AllHomes = 0b1110'1111u | (1u << 9) | AllVectorHomes;

        // What an instruction run as it is may write besides the homes of the guest
        // registers it writes: R8, R11 to R14, and XMM8 to XMM15.
        constexpr RegisterMask GenericLoweringScratch = (1u << 8) | (1u << 11) | (1u << 12) | (1u << 13) | (1u << 14) | 0xFF00'0000u;

        // The status flags, as selection tracks them, and their slots.
        constexpr std::uint32_t FlagCount = 6;
        constexpr std::uint32_t FlagSlotTable[FlagCount] = { slots::CF, slots::PF, slots::AF, slots::ZF, slots::SF, slots::OF };

        enum : std::uint32_t
        {
            Carry,
            Parity,
            Adjust,
            Zero,
            Sign,
            Overflow
        };

        constexpr std::uint8_t AllFlags = 0x3F;

        // The flags' bits in EFLAGS, and DF's.
        constexpr std::uint32_t FlagBitTable[] = { 0, 2, 4, 6, 7, 11 };
        constexpr std::uint32_t DirectionBit = 10;

        constexpr std::uint8_t bitOf(std::uint32_t flag)
        {
            return static_cast<std::uint8_t>(1u << flag);
        }

        // The condition code that holds where a flag is set, or none for AF.
        constexpr std::optional<x86::CondCode> FlagConditionTable[FlagCount] = { x86::CondCode::kC, x86::CondCode::kP, std::nullopt, x86::CondCode::kZ, x86::CondCode::kS, x86::CondCode::kO };

        std::optional<std::uint32_t> flagOfSlot(std::uint32_t slot)
        {
            for (std::uint32_t flag = 0; flag < FlagCount; flag++)
            {
                if (FlagSlotTable[flag] == slot)
                {
                    return flag;
                }
            }
            return std::nullopt;
        }

        bool isRegisterSlot(std::uint32_t slot)
        {
            return slot < RegisterCount;
        }

        bool isVectorSlot(std::uint32_t slot)
        {
            return slot >= slots::XMM && slot < slots::XMM + VectorCount;
        }

        // The host register a guest register or XMM register is kept in, by its bit.
        std::uint8_t homeOf(std::uint32_t slot)
        {
            return isVectorSlot(slot) ? static_cast<std::uint8_t>(FirstVectorHost + slot - slots::XMM) : HomeTable[slot];
        }

        // The values XMM registers hold: whole vectors, and singles in their low lane.
        bool isVectorType(Type type)
        {
            return type == Type::V128 || type == Type::F32;
        }

        bool isFloatRegisterSlot(std::uint32_t slot)
        {
            return slot >= slots::FPR && slot < slots::FPR + RegisterCount;
        }

        // C0 to C3, bits of FPUStatus, where lowered code keeps them (see
        // execute/amd64/FloatState.hpp).
        bool isConditionSlot(std::uint32_t slot)
        {
            return slot >= slots::C0 && slot <= slots::C3;
        }

        constexpr std::uint32_t ConditionBitTable[] = { 8, 9, 10, 14 };

        // A host x87 register, as selection knows it.
        enum class X87Kind : std::uint8_t
        {
            // As the epoch found it: the guest's, tagged as the guest's was.
            Original,
            // Tagged empty.
            Empty,
            // Valid, holding a value.
            Held
        };

        struct X87Slot
        {
            X87Kind Kind = X87Kind::Original;
            std::uint32_t Value = Nothing;
            // Whether it is what the guest had at its position where the epoch began.
            bool Entry = false;
        };

        bool isMMXSlot(std::uint32_t slot)
        {
            return slot >= slots::MM && slot < slots::MM + RegisterCount;
        }

        // The x87 and MMX state: the host's x87 registers, TOP and tags, which selection
        // resolves, and the condition codes and MMX registers lowered code keeps in the
        // context.
        bool isContextSlot(std::uint32_t slot)
        {
            return slot == slots::FPUTop || slot == slots::FPUTags || isConditionSlot(slot) || isFloatRegisterSlot(slot) || isMMXSlot(slot);
        }

        // The control word and MXCSR, which are the host's.
        bool isControlSlot(std::uint32_t slot)
        {
            return slot == slots::FPUControl || slot == slots::MXCSR;
        }

        // SSE2's instructions on integer lanes, by operation and lanes: MMX's on a vector's low
        // quadword, as the lifter writes them.
        struct IntegerVectorForm
        {
            Opcode Code;
            bil::LaneFormat Lanes;
            InstId Id;
        };

        constexpr IntegerVectorForm IntegerVectorTable[] = {
            { Opcode::VAdd, bil::LaneFormat::I8x16, x86::Inst::kIdPaddb },
            { Opcode::VAdd, bil::LaneFormat::I16x8, x86::Inst::kIdPaddw },
            { Opcode::VAdd, bil::LaneFormat::I32x4, x86::Inst::kIdPaddd },
            { Opcode::VAdd, bil::LaneFormat::I64x2, x86::Inst::kIdPaddq },
            { Opcode::VAddSaturate, bil::LaneFormat::I8x16, x86::Inst::kIdPaddsb },
            { Opcode::VAddSaturate, bil::LaneFormat::I16x8, x86::Inst::kIdPaddsw },
            { Opcode::VAddSaturateUnsigned, bil::LaneFormat::I8x16, x86::Inst::kIdPaddusb },
            { Opcode::VAddSaturateUnsigned, bil::LaneFormat::I16x8, x86::Inst::kIdPaddusw },
            { Opcode::VSub, bil::LaneFormat::I8x16, x86::Inst::kIdPsubb },
            { Opcode::VSub, bil::LaneFormat::I16x8, x86::Inst::kIdPsubw },
            { Opcode::VSub, bil::LaneFormat::I32x4, x86::Inst::kIdPsubd },
            { Opcode::VSub, bil::LaneFormat::I64x2, x86::Inst::kIdPsubq },
            { Opcode::VSubSaturate, bil::LaneFormat::I8x16, x86::Inst::kIdPsubsb },
            { Opcode::VSubSaturate, bil::LaneFormat::I16x8, x86::Inst::kIdPsubsw },
            { Opcode::VSubSaturateUnsigned, bil::LaneFormat::I8x16, x86::Inst::kIdPsubusb },
            { Opcode::VSubSaturateUnsigned, bil::LaneFormat::I16x8, x86::Inst::kIdPsubusw },
            { Opcode::VMul, bil::LaneFormat::I16x8, x86::Inst::kIdPmullw },
            { Opcode::VMulHigh, bil::LaneFormat::I16x8, x86::Inst::kIdPmulhw },
            { Opcode::VMulHighUnsigned, bil::LaneFormat::I16x8, x86::Inst::kIdPmulhuw },
            { Opcode::VMulAddPairs, bil::LaneFormat::I16x8, x86::Inst::kIdPmaddwd },
            { Opcode::VSumAbsoluteDifferences, bil::LaneFormat::I8x16, x86::Inst::kIdPsadbw },
            { Opcode::VAverageUnsigned, bil::LaneFormat::I8x16, x86::Inst::kIdPavgb },
            { Opcode::VAverageUnsigned, bil::LaneFormat::I16x8, x86::Inst::kIdPavgw },
            { Opcode::VMaxUnsigned, bil::LaneFormat::I8x16, x86::Inst::kIdPmaxub },
            { Opcode::VMinUnsigned, bil::LaneFormat::I8x16, x86::Inst::kIdPminub },
            { Opcode::VMax, bil::LaneFormat::I16x8, x86::Inst::kIdPmaxsw },
            { Opcode::VMin, bil::LaneFormat::I16x8, x86::Inst::kIdPminsw },
            { Opcode::VCmpEqual, bil::LaneFormat::I8x16, x86::Inst::kIdPcmpeqb },
            { Opcode::VCmpEqual, bil::LaneFormat::I16x8, x86::Inst::kIdPcmpeqw },
            { Opcode::VCmpEqual, bil::LaneFormat::I32x4, x86::Inst::kIdPcmpeqd },
            { Opcode::VCmpGreater, bil::LaneFormat::I8x16, x86::Inst::kIdPcmpgtb },
            { Opcode::VCmpGreater, bil::LaneFormat::I16x8, x86::Inst::kIdPcmpgtw },
            { Opcode::VCmpGreater, bil::LaneFormat::I32x4, x86::Inst::kIdPcmpgtd },
            { Opcode::VPackSigned, bil::LaneFormat::I16x8, x86::Inst::kIdPacksswb },
            { Opcode::VPackUnsigned, bil::LaneFormat::I16x8, x86::Inst::kIdPackuswb },
            { Opcode::VPackSigned, bil::LaneFormat::I32x4, x86::Inst::kIdPackssdw },
            { Opcode::VUnpackLow, bil::LaneFormat::I8x16, x86::Inst::kIdPunpcklbw },
            { Opcode::VUnpackLow, bil::LaneFormat::I16x8, x86::Inst::kIdPunpcklwd },
            { Opcode::VUnpackLow, bil::LaneFormat::I32x4, x86::Inst::kIdPunpckldq },
            { Opcode::VUnpackLow, bil::LaneFormat::I64x2, x86::Inst::kIdPunpcklqdq },
            { Opcode::VUnpackHigh, bil::LaneFormat::I8x16, x86::Inst::kIdPunpckhbw },
            { Opcode::VUnpackHigh, bil::LaneFormat::I16x8, x86::Inst::kIdPunpckhwd },
            { Opcode::VUnpackHigh, bil::LaneFormat::I32x4, x86::Inst::kIdPunpckhdq },
            { Opcode::VUnpackHigh, bil::LaneFormat::I64x2, x86::Inst::kIdPunpckhqdq },
        };

        // PSLL, PSRL and PSRA: counts of the lane's width or more leave zero, or the sign,
        // as bIL's shifts do.
        constexpr IntegerVectorForm VectorShiftTable[] = {
            { Opcode::VShiftLeft, bil::LaneFormat::I16x8, x86::Inst::kIdPsllw },
            { Opcode::VShiftLeft, bil::LaneFormat::I32x4, x86::Inst::kIdPslld },
            { Opcode::VShiftLeft, bil::LaneFormat::I64x2, x86::Inst::kIdPsllq },
            { Opcode::VShiftRight, bil::LaneFormat::I16x8, x86::Inst::kIdPsrlw },
            { Opcode::VShiftRight, bil::LaneFormat::I32x4, x86::Inst::kIdPsrld },
            { Opcode::VShiftRight, bil::LaneFormat::I64x2, x86::Inst::kIdPsrlq },
            { Opcode::VShiftRightArithmetic, bil::LaneFormat::I16x8, x86::Inst::kIdPsraw },
            { Opcode::VShiftRightArithmetic, bil::LaneFormat::I32x4, x86::Inst::kIdPsrad },
        };

        // The operations the block selector has patterns for, as the lifter writes them.
        constexpr Opcode SelectableTable[] = {
            Opcode::Const,
            Opcode::GetState,
            Opcode::SetState,
            // The x87 registers'.
            Opcode::GetStateAt,
            Opcode::SetStateAt,
            Opcode::Extract,
            Opcode::Insert,
            Opcode::ShiftLeft,
            Opcode::ShiftRight,
            Opcode::ShiftRightArithmetic,
            Opcode::RotateLeft,
            Opcode::RotateRight,
            Opcode::Mul,
            Opcode::Add,
            Opcode::Sub,
            Opcode::And,
            Opcode::Or,
            Opcode::Xor,
            Opcode::Neg,
            Opcode::Not,
            Opcode::PopCount,
            Opcode::TrailingZeros,
            Opcode::LeadingZeros,
            Opcode::ByteSwap,
            Opcode::ZeroExtend,
            Opcode::SignExtend,
            Opcode::Truncate,
            Opcode::Equal,
            Opcode::NotEqual,
            Opcode::Select,
            Opcode::AddCarry,
            Opcode::AddOverflow,
            Opcode::SubBorrow,
            Opcode::SubOverflow,
            Opcode::Load,
            Opcode::Store,
            Opcode::AtomicRMW,
            Opcode::CmpXchg,
            Opcode::Barrier,
            // SSE, on XMM registers and singles.
            Opcode::ExtractLane,
            Opcode::InsertLane,
            Opcode::FAdd,
            Opcode::FSub,
            Opcode::FMul,
            Opcode::FDiv,
            Opcode::FMin,
            Opcode::FMax,
            Opcode::FSqrt,
            Opcode::FRecip,
            Opcode::FRSqrt,
            Opcode::FRound,
            Opcode::FloatToInt,
            Opcode::IntToFloat,
            // x87, on f80s.
            Opcode::FNeg,
            Opcode::FAbs,
            Opcode::FScale,
            Opcode::FConvert,
            Opcode::FSin,
            Opcode::FCos,
            Opcode::FTan,
            Opcode::FAtan2,
            Opcode::FLog2,
            Opcode::FExp2,
            Opcode::FRem,
            Opcode::FRemNearest,
            Opcode::UnpackF80,
            Opcode::PackF80Low,
            Opcode::PackF80High,
            // Singles' and f80s'.
            Opcode::FCmpEqual,
            Opcode::FCmpLess,
            Opcode::FCmpUnordered,
            Opcode::VAdd,
            Opcode::VSub,
            Opcode::VMul,
            Opcode::VDiv,
            Opcode::VMin,
            Opcode::VMax,
            Opcode::VSqrt,
            Opcode::VRecip,
            Opcode::VRSqrt,
            Opcode::VAnd,
            Opcode::VOr,
            Opcode::VXor,
            Opcode::VAndNot,
            Opcode::VUnpackLow,
            Opcode::VUnpackHigh,
            Opcode::VFCmp,
            Opcode::VShuffle,
            Opcode::SignMask,
            // Integer lanes, as SSE2's: MMX's, on a vector's low quadword.
            Opcode::VMinUnsigned,
            Opcode::VMaxUnsigned,
            Opcode::VAddSaturate,
            Opcode::VAddSaturateUnsigned,
            Opcode::VSubSaturate,
            Opcode::VSubSaturateUnsigned,
            Opcode::VMulHigh,
            Opcode::VMulHighUnsigned,
            Opcode::VAverageUnsigned,
            Opcode::VMulAddPairs,
            Opcode::VSumAbsoluteDifferences,
            Opcode::VCmpEqual,
            Opcode::VCmpGreater,
            Opcode::VPackSigned,
            Opcode::VPackUnsigned,
            Opcode::VIntToFloat,
            Opcode::VFloatToInt,
            Opcode::VShiftLeft,
            Opcode::VShiftRight,
            Opcode::VShiftRightArithmetic,
            // Only as DIV and IDIV: see divisionIn.
            Opcode::DivUnsigned,
            Opcode::DivSigned,
            Opcode::RemUnsigned,
            Opcode::RemSigned,
            Opcode::FaultIf,
            Opcode::Jump,
            Opcode::Branch,
            Opcode::Exit,
            Opcode::Indirect,
            Opcode::Call,
            Opcode::CallIndirect,
            Opcode::Return,
            Opcode::Stop,
        };

        // The operations that may compute f80s, on the host's x87.
        constexpr Opcode X87TypeTable[] = {
            Opcode::FRem,
            Opcode::FRemNearest,
            Opcode::FSin,
            Opcode::FCos,
            Opcode::FTan,
            Opcode::FAtan2,
            Opcode::FLog2,
            Opcode::FExp2,
            Opcode::UnpackF80,
            Opcode::Select,
            Opcode::Const,
            Opcode::GetState,
            Opcode::SetState,
            Opcode::GetStateAt,
            Opcode::SetStateAt,
            Opcode::FAdd,
            Opcode::FSub,
            Opcode::FMul,
            Opcode::FDiv,
            Opcode::FSqrt,
            Opcode::FNeg,
            Opcode::FAbs,
            Opcode::FScale,
            Opcode::FRound,
            Opcode::IntToFloat,
            Opcode::FConvert,
        };

        // DIV and IDIV, as Lifter::divide lifts them: of EDX:EAX or DX:AX by a doubleword or
        // a word, the quotient and remainder of or(shl(zext(High), width), zext(Low)) by
        // ext(Divisor), and of AX by a byte, of Low by ext(Divisor); and the fault where the
        // quotient does not fit, which the host's #DE is too.
        struct Division
        {
            std::uint32_t Quotient = Nothing;
            std::uint32_t Remainder = Nothing;
            std::uint32_t High = Nothing;
            std::uint32_t Low = Nothing;
            std::uint32_t Divisor = Nothing;
            // The divisor's.
            std::uint32_t Width = 32;
            bool Signed = false;
        };

        // An unsigned division or remainder of 32 or 64 bits by a constant other than zero,
        // which cannot fault: FBSTP's by ten, RCL's and RCR's count by the bits they rotate.
        bool constantDivision(const bil::Block& block, const Operation& operation)
        {
            const bool unsigned_ = operation.Code == Opcode::DivUnsigned || operation.Code == Opcode::RemUnsigned;
            const Operation& divisor = block.Operations[operation.Operands[1]];
            return unsigned_ && (operation.DataType == Type::I32 || operation.DataType == Type::I64) && divisor.Code == Opcode::Const && divisor.Immediate != 0;
        }

        // The division the operations from first up to end are, where they are one.
        std::optional<Division> divisionIn(const bil::Block& block, std::uint32_t first, std::uint32_t end)
        {
            Division division;
            std::uint32_t faults = 0;
            for (std::uint32_t i = first; i < end; i++)
            {
                const Opcode code = block.Operations[i].Code;
                if (code == Opcode::DivUnsigned || code == Opcode::DivSigned)
                {
                    if (division.Quotient != Nothing)
                    {
                        return std::nullopt;
                    }
                    division.Quotient = i;
                    division.Signed = code == Opcode::DivSigned;
                }
                else if (code == Opcode::RemUnsigned || code == Opcode::RemSigned)
                {
                    division.Remainder = i;
                }
                faults += code == Opcode::FaultIf ? 1 : 0;
            }
            if (division.Quotient == Nothing || faults != 1)
            {
                return std::nullopt;
            }
            const Operation& quotient = block.Operations[division.Quotient];
            constexpr std::pair<Type, Type> WidthTable[] = { { Type::I16, Type::I8 }, { Type::I32, Type::I16 }, { Type::I64, Type::I32 } };
            const auto narrow = std::ranges::find(WidthTable, quotient.DataType, &std::pair<Type, Type>::first);
            if (narrow == std::end(WidthTable))
            {
                return std::nullopt;
            }
            const Type part = narrow->second;
            division.Width = bil::bitWidth(part);
            const auto extendedFrom = [&](std::uint32_t value, Opcode code)
            {
                const Operation& operation = block.Operations[value];
                return operation.Code == code && block.Operations[operation.Operands[0]].DataType == part ? operation.Operands[0] : Nothing;
            };
            division.Divisor = extendedFrom(quotient.Operands[1], division.Signed ? Opcode::SignExtend : Opcode::ZeroExtend);
            const Operation& dividend = block.Operations[quotient.Operands[0]];
            if (division.Width == 8)
            {
                division.Low = quotient.Operands[0];
            }
            else if (dividend.Code == Opcode::Or)
            {
                const Operation& high = block.Operations[dividend.Operands[0]];
                if (high.Code != Opcode::ShiftLeft || !bil::isConstant(block, high.Operands[1], division.Width))
                {
                    return std::nullopt;
                }
                division.High = extendedFrom(high.Operands[0], Opcode::ZeroExtend);
                division.Low = extendedFrom(dividend.Operands[1], Opcode::ZeroExtend);
            }
            if ((division.Width != 8 && division.High == Nothing) || division.Low == Nothing || division.Divisor == Nothing)
            {
                return std::nullopt;
            }
            if (division.Remainder != Nothing)
            {
                const Operation& remainder = block.Operations[division.Remainder];
                const Opcode expected = division.Signed ? Opcode::RemSigned : Opcode::RemUnsigned;
                if (remainder.Code != expected || remainder.Operands[0] != quotient.Operands[0] || remainder.Operands[1] != quotient.Operands[1])
                {
                    return std::nullopt;
                }
            }
            return division;
        }

        // The forms of host instruction that set the flags of a guest instruction.
        enum class Form : std::uint8_t
        {
            None,
            Add,
            Sub,
            AddCarry,
            SubBorrow,
            Increment,
            Decrement,
            And,
            Or,
            Xor,
            Negate,
            // IMUL's low half, and shifts and rotates by a constant: their groups say which
            // flags they define.
            Multiply,
            ShiftLeft,
            ShiftRight,
            ShiftRightArithmetic,
            RotateLeft,
            RotateRight,
            // COMISS and UCOMISS, which set the flags alike with exceptions masked.
            FloatCompare
        };

        struct FormInfo
        {
            InstId Id;
            // The flags it sets, and those it leaves undefined.
            std::uint8_t Defined;
            std::uint8_t Undefined;
        };

        constexpr FormInfo FormTable[] = {
            { x86::Inst::kIdNone, 0, 0 },
            { x86::Inst::kIdAdd, AllFlags, 0 },
            { x86::Inst::kIdSub, AllFlags, 0 },
            { x86::Inst::kIdAdc, AllFlags, 0 },
            { x86::Inst::kIdSbb, AllFlags, 0 },
            { x86::Inst::kIdInc, AllFlags & ~bitOf(Carry), 0 },
            { x86::Inst::kIdDec, AllFlags & ~bitOf(Carry), 0 },
            { x86::Inst::kIdAnd, AllFlags & ~bitOf(Adjust), bitOf(Adjust) },
            { x86::Inst::kIdOr, AllFlags & ~bitOf(Adjust), bitOf(Adjust) },
            { x86::Inst::kIdXor, AllFlags & ~bitOf(Adjust), bitOf(Adjust) },
            { x86::Inst::kIdNeg, AllFlags, 0 },
            { x86::Inst::kIdImul, 0, 0 },
            { x86::Inst::kIdShl, 0, 0 },
            { x86::Inst::kIdShr, 0, 0 },
            { x86::Inst::kIdSar, 0, 0 },
            { x86::Inst::kIdRol, 0, 0 },
            { x86::Inst::kIdRor, 0, 0 },
            { x86::Inst::kIdComiss, AllFlags, 0 },
        };

        const FormInfo& infoOf(Form form)
        {
            return FormTable[static_cast<std::size_t>(form)];
        }

        // The flags of one guest instruction: the host instruction that sets them, what it
        // computes from, and the values the lifter wrote them with.
        struct Group
        {
            Form Kind = Form::None;
            std::uint32_t Left = Nothing;
            std::uint32_t Right = Nothing;
            std::uint32_t CarryIn = Nothing;
            std::uint32_t Result = Nothing;
            // A shift's or rotate's count.
            std::uint32_t Count = 0;
            // A shift or rotate by CL: the count, which leaves each flag as it was where it is
            // zero, and those values; Nothing for one by Count.
            std::uint32_t Counted = Nothing;
            std::array<std::uint32_t, FlagCount> Kept{ Nothing, Nothing, Nothing, Nothing, Nothing, Nothing };
            std::array<std::uint32_t, FlagCount> Written{ Nothing, Nothing, Nothing, Nothing, Nothing, Nothing };
            std::uint8_t Mask = 0;
            // The flags its host instruction sets as the guest's does, and those it leaves
            // undefined.
            std::uint8_t Defined = 0;
            std::uint8_t Undefined = 0;
            bool Emitted = false;
        };

        // What the lifter computes shifts and IMUL from, wider than their result.
        struct WideShape
        {
            Form Kind = Form::None;
            std::uint32_t Left = Nothing;
            std::uint32_t Right = Nothing;
            std::uint32_t Count = 0;
            // For SHR and SAR, the value shifted one bit short, whose bit 0 is CF.
            std::uint32_t Shifted = Nothing;
            // A count in a register, below 32 as CL's five bits are, or Nothing.
            std::uint32_t Counted = Nothing;
        };

        // What RFLAGS holds for one flag.
        struct Held
        {
            enum class Kind : std::uint8_t
            {
                // Its value where the region began.
                Entry,
                // Value Operation, which the selected code of Instruction set.
                Value,
                // What Instruction's host code left there, which the guest's leaves
                // undefined: any value the lifter wrote for that instruction, or Operation, the
                // value the slot had, where the lifter left it as it was.
                Undefined,
                // What Instruction's host code left there, which nothing may read.
                Garbage
            };

            Kind What = Kind::Entry;
            std::uint32_t Operation = Nothing;
            std::uint32_t Instruction = Nothing;
        };

        constexpr std::int64_t PageSize = std::int64_t{ 1 } << GuestWrites::PageShift;

        // Marks of stores not made yet: the pages of [base + index << shift + First, that
        // + End - First).
        struct PendingMarks
        {
            std::uint32_t Base = 0;
            std::uint32_t Index = 0;
            std::uint32_t Shift = 0;
            std::int64_t First = 0;
            std::int64_t End = 0;
        };

        // The guest registers and flags something sees at their homes, as masks: registers
        // by slot, flags by bitOf.
        struct Seen
        {
            std::uint8_t Registers = 0xFF;
            std::uint8_t Flags = AllFlags;
            std::uint8_t Vectors = 0xFF;
        };

        Seen seenOf(std::uint64_t named)
        {
            Seen seen{ .Registers = static_cast<std::uint8_t>(named & 0xFF), .Flags = 0, .Vectors = static_cast<std::uint8_t>((named >> slots::XMM) & 0xFF) };
            for (std::uint32_t flag = 0; flag < FlagCount; flag++)
            {
                if (((named >> FlagSlotTable[flag]) & 1) != 0)
                {
                    seen.Flags |= bitOf(flag);
                }
            }
            return seen;
        }

        RegisterMask vectorHomesOf(std::uint8_t vectors)
        {
            return RegisterMask{ vectors } << FirstVectorHost;
        }

        RegisterMask homesOf(std::uint8_t registers)
        {
            RegisterMask homes = 0;
            for (std::uint32_t slot = 0; slot < RegisterCount; slot++)
            {
                if ((registers & (1u << slot)) != 0)
                {
                    homes |= 1u << HomeTable[slot];
                }
            }
            return homes;
        }

        // Sums of up to two values' registers, one shifted, and a displacement.
        struct AddressForm
        {
            std::uint32_t Base = Nothing;
            std::uint32_t Index = Nothing;
            std::uint32_t Shift = 0;
            std::uint32_t Displacement = 0;
            bool Stack = false;
        };

        x86::Vec vecOf(std::uint32_t reg)
        {
            return x86::Vec::make_xmm(Operand_::virt_index_to_virt_id(reg));
        }

        x86::Gp gpOf(std::uint32_t reg, std::uint32_t width)
        {
            const std::uint32_t id = Operand_::virt_index_to_virt_id(reg);
            switch (width)
            {
            case 8:
                return x86::Gp::make_r8(id);
            case 16:
                return x86::Gp::make_r16(id);
            case 64:
                return x86::Gp::make_r64(id);
            default:
                return x86::Gp::make_r32(id);
            }
        }

        std::uint32_t widthOf(Type type)
        {
            const std::uint32_t width = bil::bitWidth(type);
            return width < 8 ? 8 : width;
        }

        class BlockSelector
        {
        public:
            BlockSelector(const bil::Block& block, std::span<const BlockInstruction> instructions, bool based, const HostFeatures& features, MachineBlock& code) :
                m_Block(block),
                m_Ops(block.Operations),
                m_Instructions(instructions),
                m_Based(based),
                m_BMI2(features.BMI2),
                m_SSE3(features.SSE3),
                m_Code(code)
            {
            }

            std::optional<std::uint32_t> select()
            {
                m_Code.clear();
                m_HintOwn.clear();
                m_PendingMarks.clear();
                m_Code.Homes = AllHomes;
                prepare();
                restart();
                beginEpoch(0, false, false);
                for (m_At = 0; m_At < m_Ops.size(); m_At++)
                {
                    const Operation& operation = m_Ops[m_At];
                    if (operation.Source != m_Source || m_At == 0)
                    {
                        if (!enter(operation.Source))
                        {
                            return m_Failed;
                        }
                    }
                    if (m_Instructions[m_Instruction].GenericLowering || m_Instructions[m_Instruction].String)
                    {
                        if (bil::info(operation.Code).Terminator)
                        {
                            return std::nullopt;
                        }
                        continue;
                    }
                    m_TemporaryCount = 0;
                    if (m_EpochRebase && m_At == m_EpochEnd && !rebaseX87())
                    {
                        failed(m_Instruction);
                        return m_Failed;
                    }
                    if (m_TagsWanted && m_TagsCell == Nothing && !storeEntryTags())
                    {
                        failed(m_Instruction);
                        return m_Failed;
                    }
                    if (!statement(operation))
                    {
                        return m_Failed;
                    }
                    if (bil::info(operation.Code).Terminator)
                    {
                        return std::nullopt;
                    }
                    dropDeadX87();
                }
                return fail(m_Instruction);
            }

        private:
            // Analysis.

            void prepare()
            {
                const std::size_t count = m_Ops.size();
                m_Value.assign(count, Nothing);
                m_Covered.assign(count, false);
                m_Needed.assign(count, false);
                m_Foldable.assign(count, false);
                m_FinalSlot.assign(count, Nothing);
                m_FirstSlot.assign(count, Nothing);
                m_Groups.clear();
                m_GroupAt.assign(count, Nothing);
                m_InsertedInto.assign(count, Nothing);
                for (std::uint32_t i = 0; i < count; i++)
                {
                    const Operation& operation = m_Ops[i];
                    if (operation.Code == Opcode::Insert && operation.Immediate == 0 && (operation.Auxiliary == 8 || operation.Auxiliary == 16) && operation.DataType == Type::I32)
                    {
                        m_InsertedInto[operation.Operands[1]] = i;
                    }
                }
                // The flags each instruction writes, and the operations that compute them, which
                // RFLAGS holds rather than registers.
                for (std::uint32_t first = 0; first < count;)
                {
                    std::uint32_t end = first;
                    while (end < count && m_Ops[end].Source == m_Ops[first].Source)
                    {
                        end++;
                    }
                    Group group;
                    for (std::uint32_t i = first; i < end; i++)
                    {
                        const Operation& operation = m_Ops[i];
                        const auto slot = static_cast<std::uint32_t>(operation.Immediate);
                        if (operation.Code == Opcode::SetState)
                        {
                            if (const std::optional<std::uint32_t> flag = flagOfSlot(slot))
                            {
                                group.Written[*flag] = operation.Operands[0];
                                group.Mask |= bitOf(*flag);
                            }
                        }
                    }
                    // A carry the passes left unwritten, where the next instruction's flags
                    // overwrite it, but that a later ADC or SBB takes in (SBB after SBB): the
                    // host's instruction computes it with the result.
                    if (group.Mask == 0)
                    {
                        for (std::uint32_t i = first; i < end; i++)
                        {
                            if ((m_Ops[i].Code == Opcode::AddCarry || m_Ops[i].Code == Opcode::SubBorrow) && carriedOn(i, end))
                            {
                                group.Written[Carry] = i;
                            }
                        }
                        Group probe = group;
                        if (group.Written[Carry] != Nothing && (!classify(probe, first, end) || probe.Result == Nothing))
                        {
                            group = Group{};
                        }
                    }
                    if (group.Mask != 0 || group.Written[Carry] != Nothing)
                    {
                        // By CL, classified on what the flags compute where the count is not zero.
                        Group computed = group;
                        computed.Counted = unwrapCounted(computed);
                        if (computed.Counted != Nothing && classify(computed, first, end))
                        {
                            for (std::uint32_t flag = 0; flag < FlagCount; flag++)
                            {
                                if (computed.Written[flag] != Nothing)
                                {
                                    cover(computed.Written[flag], first);
                                    const std::uint32_t zero = opOf(group.Written[flag]).Operands[0];
                                    m_Covered[group.Written[flag]] = true;
                                    m_Covered[zero] = true;
                                }
                            }
                            m_Covered[computed.Result] = false;
                            computed.Written = group.Written;
                            group = computed;
                        }
                        else if (classify(group, first, end))
                        {
                            for (std::uint32_t flag = 0; flag < FlagCount; flag++)
                            {
                                if (group.Written[flag] != Nothing)
                                {
                                    cover(group.Written[flag], first);
                                }
                            }
                            // Parity's chain may reach a result truncated from a wider one.
                            if (group.Result != Nothing)
                            {
                                m_Covered[group.Result] = false;
                            }
                        }
                        else
                        {
                            group.Kind = Form::None;
                        }
                        const auto index = static_cast<std::uint32_t>(m_Groups.size());
                        m_Groups.push_back(group);
                        for (std::uint32_t i = first; i < end; i++)
                        {
                            m_GroupAt[i] = index;
                        }
                    }
                    first = end;
                }
                // What is needed in registers: values that statements use, but not the
                // flags RFLAGS holds or the conditions computed from them. A value is hinted
                // at the home of the slot it is the value of where state next goes home.
                std::array<bool, slots::XMM + VectorCount> replaced{};
                for (std::uint32_t i = static_cast<std::uint32_t>(count); i-- > 0;)
                {
                    const Operation& operation = m_Ops[i];
                    const auto slot = static_cast<std::uint32_t>(operation.Immediate);
                    bool needs = m_Needed[i];
                    if (operation.Code == Opcode::Barrier)
                    {
                        for (std::uint32_t named = 0; named < replaced.size(); named++)
                        {
                            replaced[named] = replaced[named] && !bil::namesSlot(operation, named);
                        }
                    }
                    if (operation.Code == Opcode::SetState && (isRegisterSlot(slot) || isVectorSlot(slot)))
                    {
                        needs = true;
                        if (!replaced[slot] && m_FinalSlot[operation.Operands[0]] == Nothing)
                        {
                            m_FinalSlot[operation.Operands[0]] = slot;
                        }
                        // Walking back, the last found is the first written.
                        m_FirstSlot[operation.Operands[0]] = slot;
                        replaced[slot] = true;
                    }
                    // TOP and the tags, which selection resolves, are written without code.
                    else if (operation.Code == Opcode::Store || operation.Code == Opcode::Indirect || operation.Code == Opcode::CallIndirect || operation.Code == Opcode::Return || operation.Code == Opcode::SetStateAt || (operation.Code == Opcode::SetState && (isContextSlot(slot) || isControlSlot(slot)) && slot != slots::FPUTop && slot != slots::FPUTags))
                    {
                        needs = true;
                    }
                    if (!needs || m_Covered[i])
                    {
                        continue;
                    }
                    m_Needed[i] = true;
                    const std::uint32_t operandCount = bil::info(operation.Code).OperandCount;
                    for (std::uint32_t operand = 0; operand < operandCount; operand++)
                    {
                        // A select's condition is a condition code, but DF, which none tests; an
                        // x87 register's position is resolved.
                        const Operation& condition = opOf(operation.Operands[0]);
                        const bool direction = condition.Code == Opcode::GetState && condition.Immediate == slots::DF;
                        if (((operation.Code == Opcode::Select && !direction) || operation.Code == Opcode::GetStateAt || operation.Code == Opcode::SetStateAt) && operand == 0)
                        {
                            continue;
                        }
                        m_Needed[operation.Operands[operand]] = true;
                    }
                }
                // Each value's users, but the flag operations RFLAGS holds.
                m_Users.assign(count, 0);
                m_User.assign(count, Nothing);
                for (std::uint32_t j = 0; j < count; j++)
                {
                    if (m_Covered[j])
                    {
                        continue;
                    }
                    const Operation& operation = m_Ops[j];
                    const std::uint32_t operandCount = bil::info(operation.Code).OperandCount;
                    for (std::uint32_t operand = 0; operand < operandCount; operand++)
                    {
                        m_Users[operation.Operands[operand]]++;
                        m_User[operation.Operands[operand]] = j;
                    }
                }
                // A load used once, by an operation of its own instruction with no access between,
                // is that operation's memory operand; an 80-bit one's two loads, with no write
                // between, FLD's.
                for (std::uint32_t i = 0; i < count; i++)
                {
                    if (m_Ops[i].Code != Opcode::Load || m_Users[i] != 1 || m_Ops[m_User[i]].Source != m_Ops[i].Source)
                    {
                        continue;
                    }
                    m_Foldable[i] = m_Ops[m_User[i]].Code == Opcode::UnpackF80 ? !writtenBetween(i, m_User[i]) : !accessedBetween(i, m_User[i]);
                }
                // An operation on a load whose result is stored back where it was loaded
                // from, and used nowhere else: one instruction on memory.
                m_StoredInto.assign(count, Nothing);
                m_StoreDone.assign(count, false);
                m_Spill.assign(count, Nothing);
                m_SpillCount = 0;
                m_FlagCell = Nothing;
                m_FlagsSaved = false;
                m_SetsFlags = false;
                m_GuardFlags = false;
                m_TemporaryCount = 0;
                for (std::uint32_t j = 0; j < count; j++)
                {
                    const Operation& store = m_Ops[j];
                    if (store.Code != Opcode::Store)
                    {
                        continue;
                    }
                    const std::uint32_t result = store.Operands[1];
                    const Operation& operation = m_Ops[result];
                    if (m_Users[result] != 1 || bil::info(operation.Code).OperandCount == 0 || operation.Source != store.Source)
                    {
                        continue;
                    }
                    const std::uint32_t loaded = rmwLoad(result);
                    if (loaded == Nothing || m_Ops[loaded].Operands[0] != store.Operands[0] || m_Ops[loaded].DataType != operation.DataType || m_Users[loaded] != 1 || accessedBetween(loaded, j))
                    {
                        continue;
                    }
                    m_StoredInto[result] = j;
                }
                // The last operation whose code may push each value onto the host's x87: its users,
                // and the users of those computed where they are used, on to the f80s kept
                // where they are computed. A register or flag the block sets may be computed
                // as late as the block's end.
                // See lastUse: later operations first, so that a narrowing's is whole when it is
                // passed on.
                m_LastUse.assign(m_User.begin(), m_User.begin() + count);
                for (std::uint32_t i = count; i-- > 0;)
                {
                    const Operation& operation = m_Ops[i];
                    if (operation.Code == Opcode::FConvert && operation.DataType != Type::F80 && m_Users[i] != 0)
                    {
                        m_LastUse[operation.Operands[0]] = std::max(m_LastUse[operation.Operands[0]], m_LastUse[i]);
                    }
                }
                m_X87Above = 0;
                m_X87Alias.assign(count, Nothing);
                m_X87Placed.assign(count, false);
                // The instruction each operation is of, as enter finds them.
                m_InstructionOf.assign(count, 0);
                for (std::uint32_t j = 0, index = 0; j < count; j++)
                {
                    if (j != 0 && m_Ops[j].Source != m_Ops[j - 1].Source)
                    {
                        index++;
                    }
                    while (index + 1 < m_Instructions.size() && m_Instructions[index].Source != m_Ops[j].Source)
                    {
                        index++;
                    }
                    m_InstructionOf[j] = index;
                }
                m_Reach.assign(count, 0);
                for (std::uint32_t j = count; j-- > 0;)
                {
                    if (m_Covered[j])
                    {
                        continue;
                    }
                    const Operation& operation = m_Ops[j];
                    const bool late = operation.Code == Opcode::SetState && !isFloatRegisterSlot(static_cast<std::uint32_t>(operation.Immediate));
                    const bool here = (operation.DataType == Type::F80 && !fusable(j)) || integerOfX87AtOperation(j);
                    const std::uint32_t reach = late ? static_cast<std::uint32_t>(count - 1) : here ? j
                                                                                                    : std::max(j, m_Reach[j]);
                    const std::uint32_t operandCount = bil::info(operation.Code).OperandCount;
                    for (std::uint32_t operand = 0; operand < operandCount; operand++)
                    {
                        m_Reach[operation.Operands[operand]] = std::max(m_Reach[operation.Operands[operand]], reach);
                    }
                }
            }

            // The load an operation works on in memory: its left operand, or for ADC and SBB
            // that of the operation inside.
            std::uint32_t rmwLoad(std::uint32_t result) const
            {
                const Operation& operation = m_Ops[result];
                std::uint32_t left = operation.Operands[0];
                if (m_Ops[left].Code == operation.Code && m_Ops[operation.Operands[1]].Code == Opcode::ZeroExtend)
                {
                    left = m_Ops[left].Operands[0];
                }
                return m_Ops[left].Code == Opcode::Load ? left : Nothing;
            }

            // Whether an operation after from and before to writes memory or is a barrier.
            bool writtenBetween(std::uint32_t from, std::uint32_t to) const
            {
                for (std::uint32_t j = from + 1; j < to; j++)
                {
                    const Opcode code = m_Ops[j].Code;
                    if (code == Opcode::Store || code == Opcode::AtomicRMW || code == Opcode::CmpXchg || code == Opcode::Barrier || code == Opcode::Fence)
                    {
                        return true;
                    }
                }
                return false;
            }

            // Whether an operation after from and before to accesses memory or is a barrier.
            bool accessedBetween(std::uint32_t from, std::uint32_t to) const
            {
                for (std::uint32_t j = from + 1; j < to; j++)
                {
                    const Opcode code = m_Ops[j].Code;
                    if (code == Opcode::Load || code == Opcode::Store || code == Opcode::AtomicRMW || code == Opcode::CmpXchg || code == Opcode::Barrier || code == Opcode::Fence)
                    {
                        return true;
                    }
                }
                return false;
            }

            // Marks flag value and the operations computing it, which the host instruction of its
            // group replaces.
            void cover(std::uint32_t value, std::uint32_t first)
            {
                if (value < first || m_Ops[value].Code == Opcode::Const || m_Covered[value])
                {
                    return;
                }
                const Operation& operation = m_Ops[value];
                const bool flagShaped = operation.DataType == Type::I1 || operation.Code == Opcode::PopCount || operation.Code == Opcode::Xor || operation.Code == Opcode::Truncate;
                if (!flagShaped || operation.Code == Opcode::GetState)
                {
                    return;
                }
                m_Covered[value] = true;
                const FlagMatch match = bil::matchFlag(m_Block, value);
                if (match.Idiom == FlagIdiom::Adjust)
                {
                    // extract(xor(xor(left, right), root), 4, 1).
                    const std::uint32_t outer = operation.Operands[0];
                    m_Covered[outer] = true;
                    m_Covered[m_Ops[outer].Operands[0]] = true;
                }
                else if (match.Idiom == FlagIdiom::Parity)
                {
                    // not(trunc(popcount(trunc(root, 8)), 1)).
                    std::uint32_t inner = operation.Operands[0];
                    while (inner >= first && (m_Ops[inner].Code == Opcode::Truncate || m_Ops[inner].Code == Opcode::PopCount) && m_Ops[inner].DataType != Type::I32)
                    {
                        m_Covered[inner] = true;
                        inner = m_Ops[inner].Operands[0];
                    }
                }
            }

            const Operation& opOf(std::uint32_t value) const
            {
                return m_Ops[value];
            }

            bool isConstant(std::uint32_t value, std::uint64_t constant) const
            {
                return bil::isConstant(m_Block, value, constant);
            }

            // Whether value is CF's: where the block starts or at a barrier, or as an
            // instruction writes it.
            bool isCarryValue(std::uint32_t value) const
            {
                const Operation& operation = opOf(value);
                if (operation.Code == Opcode::GetState)
                {
                    return operation.Immediate == slots::CF;
                }
                // A carry an ADD, ADC, SUB or SBB computes, whose write the passes removed where
                // the next instruction overwrites it.
                if (operation.Code == Opcode::AddCarry || operation.Code == Opcode::SubBorrow)
                {
                    return true;
                }
                return std::ranges::any_of(m_Ops, [&](const Operation& written)
                {
                    return written.Code == Opcode::SetState && written.Immediate == slots::CF && written.Operands[0] == value;
                });
            }

            // Whether a carry is taken in, from end on, by an ADC or SBB: (left operation right) operation
            // zext(carry).
            bool carriedOn(std::uint32_t carry, std::uint32_t end) const
            {
                for (std::uint32_t i = end; i < m_Ops.size(); i++)
                {
                    const Operation& operation = m_Ops[i];
                    if ((operation.Code == Opcode::Add || operation.Code == Opcode::Sub) && opOf(operation.Operands[1]).Code == Opcode::ZeroExtend && opOf(operation.Operands[1]).Operands[0] == carry && opOf(operation.Operands[0]).Code == operation.Code)
                    {
                        return true;
                    }
                }
                return false;
            }

            bool isNoCarry(std::uint32_t carry, std::uint32_t expected) const
            {
                return expected == Nothing ? isConstant(carry, 0) : carry == expected;
            }

            // A shift or rotate by CL writes each flag as select(count == 0, the flag as the
            // instruction starts, what it computes): where every flag written is, the count,
            // with the flags what they compute and Kept what they keep; Nothing, with the flags
            // as they are, where they are not.
            std::uint32_t unwrapCounted(Group& group) const
            {
                std::uint32_t count = Nothing;
                Group unwrapped = group;
                for (std::uint32_t flag = 0; flag < FlagCount; flag++)
                {
                    if (group.Written[flag] == Nothing)
                    {
                        continue;
                    }
                    const Operation& select = opOf(group.Written[flag]);
                    if (select.Code != Opcode::Select)
                    {
                        return Nothing;
                    }
                    const Operation& zero = opOf(select.Operands[0]);
                    if (zero.Code != Opcode::Equal || !isConstant(zero.Operands[1], 0) || (count != Nothing && zero.Operands[0] != count))
                    {
                        return Nothing;
                    }
                    count = zero.Operands[0];
                    unwrapped.Kept[flag] = select.Operands[1];
                    unwrapped.Written[flag] = select.Operands[2];
                }
                if (count == Nothing || opOf(count).DataType != Type::I32 || !below(count, 32))
                {
                    return Nothing;
                }
                group = unwrapped;
                return count;
            }

            // The host instruction a guest instruction's flags come from, by what the lifter
            // wrote them with: Lifter::arithmetic's, increment's and negate's shapes.
            bool classify(Group& group, std::uint32_t first, std::uint32_t end) const
            {
                if (classifyFloatCompare(group))
                {
                    return true;
                }
                const auto matchOf = [&](std::uint32_t flag)
                {
                    return group.Written[flag] == Nothing ? FlagMatch{} : bil::matchFlag(m_Block, group.Written[flag]);
                };
                // The result, from ZF, SF, PF or AF.
                std::uint32_t root = Nothing;
                for (const std::uint32_t flag : { Zero, Sign, Parity, Adjust })
                {
                    const FlagMatch match = matchOf(flag);
                    // AF clear, as AND, OR and XOR leave it, names no result.
                    if (group.Written[flag] == Nothing || (flag == Adjust && match.Idiom == FlagIdiom::Constant && match.Index == 0))
                    {
                        continue;
                    }
                    std::uint32_t found = Nothing;
                    if (match.Idiom == FlagIdiom::Zero || match.Idiom == FlagIdiom::Bit || match.Idiom == FlagIdiom::Adjust)
                    {
                        found = match.Root;
                    }
                    else if (match.Idiom == FlagIdiom::Parity)
                    {
                        found = match.Root;
                    }
                    if (found == Nothing)
                    {
                        return false;
                    }
                    if (root == Nothing)
                    {
                        root = found;
                    }
                }
                const FlagMatch carry = matchOf(Carry);
                const FlagMatch overflow = matchOf(Overflow);
                if (root != Nothing)
                {
                    const Operation& operation = opOf(root);
                    group.Result = root;
                    if (operation.Code == Opcode::Add || operation.Code == Opcode::Sub)
                    {
                        group.Left = operation.Operands[0];
                        group.Right = operation.Operands[1];
                        // ADC and SBB: (left operation right) operation zext(CF).
                        const Operation& outer = opOf(operation.Operands[1]);
                        if (outer.Code == Opcode::ZeroExtend && isCarryValue(outer.Operands[0]) && opOf(operation.Operands[0]).Code == operation.Code)
                        {
                            group.CarryIn = outer.Operands[0];
                            group.Left = opOf(operation.Operands[0]).Operands[0];
                            group.Right = opOf(operation.Operands[0]).Operands[1];
                        }
                        const bool adds = operation.Code == Opcode::Add;
                        if (group.CarryIn != Nothing)
                        {
                            group.Kind = adds ? Form::AddCarry : Form::SubBorrow;
                        }
                        else if (group.Written[Carry] == Nothing && isConstant(group.Right, 1))
                        {
                            group.Kind = adds ? Form::Increment : Form::Decrement;
                        }
                        else
                        {
                            group.Kind = adds ? Form::Add : Form::Sub;
                        }
                    }
                    else if (operation.Code == Opcode::And || operation.Code == Opcode::Or || operation.Code == Opcode::Xor)
                    {
                        group.Left = operation.Operands[0];
                        group.Right = operation.Operands[1];
                        constexpr std::pair<Opcode, Form> LogicTable[] = { { Opcode::And, Form::And }, { Opcode::Or, Form::Or }, { Opcode::Xor, Form::Xor } };
                        for (const auto& [code, form] : LogicTable)
                        {
                            if (code == operation.Code)
                            {
                                group.Kind = form;
                            }
                        }
                    }
                    else if (operation.Code == Opcode::Neg)
                    {
                        group.Left = operation.Operands[0];
                        group.Kind = Form::Negate;
                    }
                    else if (operation.Code == Opcode::Truncate)
                    {
                        return classifyShift(group, root);
                    }
                    else
                    {
                        return false;
                    }
                }
                else if (carry.Idiom == FlagIdiom::Truncated || overflow.Idiom == FlagIdiom::Truncated)
                {
                    return classifyMultiply(group, carry.Idiom == FlagIdiom::Truncated ? carry : overflow);
                }
                else if (const std::uint32_t rotated = rotateOf(carry, overflow); rotated != Nothing)
                {
                    return classifyRotate(group, rotated);
                }
                else if (const std::uint32_t shifted = shiftIn(first, end); shifted != Nothing)
                {
                    // A shift whose CF or OF alone the passes left.
                    return classifyShift(group, shifted);
                }
                else if (const std::uint32_t lone = loneResult(group, carry, first, end); lone != Nothing)
                {
                    // AND, OR, XOR and NEG whose CF or OF alone the passes left.
                    const Operation& operation = opOf(lone);
                    group.Result = lone;
                    group.Left = operation.Operands[0];
                    group.Right = operation.Code == Opcode::Neg ? Nothing : operation.Operands[1];
                    constexpr std::pair<Opcode, Form> LoneTable[] = { { Opcode::And, Form::And }, { Opcode::Or, Form::Or }, { Opcode::Xor, Form::Xor }, { Opcode::Neg, Form::Negate } };
                    for (const auto& [code, form] : LoneTable)
                    {
                        if (code == operation.Code)
                        {
                            group.Kind = form;
                        }
                    }
                }
                else if (carry.Idiom == FlagIdiom::Carry || overflow.Idiom == FlagIdiom::Overflow)
                {
                    // CMP and SUB whose result nothing reads: CF and OF alone.
                    const FlagMatch& match = carry.Idiom == FlagIdiom::Carry ? carry : overflow;
                    const bool adds = match.Code == Opcode::AddCarry || match.Code == Opcode::AddOverflow;
                    group.Left = match.Left;
                    group.Right = match.Right;
                    if (!isConstant(match.Carry, 0))
                    {
                        group.CarryIn = match.Carry;
                        group.Kind = adds ? Form::AddCarry : Form::SubBorrow;
                    }
                    else
                    {
                        group.Kind = adds ? Form::Add : Form::Sub;
                    }
                    group.Result = resultOf(group, adds ? Opcode::Add : Opcode::Sub, first, end);
                }
                else
                {
                    return false;
                }
                if (!isWidth(group.Left))
                {
                    return false;
                }
                const bool adds = group.Kind == Form::Add || group.Kind == Form::AddCarry || group.Kind == Form::Increment;
                const bool subtracts = group.Kind == Form::Sub || group.Kind == Form::SubBorrow || group.Kind == Form::Decrement;
                const Opcode carryCode = adds ? Opcode::AddCarry : Opcode::SubBorrow;
                const Opcode overflowCode = adds ? Opcode::AddOverflow : Opcode::SubOverflow;
                const std::uint32_t width = widthOf(opOf(group.Left).DataType);
                for (std::uint32_t flag = 0; flag < FlagCount; flag++)
                {
                    if (group.Written[flag] == Nothing)
                    {
                        continue;
                    }
                    const FlagMatch match = matchOf(flag);
                    bool matches = false;
                    switch (flag)
                    {
                    case Carry:
                        if (adds || subtracts)
                        {
                            matches = match.Idiom == FlagIdiom::Carry && match.Code == carryCode && match.Left == group.Left && match.Right == group.Right && isNoCarry(match.Carry, group.CarryIn);
                        }
                        else if (group.Kind == Form::Negate)
                        {
                            matches = match.Idiom == FlagIdiom::NonZero && match.Root == group.Left;
                        }
                        else
                        {
                            matches = match.Idiom == FlagIdiom::Constant && match.Index == 0;
                        }
                        break;
                    case Overflow:
                        if (adds || subtracts)
                        {
                            matches = match.Idiom == FlagIdiom::Overflow && match.Code == overflowCode && match.Left == group.Left && match.Right == group.Right && isNoCarry(match.Carry, group.CarryIn);
                        }
                        else if (group.Kind == Form::Negate)
                        {
                            matches = match.Idiom == FlagIdiom::Overflow && match.Code == Opcode::SubOverflow && isConstant(match.Left, 0) && match.Right == group.Left && isConstant(match.Carry, 0);
                        }
                        else
                        {
                            matches = match.Idiom == FlagIdiom::Constant && match.Index == 0;
                        }
                        break;
                    case Zero:
                        matches = match.Idiom == FlagIdiom::Zero && match.Root == group.Result;
                        break;
                    case Sign:
                        matches = match.Idiom == FlagIdiom::Bit && match.Root == group.Result && match.Index == width - 1;
                        break;
                    case Parity: {
                        const bool truncated = group.Result != Nothing && opOf(group.Result).Code == Opcode::Truncate && match.Root == opOf(group.Result).Operands[0];
                        matches = match.Idiom == FlagIdiom::Parity && (match.Root == group.Result || truncated);
                        break;
                    }
                    default:
                        if (group.Kind == Form::Negate)
                        {
                            matches = match.Idiom == FlagIdiom::Adjust && isConstant(match.Left, 0) && match.Right == group.Left && match.Root == group.Result;
                        }
                        else if (!adds && !subtracts)
                        {
                            // AND, OR and XOR leave AF undefined, and the processors clear it, as
                            // the lifter writes it.
                            matches = match.Idiom == FlagIdiom::Constant && match.Index == 0;
                        }
                        else
                        {
                            matches = (adds || subtracts) && match.Idiom == FlagIdiom::Adjust && match.Left == group.Left && match.Right == group.Right && match.Root == group.Result;
                        }
                        break;
                    }
                    if (!matches)
                    {
                        return false;
                    }
                }
                group.Defined = infoOf(group.Kind).Defined;
                group.Undefined = infoOf(group.Kind).Undefined;
                return true;
            }

            // COMISS and UCOMISS, as Lifter::compareFlags writes them: ZF, PF and CF from
            // comparisons of two singles, unordered setting all three, and the others clear.
            // The passes may have left any of them unwritten.
            bool classifyFloatCompare(Group& group) const
            {
                std::uint32_t left = Nothing;
                std::uint32_t right = Nothing;
                // A comparison code of the two singles, which the first found names.
                const auto compares = [&](std::uint32_t value, Opcode code)
                {
                    const Operation& operation = opOf(value);
                    const Type type = operation.Code == code ? opOf(operation.Operands[0]).DataType : Type::I1;
                    if (type != Type::F32 && type != Type::F80)
                    {
                        return false;
                    }
                    if (left == Nothing)
                    {
                        left = operation.Operands[0];
                        right = operation.Operands[1];
                    }
                    return operation.Operands[0] == left && operation.Operands[1] == right;
                };
                const auto orUnordered = [&](std::uint32_t value, Opcode code)
                {
                    const Operation& operation = opOf(value);
                    if (operation.Code != Opcode::Or)
                    {
                        return false;
                    }
                    const bool first = compares(operation.Operands[0], code) && compares(operation.Operands[1], Opcode::FCmpUnordered);
                    return first || (compares(operation.Operands[1], code) && compares(operation.Operands[0], Opcode::FCmpUnordered));
                };
                constexpr std::pair<std::uint32_t, Opcode> ComparedTable[] = { { Zero, Opcode::FCmpEqual }, { Carry, Opcode::FCmpLess } };
                bool compared = false;
                for (const auto& [flag, code] : ComparedTable)
                {
                    if (group.Written[flag] == Nothing)
                    {
                        continue;
                    }
                    if (!orUnordered(group.Written[flag], code))
                    {
                        return false;
                    }
                    compared = true;
                }
                if (group.Written[Parity] != Nothing)
                {
                    if (!compares(group.Written[Parity], Opcode::FCmpUnordered))
                    {
                        return false;
                    }
                    compared = true;
                }
                if (!compared)
                {
                    return false;
                }
                for (const std::uint32_t flag : { Overflow, Sign, Adjust })
                {
                    if (group.Written[flag] != Nothing && !isConstant(group.Written[flag], 0))
                    {
                        return false;
                    }
                }
                group.Kind = Form::FloatCompare;
                group.Left = left;
                group.Right = right;
                group.Defined = infoOf(Form::FloatCompare).Defined;
                group.Undefined = 0;
                return true;
            }

            // The operation of the instruction at [first, end) that computes what group's CF and OF
            // describe, where one does: its result's other flags are dead.
            std::uint32_t resultOf(const Group& group, Opcode code, std::uint32_t first, std::uint32_t end) const
            {
                for (std::uint32_t i = first; i < end; i++)
                {
                    const Operation& operation = m_Ops[i];
                    if (operation.Code != code)
                    {
                        continue;
                    }
                    if (group.CarryIn == Nothing && operation.Operands[0] == group.Left && operation.Operands[1] == group.Right)
                    {
                        return i;
                    }
                    if (group.CarryIn != Nothing && opOf(operation.Operands[1]).Code == Opcode::ZeroExtend && opOf(operation.Operands[1]).Operands[0] == group.CarryIn)
                    {
                        const Operation& inner = opOf(operation.Operands[0]);
                        if (inner.Code == code && inner.Operands[0] == group.Left && inner.Operands[1] == group.Right)
                        {
                            return i;
                        }
                    }
                }
                return Nothing;
            }

            static bool isRotate(Opcode code)
            {
                return code == Opcode::RotateLeft || code == Opcode::RotateRight;
            }

            bool isBitOf(std::uint32_t value, std::uint32_t root, std::uint32_t index) const
            {
                const FlagMatch match = bil::matchFlag(m_Block, value);
                return match.Idiom == FlagIdiom::Bit && match.Root == root && match.Index == index;
            }

            // Whether flag's written value, where the passes left one, is ZF, SF or PF of
            // root.
            bool isResultFlag(const Group& group, std::uint32_t flag, std::uint32_t root) const
            {
                const std::uint32_t value = group.Written[flag];
                if (value == Nothing)
                {
                    return true;
                }
                const FlagMatch match = bil::matchFlag(m_Block, value);
                const std::uint32_t width = widthOf(opOf(root).DataType);
                switch (flag)
                {
                case Zero:
                    return match.Idiom == FlagIdiom::Zero && match.Root == root;
                case Sign:
                    return match.Idiom == FlagIdiom::Bit && match.Root == root && match.Index == width - 1;
                default: {
                    // Parity is of the low byte, which an 8-bit result truncated from a wider
                    // one shares with it.
                    const Operation& result = opOf(root);
                    const bool truncated = result.Code == Opcode::Truncate && result.DataType == Type::I8 && match.Root == result.Operands[0];
                    return match.Idiom == FlagIdiom::Parity && (match.Root == root || truncated);
                }
                }
            }

            // The wide shapes of Lifter::shift and Lifter::multiply: trunc(shl(zext(v),
            // zext(c))), trunc(shr(shr(shl(ext(v), 1), zext(c)), 1)) and trunc(mul(sext(l),
            // sext(r))), shifts by a constant other than zero, where v, l and r are of the
            // result's type: the passes may have made an extension of an extension one.
            std::optional<WideShape> wideShape(std::uint32_t root) const
            {
                const Operation& operation = opOf(root);
                if (operation.Code != Opcode::Truncate || opOf(operation.Operands[0]).DataType != Type::I64 || !isWidth(root))
                {
                    return std::nullopt;
                }
                const std::uint32_t width = widthOf(operation.DataType);
                const Operation& inner = opOf(operation.Operands[0]);
                // The value an extension by code extends, where that is of the result's type.
                const auto extendedFrom = [&](std::uint32_t extended, Opcode code)
                {
                    const Operation& extension = opOf(extended);
                    return extension.Code == code && opOf(extension.Operands[0]).DataType == operation.DataType ? extension.Operands[0] : Nothing;
                };
                // A constant count, extended or folded into a wide constant; or one in a register,
                // below 32, extended.
                const auto constantCount = [&](std::uint32_t counted, WideShape& shape)
                {
                    const Operation& extended = opOf(counted);
                    const Operation& count = extended.Code == Opcode::ZeroExtend ? opOf(extended.Operands[0]) : extended;
                    if (count.Code != Opcode::Const)
                    {
                        shape.Counted = extended.Code == Opcode::ZeroExtend && count.DataType == Type::I32 && below(extended.Operands[0], 32) ? extended.Operands[0] : Nothing;
                        return shape.Counted != Nothing;
                    }
                    shape.Count = static_cast<std::uint32_t>(count.Immediate);
                    return shape.Count != 0;
                };
                WideShape shape;
                if (inner.Code == Opcode::Mul)
                {
                    // A constant factor may be folded into a wide constant, whose low half is
                    // the factor as an immediate takes it.
                    const auto factor = [&](std::uint32_t value)
                    {
                        const Operation& constant = opOf(value);
                        const auto immediate = static_cast<std::int64_t>(constant.Immediate);
                        const bool fits = constant.Code == Opcode::Const && immediate == static_cast<std::int32_t>(immediate);
                        return fits ? value : extendedFrom(value, Opcode::SignExtend);
                    };
                    shape.Left = extendedFrom(inner.Operands[0], Opcode::SignExtend);
                    shape.Right = factor(inner.Operands[1]);
                    if (width == 8 || shape.Left == Nothing || shape.Right == Nothing)
                    {
                        return std::nullopt;
                    }
                    shape.Kind = Form::Multiply;
                    return shape;
                }
                if (inner.Code == Opcode::ShiftLeft)
                {
                    shape.Left = extendedFrom(inner.Operands[0], Opcode::ZeroExtend);
                    if (shape.Left == Nothing || !constantCount(inner.Operands[1], shape))
                    {
                        return std::nullopt;
                    }
                    shape.Kind = Form::ShiftLeft;
                    return shape;
                }
                if ((inner.Code == Opcode::ShiftRight || inner.Code == Opcode::ShiftRightArithmetic) && isConstant(inner.Operands[1], 1))
                {
                    const bool arithmetic = inner.Code == Opcode::ShiftRightArithmetic;
                    const Operation& shift = opOf(inner.Operands[0]);
                    if (shift.Code != inner.Code || !constantCount(shift.Operands[1], shape))
                    {
                        return std::nullopt;
                    }
                    const Operation& doubled = opOf(shift.Operands[0]);
                    const Opcode extension = arithmetic ? Opcode::SignExtend : Opcode::ZeroExtend;
                    if (doubled.Code != Opcode::ShiftLeft || !isConstant(doubled.Operands[1], 1))
                    {
                        return std::nullopt;
                    }
                    shape.Left = extendedFrom(doubled.Operands[0], extension);
                    if (shape.Left == Nothing)
                    {
                        return std::nullopt;
                    }
                    shape.Kind = arithmetic ? Form::ShiftRightArithmetic : Form::ShiftRight;
                    shape.Shifted = inner.Operands[0];
                    return shape;
                }
                return std::nullopt;
            }

            // The operation among the operations from first up to end that a group whose CF and OF
            // are all the passes left is of, or Nothing: AND, OR or XOR, where they are clear;
            // NEG, where CF is whether its operand is not zero.
            std::uint32_t loneResult(const Group& group, const FlagMatch& carry, std::uint32_t first, std::uint32_t end) const
            {
                const auto clear = [&](std::uint32_t flag)
                {
                    return group.Written[flag] == Nothing || isConstant(group.Written[flag], 0);
                };
                for (std::uint32_t i = first; i < end; i++)
                {
                    const Operation& operation = opOf(i);
                    const bool logic = operation.Code == Opcode::And || operation.Code == Opcode::Or || operation.Code == Opcode::Xor;
                    if (logic && clear(Carry) && clear(Overflow) && isWidth(i))
                    {
                        return i;
                    }
                    if (operation.Code == Opcode::Neg && carry.Idiom == FlagIdiom::NonZero && carry.Root == operation.Operands[0] && group.Written[Overflow] == Nothing && isWidth(i))
                    {
                        return i;
                    }
                }
                return Nothing;
            }

            // The result of the shift by a constant among the operations from first up to end, or
            // Nothing.
            std::uint32_t shiftIn(std::uint32_t first, std::uint32_t end) const
            {
                for (std::uint32_t i = first; i < end; i++)
                {
                    if (opOf(i).Code != Opcode::Truncate)
                    {
                        continue;
                    }
                    const std::optional<WideShape> shape = wideShape(i);
                    if (shape && shape->Kind != Form::Multiply)
                    {
                        return i;
                    }
                }
                return Nothing;
            }

            // SHL, SHR and SAR by a constant: ZF, SF and PF of the result; CF the last bit
            // out; OF, defined for a count of one, SF xor CF for SHL, the operand's top bit
            // for SHR, clear for SAR. AF is undefined. The passes may have left any of them
            // unwritten.
            bool classifyShift(Group& group, std::uint32_t root) const
            {
                const std::optional<WideShape> shape = wideShape(root);
                if (!shape || shape->Kind == Form::Multiply || shape->Counted != group.Counted)
                {
                    return false;
                }
                const std::uint32_t width = widthOf(opOf(root).DataType);
                if (!isResultFlag(group, Zero, root) || !isResultFlag(group, Sign, root) || !isResultFlag(group, Parity, root) || group.Written[Adjust] != Nothing)
                {
                    return false;
                }
                const bool left = shape->Kind == Form::ShiftLeft;
                const std::uint32_t carry = group.Written[Carry];
                if (carry != Nothing && !isBitOf(carry, left ? opOf(root).Operands[0] : shape->Shifted, left ? width : 0))
                {
                    return false;
                }
                group.Kind = shape->Kind;
                group.Left = shape->Left;
                group.Count = shape->Count;
                group.Result = root;
                group.Defined = bitOf(Carry) | bitOf(Parity) | bitOf(Zero) | bitOf(Sign);
                group.Undefined = bitOf(Adjust);
                // By CL, OF is defined for a count of one only, which CL may not be.
                if (shape->Count != 1 || group.Counted != Nothing)
                {
                    group.Undefined |= bitOf(Overflow);
                    return true;
                }
                group.Defined |= bitOf(Overflow);
                const std::uint32_t overflow = group.Written[Overflow];
                if (overflow == Nothing)
                {
                    return true;
                }
                const FlagMatch match = bil::matchFlag(m_Block, overflow);
                bool overflows = false;
                if (left)
                {
                    // SF xor CF: the result's top bit and the last bit out.
                    const bool carried = match.Right == carry || isBitOf(match.Right, opOf(root).Operands[0], width);
                    overflows = match.Idiom == FlagIdiom::Difference && carried && isBitOf(match.Left, root, width - 1);
                }
                else if (shape->Kind == Form::ShiftRight)
                {
                    overflows = match.Idiom == FlagIdiom::Bit && match.Root == shape->Left && match.Index == width - 1;
                }
                else
                {
                    overflows = match.Idiom == FlagIdiom::Constant && match.Index == 0;
                }
                return overflows;
            }

            // IMUL with two or three operands: CF and OF where the product does not fit its
            // low half; the others undefined.
            bool classifyMultiply(Group& group, const FlagMatch& carry) const
            {
                const std::optional<WideShape> shape = wideShape(carry.Root);
                const auto written = [&](std::uint32_t flag)
                {
                    return group.Written[flag] == Nothing || bil::matchFlag(m_Block, group.Written[flag]).Root == carry.Root;
                };
                if (!shape || shape->Kind != Form::Multiply || opOf(carry.Root).Operands[0] != carry.Wide || !written(Carry) || !written(Overflow))
                {
                    return false;
                }
                for (const std::uint32_t flag : { Parity, Adjust, Zero, Sign })
                {
                    if (group.Written[flag] != Nothing)
                    {
                        return false;
                    }
                }
                group.Kind = Form::Multiply;
                group.Left = shape->Left;
                group.Right = shape->Right;
                group.Result = carry.Root;
                group.Defined = bitOf(Carry) | bitOf(Overflow);
                group.Undefined = bitOf(Parity) | bitOf(Adjust) | bitOf(Zero) | bitOf(Sign);
                return true;
            }

            // The rotate whose flags CF and OF are, from whichever of them the passes left.
            std::uint32_t rotateOf(const FlagMatch& carry, const FlagMatch& overflow) const
            {
                if (carry.Idiom == FlagIdiom::Bit && isRotate(opOf(carry.Root).Code))
                {
                    return carry.Root;
                }
                if (overflow.Idiom == FlagIdiom::Difference)
                {
                    const FlagMatch top = bil::matchFlag(m_Block, overflow.Left);
                    if (top.Idiom == FlagIdiom::Bit && isRotate(opOf(top.Root).Code))
                    {
                        return top.Root;
                    }
                }
                return Nothing;
            }

            // ROL and ROR by a constant: CF is bit 0 of the result for ROL, its top bit for
            // ROR; OF, defined for a count of one, the top bit xor CF for ROL and the top two
            // bits' difference for ROR. They write no other flag; the passes may have left
            // either of CF and OF unwritten.
            bool classifyRotate(Group& group, std::uint32_t root) const
            {
                const Operation& operation = opOf(root);
                if (!isWidth(root))
                {
                    return false;
                }
                const std::uint32_t width = widthOf(operation.DataType);
                const bool left = operation.Code == Opcode::RotateLeft;
                std::uint32_t count = operation.Operands[1];
                if (opOf(count).Code == Opcode::Truncate)
                {
                    count = opOf(count).Operands[0];
                }
                const Operation& countOperation = opOf(count);
                const bool byCL = group.Counted != Nothing;
                if ((byCL && count != group.Counted) || (!byCL && (countOperation.Code != Opcode::Const || countOperation.Immediate == 0)))
                {
                    return false;
                }
                for (const std::uint32_t flag : { Parity, Adjust, Zero, Sign })
                {
                    if (group.Written[flag] != Nothing)
                    {
                        return false;
                    }
                }
                const std::uint32_t carryBit = left ? 0 : width - 1;
                if (group.Written[Carry] != Nothing && !isBitOf(group.Written[Carry], root, carryBit))
                {
                    return false;
                }
                group.Kind = left ? Form::RotateLeft : Form::RotateRight;
                group.Left = operation.Operands[0];
                group.Count = byCL ? 0 : static_cast<std::uint32_t>(countOperation.Immediate);
                group.Result = root;
                group.Defined = bitOf(Carry);
                if (byCL || group.Count != 1)
                {
                    group.Undefined = bitOf(Overflow);
                    return true;
                }
                group.Defined |= bitOf(Overflow);
                if (group.Written[Overflow] == Nothing)
                {
                    return true;
                }
                const FlagMatch overflow = bil::matchFlag(m_Block, group.Written[Overflow]);
                if (overflow.Idiom != FlagIdiom::Difference)
                {
                    return false;
                }
                return left ? isBitOf(overflow.Left, root, width - 1) && isBitOf(overflow.Right, root, carryBit) : isBitOf(overflow.Left, root, carryBit) && isBitOf(overflow.Right, root, width - 2);
            }

            bool isWidth(std::uint32_t value) const
            {
                const Type type = opOf(value).DataType;
                return type == Type::I8 || type == Type::I16 || type == Type::I32;
            }

            // Code.

            std::optional<std::uint32_t> fail(std::uint32_t instruction)
            {
                m_Failed = instruction;
                return instruction;
            }

            bool failed(std::uint32_t instruction)
            {
                m_Failed = instruction;
                return false;
            }

            std::uint32_t newRegister(RegisterClass registerClass, std::uint8_t hint = 0xFF, bool own = true)
            {
                m_Code.Registers.push_back({ registerClass, hint });
                m_HintOwn.push_back(hint != 0xFF && own);
                return static_cast<std::uint32_t>(m_Code.Registers.size() - 1);
            }

            // A general register for value: hinted at the home of the slot whose value it
            // is where state next goes home, which is its own; otherwise at that of the
            // first slot it is written to, as the guest keeps it, which a copy it dies at may
            // pass another.
            std::uint32_t hinted(std::uint32_t value)
            {
                const RegisterClass registerClass = value != Nothing && isVectorType(opOf(value).DataType) ? RegisterClass::Vector : RegisterClass::General;
                if (value != Nothing && m_FinalSlot[value] != Nothing)
                {
                    return newRegister(registerClass, homeOf(m_FinalSlot[value]));
                }
                if (value != Nothing && m_FirstSlot[value] != Nothing)
                {
                    return newRegister(registerClass, homeOf(m_FirstSlot[value]), false);
                }
                return newRegister(registerClass);
            }

            MachineInstruction& add(Kind kind)
            {
                MachineInstruction& instruction = m_Code.Code.emplace_back();
                instruction.What = kind;
                instruction.Source = m_Source;
                instruction.Instruction = m_Instruction;
                return instruction;
            }

            void inst(InstId id, std::initializer_list<Operand> operands)
            {
                // The guest's flags, kept from the first host instruction that writes RFLAGS
                // in a guest instruction that writes none of them, or after its flags group
                // in one that does.
                if (m_GuardFlags && !m_FlagsSaved && writesFlags(id, operands))
                {
                    keepFlags(m_GuardFrom);
                }
                MachineInstruction& instruction = add(Kind::Instruction);
                instruction.Id = id;
                for (const Operand& operand : operands)
                {
                    instruction.Operands[instruction.Count++] = operand;
                }
            }

            // Whether the host instruction writes any of RFLAGS' status flags.
            static bool writesFlags(InstId id, std::initializer_list<Operand> operands)
            {
                InstRWInfo info;
                constexpr CpuRWFlags Status = CpuRWFlags::kX86_CF | CpuRWFlags::kX86_PF | CpuRWFlags::kX86_AF | CpuRWFlags::kX86_ZF | CpuRWFlags::kX86_SF | CpuRWFlags::kX86_OF;
                return InstAPI::query_rw_info(Arch::kX64, BaseInst(id), operands.begin(), operands.size(), &info) != asmjit::Error::kOk || (info.write_flags() & Status) != CpuRWFlags::kNone;
            }

            void copy(const Operand& to, const Operand& from)
            {
                MachineInstruction& instruction = add(Kind::Copy);
                instruction.Operands[0] = to;
                instruction.Operands[1] = from;
                instruction.Count = 2;
            }

            // Regions: from the block's start, and from wherever guest state was at its
            // homes and may have changed there.

            // Takes the slots seen names from their homes. A flag it does not name stays as
            // RFLAGS held it where that was its slot's value, and may not be read where not.
            void restart(Seen seen = {})
            {
                m_Direction = AtEntry;
                // With based addresses, R9 is ESP plus the base, which is 4 GB aligned: ESP is
                // its low half, read once the other registers are out of their homes.
                constexpr std::uint32_t OrderTable[RegisterCount] = { slots::EAX, slots::ECX, slots::EDX, slots::EBX, slots::EBP, slots::ESI, slots::EDI, slots::ESP };
                for (const std::uint32_t slot : OrderTable)
                {
                    if ((seen.Registers & (1u << slot)) == 0)
                    {
                        continue;
                    }
                    const std::uint32_t reg = newRegister(RegisterClass::General, HomeTable[slot]);
                    if (slot == slots::ESP && m_Based)
                    {
                        inst(x86::Inst::kIdMov, { gpOf(reg, 32), x86::r9d });
                    }
                    else
                    {
                        copy(gpOf(reg, 64), x86::gpq(HomeTable[slot]));
                    }
                    m_Entry[slot] = reg;
                    m_Slot[slot] = AtEntry;
                }
                // XMM registers are taken from their homes where they are first read.
                for (std::uint32_t vector = 0; vector < VectorCount; vector++)
                {
                    if ((seen.Vectors & (1u << vector)) != 0)
                    {
                        m_VectorEntry[vector] = Nothing;
                        m_VectorSlot[vector] = AtEntry;
                    }
                }
                for (std::uint32_t flag = 0; flag < FlagCount; flag++)
                {
                    if ((seen.Flags & bitOf(flag)) != 0)
                    {
                        m_Held[flag] = {};
                        m_FlagSlot[flag] = AtEntry;
                    }
                    else if (!holdsCurrent(flag))
                    {
                        m_Held[flag] = { .What = Held::Kind::Garbage, .Operation = Nothing, .Instruction = m_Instruction };
                    }
                }
            }

            // Guest state to its homes, of the slots seen names: the registers by copies,
            // the flags as RFLAGS must already hold them.
            bool home(Seen seen = {})
            {
                markPending();
                // Every value first, then the copies: values computed only now read
                // registers the copies may write.
                std::array<std::uint32_t, RegisterCount> regs{};
                for (std::uint32_t slot = 0; slot < RegisterCount; slot++)
                {
                    if ((seen.Registers & (1u << slot)) == 0)
                    {
                        continue;
                    }
                    const std::optional<std::uint32_t> reg = slotRegister(slot);
                    if (!reg)
                    {
                        return failed(m_Instruction);
                    }
                    regs[slot] = *reg;
                }
                // XMM registers never taken from their homes are still there.
                std::array<std::uint32_t, VectorCount> vectors{};
                vectors.fill(Nothing);
                for (std::uint32_t vector = 0; vector < VectorCount; vector++)
                {
                    if ((seen.Vectors & (1u << vector)) == 0 || (m_VectorSlot[vector] == AtEntry && m_VectorEntry[vector] == Nothing))
                    {
                        continue;
                    }
                    const std::optional<std::uint32_t> reg = slotRegister(slots::XMM + vector);
                    if (!reg)
                    {
                        return failed(m_Instruction);
                    }
                    vectors[vector] = *reg;
                }
                // The flags, once the values that may change RFLAGS are computed: those it
                // does not hold merged in.
                if (!reconcileFlags(seen.Flags))
                {
                    return false;
                }
                // Kept while the values' code ran: RFLAGS' again, kept again from the next
                // host instruction that writes it.
                if (m_FlagsSaved && seen.Flags != 0)
                {
                    const bool guard = m_GuardFlags;
                    restoreFlags();
                    m_GuardFlags = guard;
                }
                for (std::uint32_t flag = 0; flag < FlagCount; flag++)
                {
                    if ((seen.Flags & bitOf(flag)) != 0 && !holdsCurrent(flag))
                    {
                        return failed(m_Held[flag].Instruction != Nothing ? m_Held[flag].Instruction : m_Instruction);
                    }
                }
                for (std::uint32_t vector = 0; vector < VectorCount; vector++)
                {
                    if (vectors[vector] != Nothing)
                    {
                        copy(x86::xmm(vector), vecOf(vectors[vector]));
                    }
                }
                for (std::uint32_t slot = 0; slot < RegisterCount; slot++)
                {
                    if ((seen.Registers & (1u << slot)) == 0)
                    {
                        continue;
                    }
                    const std::uint32_t reg = regs[slot];
                    if (slot == slots::ESP && m_Based)
                    {
                        MachineInstruction& instruction = add(Kind::Instruction);
                        instruction.Id = x86::Inst::kIdLea;
                        instruction.Operands[0] = x86::r9;
                        instruction.Operands[1] = x86::ptr(x86::r12, gpOf(reg, 64));
                        instruction.Count = 2;
                    }
                    else
                    {
                        copy(x86::gpq(HomeTable[slot]), gpOf(reg, 64));
                    }
                }
                return true;
            }

            // The register of the slot's value, computed where it was put off.
            std::optional<std::uint32_t> slotRegister(std::uint32_t slot)
            {
                if (isVectorSlot(slot))
                {
                    const std::uint32_t vector = slot - slots::XMM;
                    if (m_VectorSlot[vector] != AtEntry)
                    {
                        return compute(m_VectorSlot[vector]);
                    }
                    if (m_VectorEntry[vector] == Nothing)
                    {
                        m_VectorEntry[vector] = newRegister(RegisterClass::Vector, homeOf(slot));
                        copy(vecOf(m_VectorEntry[vector]), x86::xmm(vector));
                    }
                    return m_VectorEntry[vector];
                }
                return m_Slot[slot] == AtEntry ? m_Entry[slot] : compute(m_Slot[slot]);
            }

            // Whether RFLAGS holds the value the flag's slot has now.
            bool holdsCurrent(std::uint32_t flag) const
            {
                const Held& held = m_Held[flag];
                const std::uint32_t current = m_FlagSlot[flag];
                switch (held.What)
                {
                case Held::Kind::Entry:
                    return current == AtEntry;
                case Held::Kind::Value:
                    return current == held.Operation;
                case Held::Kind::Undefined:
                    return current == held.Operation || (current != AtEntry && opOf(current).Source == m_Instructions[held.Instruction].Source);
                default:
                    return false;
                }
            }

            // Whether RFLAGS holds value for flag.
            bool holds(std::uint32_t flag, std::uint32_t value) const
            {
                const Held& held = m_Held[flag];
                const Operation& operation = opOf(value);
                // The entry value, or what an instruction that left it undefined left there,
                // which the host's leaves as an x86 may.
                if (operation.Code == Opcode::GetState && operation.Immediate == FlagSlotTable[flag])
                {
                    return held.What == Held::Kind::Entry || (held.What == Held::Kind::Undefined && held.Operation == AtEntry);
                }
                return held.What == Held::Kind::Value && held.Operation == value;
            }

            // Enters the guest instruction at source.
            bool enter(Address source)
            {
                restoreFlags();
                m_SetsFlags = false;
                m_Source = source;
                // After an instruction the generic lowering runs, the host's x87 is the guest's
                // as its code left it.
                if (m_EpochPending)
                {
                    beginEpoch(m_At, false, false);
                }
                const auto first = m_Instruction;
                std::uint32_t index = m_At == 0 ? 0 : m_Instruction + 1;
                while (index < m_Instructions.size() && m_Instructions[index].Source != source)
                {
                    // An instruction the passes left no operations of.
                    m_Instruction = index;
                    add(Kind::Begin);
                    index++;
                }
                if (index == m_Instructions.size())
                {
                    return failed(first);
                }
                m_Instruction = index;
                const BlockInstruction& instruction = m_Instructions[index];
                // What its code reads, and reads or writes, of guest state: all of it at a
                // hook or watch, and for one run as it is or by the host, what its barriers
                // name, the one before its operations and the one after.
                std::uint64_t read = bil::AllSlots;
                std::uint64_t written = bil::AllSlots;
                // Whether its operations end the block: where the generic lowering runs it, its own code does.
                bool ends = false;
                {
                    std::uint32_t last = m_At;
                    while (last + 1 < m_Ops.size() && m_Ops[last + 1].Source == source)
                    {
                        last++;
                    }
                    ends = bil::info(m_Ops[last].Code).Terminator;
                    if (!instruction.Barrier && m_Ops[m_At].Code == Opcode::Barrier && m_Ops[last].Code == Opcode::Barrier && last != m_At)
                    {
                        read = m_Ops[m_At].Immediate;
                        written = m_Ops[last].Immediate;
                    }
                }
                if (instruction.String)
                {
                    if (instruction.Barrier)
                    {
                        if (!home() || !arrangeX87(m_At, true))
                        {
                            return false;
                        }
                        beginEpoch(m_At, false, false);
                        MachineInstruction& begin = add(Kind::Begin);
                        begin.Reads = AllHomes;
                        begin.Writes = ~RegisterMask{ 0 };
                        restart();
                    }
                    else
                    {
                        add(Kind::Begin);
                    }
                    return string();
                }
                if (instruction.Barrier || instruction.GenericLowering)
                {
                    // The host's x87 the guest's: the generic lowering and a hook or watch use it,
                    // and may change it.
                    if (!home(seenOf(read)) || !arrangeX87(m_At, true))
                    {
                        return false;
                    }
                    if (instruction.GenericLowering)
                    {
                        m_EpochPending = true;
                    }
                    else
                    {
                        beginEpoch(m_At, false, false);
                    }
                    MachineInstruction& begin = add(Kind::Begin);
                    if (instruction.Barrier)
                    {
                        begin.Reads = AllHomes;
                        begin.Writes = ~RegisterMask{ 0 };
                    }
                    if (instruction.GenericLowering)
                    {
                        MachineInstruction& generic = add(Kind::GenericLowering);
                        generic.Reads = homesOf(seenOf(read).Registers) | vectorHomesOf(seenOf(read).Vectors);
                        generic.Writes = written == bil::AllSlots ? ~RegisterMask{ 0 } : homesOf(seenOf(written).Registers) | vectorHomesOf(seenOf(written).Vectors) | GenericLoweringScratch;
                        if (ends)
                        {
                            return true;
                        }
                    }
                    restart(seenOf(written));
                    return instruction.GenericLowering || saveFlags();
                }
                add(Kind::Begin);
                return saveFlags();
            }

            // RFLAGS kept across what the instruction's host code does to them where the
            // guest's are read after, from the first host instruction that writes RFLAGS on
            // (see inst): the flags an instruction leaves as they were, and in one with a
            // flags group, those of the group from the first host instruction after it (see
            // emitGroup), such as FCOMIP's pop after its compare or the shift that takes a
            // widening multiply's high half. The flags it computes as bits are merged into
            // what is restored where RFLAGS must hold them.
            bool saveFlags()
            {
                bool sets = false;
                for (std::uint32_t at = m_At; at < m_Ops.size() && m_Ops[at].Source == m_Source; at++)
                {
                    const auto slot = static_cast<std::uint32_t>(m_Ops[at].Immediate);
                    // DF too, which the host's is.
                    sets = sets || (m_Ops[at].Code == Opcode::SetState && (flagOfSlot(slot) || slot == slots::DF));
                }
                m_GuardFrom = m_At;
                m_SetsFlags = sets;
                m_GuardFlags = true;
                if (m_FlagCell != Nothing || std::ranges::all_of(m_Held, [](const Held& held)
                {
                    return held.What == Held::Kind::Garbage;
                }))
                {
                    return true;
                }
                // The cell they are kept in, for inst, which cannot fail.
                const std::optional<std::uint32_t> cell = newSpillCell();
                if (!cell)
                {
                    return failed(m_Instruction);
                }
                m_FlagCell = *cell;
                return true;
            }

            // RFLAGS kept from now to the instruction's end, where what it holds is read from
            // operation from on.
            bool keepFlags(std::uint32_t from)
            {
                bool live = false;
                for (std::uint32_t flag = 0; flag < FlagCount; flag++)
                {
                    live = live || (m_Held[flag].What != Held::Kind::Garbage && (flagReadAfter(flag, from) || heldUsedFrom(flag, from)));
                }
                if (!live)
                {
                    return true;
                }
                if (m_FlagCell == Nothing)
                {
                    const std::optional<std::uint32_t> cell = newSpillCell();
                    if (!cell)
                    {
                        return failed(m_Instruction);
                    }
                    m_FlagCell = *cell;
                }
                inst(x86::Inst::kIdPushfq, {});
                inst(x86::Inst::kIdPop, { spillCell(m_FlagCell, 8) });
                m_FlagsSaved = true;
                m_SavedHeld = m_Held;
                return true;
            }

            // The guest's flags back in RFLAGS, and no longer kept: at the instruction's end,
            // and at the ways out.
            void restoreFlags()
            {
                m_GuardFlags = false;
                if (!m_FlagsSaved)
                {
                    return;
                }
                inst(x86::Inst::kIdPush, { spillCell(m_FlagCell, 8) });
                inst(x86::Inst::kIdPopfq, {});
                m_Held = m_SavedHeld;
                m_FlagsSaved = false;
            }

            // Whether the flag's current value is a bit RFLAGS does not hold, which setState
            // computed.
            bool isPending(std::uint32_t flag) const
            {
                const std::uint32_t current = m_FlagSlot[flag];
                return current != AtEntry && !holdsCurrent(flag) && m_Value[current] != Nothing && opOf(current).DataType == Type::I1;
            }

            // The flags of mask RFLAGS does not hold but has bits of, merged into it.
            bool reconcileFlags(std::uint8_t mask)
            {
                std::vector<FlagBit> merged;
                for (std::uint32_t flag = 0; flag < FlagCount; flag++)
                {
                    if ((mask & bitOf(flag)) != 0 && isPending(flag))
                    {
                        merged.push_back({ .Position = FlagBitTable[flag], .Flag = flag, .Value = m_FlagSlot[flag] });
                    }
                }
                return merged.empty() || mergeFlags(merged);
            }

            struct FlagBit
            {
                std::uint32_t Position = 0;
                // Its flag, or Nothing for DF.
                std::uint32_t Flag = Nothing;
                std::uint32_t Value = Nothing;
            };

            // Bits merged into RFLAGS at their places, the rest kept: by PUSHFQ, AND, OR and
            // POPFQ, or into where RFLAGS is kept while it is.
            bool mergeFlags(const std::vector<FlagBit>& merged)
            {
                std::vector<std::uint32_t> bits;
                for (const FlagBit& bit : merged)
                {
                    const std::optional<std::uint32_t> reg = computeBit(bit.Value);
                    if (!reg)
                    {
                        return false;
                    }
                    bits.push_back(*reg);
                }
                if (m_GuardFlags && !m_FlagsSaved)
                {
                    keepFlags(m_GuardFrom);
                }
                const std::array<Held, FlagCount> held = m_Held;
                // RFLAGS as it is, before the image's code changes it.
                const std::uint32_t flags = newRegister(RegisterClass::General);
                if (!m_FlagsSaved)
                {
                    inst(x86::Inst::kIdPushfq, {});
                    inst(x86::Inst::kIdPop, { gpOf(flags, 64) });
                }
                const std::uint32_t image = newRegister(RegisterClass::General);
                inst(x86::Inst::kIdMov, { gpOf(image, 32), Imm(0) });
                std::uint32_t mask = 0;
                for (std::size_t i = 0; i < merged.size(); i++)
                {
                    const std::uint32_t shifted = newRegister(RegisterClass::General);
                    copy(gpOf(shifted, 64), gpOf(bits[i], 64));
                    if (merged[i].Position != 0)
                    {
                        inst(x86::Inst::kIdShl, { gpOf(shifted, 32), Imm(static_cast<std::int64_t>(merged[i].Position)) });
                    }
                    inst(x86::Inst::kIdOr, { gpOf(image, 32), gpOf(shifted, 32) });
                    mask |= 1u << merged[i].Position;
                }
                const Imm kept(static_cast<std::int64_t>(static_cast<std::int32_t>(~mask)));
                if (m_FlagsSaved)
                {
                    inst(x86::Inst::kIdAnd, { spillCell(m_FlagCell, 8), kept });
                    inst(x86::Inst::kIdOr, { spillCell(m_FlagCell, 8), gpOf(image, 64) });
                    garble(AllFlags);
                    for (const FlagBit& bit : merged)
                    {
                        if (bit.Flag != Nothing)
                        {
                            m_SavedHeld[bit.Flag] = { .What = Held::Kind::Value, .Operation = bit.Value, .Instruction = m_Instruction };
                        }
                    }
                    return true;
                }
                inst(x86::Inst::kIdAnd, { gpOf(flags, 64), kept });
                inst(x86::Inst::kIdOr, { gpOf(flags, 64), gpOf(image, 64) });
                inst(x86::Inst::kIdPush, { gpOf(flags, 64) });
                inst(x86::Inst::kIdPopfq, {});
                m_Held = held;
                for (const FlagBit& bit : merged)
                {
                    if (bit.Flag != Nothing)
                    {
                        m_Held[bit.Flag] = { .What = Held::Kind::Value, .Operation = bit.Value, .Instruction = m_Instruction };
                    }
                }
                return true;
            }

            // DF, RFLAGS', as a bit: read where the guest reads it, before it may change.
            bool readDirection()
            {
                if (!m_Needed[m_At])
                {
                    return true;
                }
                const std::uint32_t reg = hinted(m_At);
                inst(x86::Inst::kIdPushfq, {});
                inst(x86::Inst::kIdPop, { gpOf(reg, 64) });
                inst(x86::Inst::kIdShr, { gpOf(reg, 32), Imm(DirectionBit) });
                inst(x86::Inst::kIdAnd, { gpOf(reg, 32), Imm(1) });
                garble(AllFlags);
                m_Value[m_At] = reg;
                return true;
            }

            // A condition of the guest's flags: one RFLAGS holds, or one they hold again
            // reloaded from where they are kept.
            std::optional<x86::CondCode> flagCondition(std::uint32_t value)
            {
                if (const std::optional<x86::CondCode> condition = conditionOf(value); condition || !m_FlagsSaved)
                {
                    return condition;
                }
                std::swap(m_Held, m_SavedHeld);
                const std::optional<x86::CondCode> condition = conditionOf(value);
                std::swap(m_Held, m_SavedHeld);
                if (condition)
                {
                    inst(x86::Inst::kIdPush, { spillCell(m_FlagCell, 8) });
                    inst(x86::Inst::kIdPopfq, {});
                    m_Held = m_SavedHeld;
                }
                return condition;
            }

            // Whether the value RFLAGS holds for flag is used from operation from on, by a value
            // the passes forwarded it into rather than a read of the slot.
            bool heldUsedFrom(std::uint32_t flag, std::uint32_t from) const
            {
                const Held& held = m_Held[flag];
                if (held.What == Held::Kind::Value)
                {
                    return m_Users[held.Operation] != 0 && m_User[held.Operation] >= from;
                }
                if (held.What != Held::Kind::Entry)
                {
                    return false;
                }
                for (std::uint32_t i = 0; i < from && i < m_Ops.size(); i++)
                {
                    const Operation& operation = m_Ops[i];
                    if (operation.Code == Opcode::GetState && operation.Immediate == FlagSlotTable[flag] && m_Users[i] != 0 && m_User[i] >= from)
                    {
                        return true;
                    }
                }
                return false;
            }

            // Whether flag's slot may be read from operation from on: read, or reached by the
            // block's end or a barrier, before it is written.
            bool flagReadAfter(std::uint32_t flag, std::uint32_t from) const
            {
                for (std::uint32_t i = from; i < m_Ops.size(); i++)
                {
                    const Operation& operation = m_Ops[i];
                    if ((operation.Code == Opcode::GetState || operation.Code == Opcode::SetState) && operation.Immediate == FlagSlotTable[flag])
                    {
                        return operation.Code == Opcode::GetState;
                    }
                    // A fault's handler sees the guest's flags.
                    if (operation.Code == Opcode::Barrier || operation.Code == Opcode::FaultIf || bil::info(operation.Code).Terminator)
                    {
                        return true;
                    }
                }
                return true;
            }

            // Statements.

            bool statement(const Operation& operation)
            {
                const auto slot = static_cast<std::uint32_t>(operation.Immediate);
                switch (operation.Code)
                {
                case Opcode::GetState:
                    if (isRegisterSlot(slot) || isVectorSlot(slot))
                    {
                        const std::optional<std::uint32_t> reg = slotRegister(slot);
                        if (!reg)
                        {
                            return failed(m_Instruction);
                        }
                        m_Value[m_At] = *reg;
                        return true;
                    }
                    if (isContextSlot(slot))
                    {
                        return getContext(slot) || failed(m_Instruction);
                    }
                    // MXCSR's and the control word's, the environment the host's rounds in.
                    if (const std::optional<std::uint32_t> flag = flagOfSlot(slot); flag && isPending(*flag))
                    {
                        // A flag whose value RFLAGS does not hold: its bit.
                        m_Value[m_At] = m_Value[m_FlagSlot[*flag]];
                        return true;
                    }
                    if (slot == slots::DF)
                    {
                        return readDirection() || failed(m_Instruction);
                    }
                    return flagOfSlot(slot).has_value() || isControlSlot(slot) || slot == slots::KPCR || failed(m_Instruction);
                case Opcode::SetState:
                    if (isContextSlot(slot))
                    {
                        return setContext(operation) || failed(m_Instruction);
                    }
                    if (isControlSlot(slot))
                    {
                        return setControl(operation) || failed(m_Instruction);
                    }
                    if (slot == slots::Service)
                    {
                        const std::optional<Operand> service = operandOf(operation.Operands[0], 32, true, false);
                        if (!service)
                        {
                            return failed(m_Instruction);
                        }
                        inst(x86::Inst::kIdMov, { slotHome(slot), *service });
                        return true;
                    }
                    return setState(slot, operation.Operands[0]);
                case Opcode::GetStateAt:
                    return readX87();
                case Opcode::SetStateAt:
                    return setContext(operation) || failed(m_Instruction);
                case Opcode::Load:
                    if (m_Foldable[m_At] || !m_Needed[m_At])
                    {
                        return true;
                    }
                    return compute(m_At).has_value() || failed(m_Instruction);
                case Opcode::Store:
                    return store(operation);
                case Opcode::AtomicRMW:
                    return atomic(m_At) || failed(m_Instruction);
                case Opcode::CmpXchg:
                    return compareExchange(m_At) || failed(m_Instruction);
                case Opcode::Barrier:
                    // Those of the instruction's start, which entering it handled.
                    return true;
                case Opcode::DivUnsigned:
                case Opcode::DivSigned:
                    // Of 64 bits by a constant, as any pure operation; else the guest's DIV or IDIV.
                    return constantDivision(m_Block, operation) || divide();
                case Opcode::FaultIf:
                    // A division's, whose host instruction faults itself.
                    return true;
                default:
                    if (bil::info(operation.Code).Terminator)
                    {
                        return end(operation);
                    }
                    // Pure operations are computed where they are used, but for f80s used where
                    // what they read may have changed.
                    if (operation.DataType == Type::F80)
                    {
                        return keepX87(m_At) || failed(m_Instruction);
                    }
                    // and integers from them, which read the x87's where they are, but for
                    // those FISTP stores.
                    if (integerOfX87AtOperation(m_At) && m_Needed[m_At] && m_Value[m_At] == Nothing)
                    {
                        return compute(m_At).has_value() || failed(m_Instruction);
                    }
                    // and those that read a load as their memory operand, which a write after
                    // them may change, but for those stored back where it was loaded from.
                    if (readsFoldedLoad(operation) && m_Needed[m_At] && m_Value[m_At] == Nothing && !m_Covered[m_At] && m_StoredInto[m_At] == Nothing)
                    {
                        return compute(m_At).has_value() || failed(m_Instruction);
                    }
                    return true;
                }
            }

            bool readsFoldedLoad(const Operation& operation) const
            {
                // f80s are the x87's, which computes one where it is used only if nothing
                // it reads changes before (fusableWhereRead), and folds a memory operand.
                if (operation.DataType == Type::F80)
                {
                    return false;
                }
                const std::uint32_t operandCount = bil::info(operation.Code).OperandCount;
                for (std::uint32_t operand = 0; operand < operandCount; operand++)
                {
                    if (m_Ops[operation.Operands[operand]].Code == Opcode::Load && m_Foldable[operation.Operands[operand]])
                    {
                        return true;
                    }
                }
                return false;
            }

            // Whether value is an integer from an f80 computed at its operation, which reads the
            // x87's there: one FISTP does not store.
            bool integerOfX87AtOperation(std::uint32_t value) const
            {
                const Operation& operation = m_Ops[value];
                const bool stored = m_Users[value] == 1 && m_Ops[m_User[value]].Code == Opcode::Store && m_Ops[m_User[value]].Operands[1] == value;
                return operation.Code == Opcode::FloatToInt && opOf(operation.Operands[0]).DataType == Type::F80 && !stored;
            }

            // DIV and IDIV, of the instruction at m_At's division, as the host's, with guest
            // state at its homes as a #DE sees it. The flags are undefined, the guest's kept.
            bool divide()
            {
                std::uint32_t first = m_At;
                while (first > 0 && m_Ops[first - 1].Source == m_Source)
                {
                    first--;
                }
                std::uint32_t end = m_At;
                while (end < m_Ops.size() && m_Ops[end].Source == m_Source)
                {
                    end++;
                }
                const std::optional<Division> division = divisionIn(m_Block, first, end);
                if (!division || !home())
                {
                    return failed(m_Instruction);
                }
                const std::uint32_t width = division->Width;
                const std::optional<std::uint32_t> high = width == 8 ? std::optional<std::uint32_t>(Nothing) : compute(division->High);
                const std::optional<std::uint32_t> low = high ? compute(division->Low) : std::nullopt;
                const std::optional<Operand> divisor = low ? operandOf(division->Divisor, width, false, true) : std::nullopt;
                if (!divisor)
                {
                    return failed(m_Instruction);
                }
                const InstId id = division->Signed ? x86::Inst::kIdIdiv : x86::Inst::kIdDiv;
                copy(x86::rax, gpOf(*low, 64));
                if (width == 8)
                {
                    inst(id, { x86::ax, *divisor });
                }
                else
                {
                    copy(x86::rdx, gpOf(*high, 64));
                    inst(id, { width == 16 ? x86::dx : x86::edx, width == 16 ? x86::ax : x86::eax, *divisor });
                }
                // The quotient's and remainder's low parts, as the instruction's operations take them:
                // in AL and AH, AX and DX, or EAX and EDX.
                const Type part = width == 8 ? Type::I8 : width == 16 ? Type::I16
                                                                      : Type::I32;
                const auto isPartOf = [&](std::uint32_t value, std::uint32_t whole)
                {
                    const Operation& truncated = opOf(value);
                    return truncated.Code == Opcode::Truncate && truncated.DataType == part && truncated.Operands[0] == whole;
                };
                // RAX and RDX taken once, which the parts share.
                const std::uint32_t quotientReg = newRegister(RegisterClass::General, 0);
                copy(gpOf(quotientReg, 64), x86::rax);
                std::uint32_t remainderReg = Nothing;
                if (width != 8)
                {
                    remainderReg = newRegister(RegisterClass::General, 2);
                    copy(gpOf(remainderReg, 64), x86::rdx);
                }
                for (std::uint32_t i = first; i < end; i++)
                {
                    const Operation& operation = m_Ops[i];
                    // AL the quotient and AH the remainder, as AX.
                    const bool ax = width == 8 && operation.Code == Opcode::Insert && operation.Immediate == 8 && operation.Auxiliary == 8 && operation.DataType == Type::I16 && opOf(operation.Operands[0]).Code == Opcode::ZeroExtend && isPartOf(opOf(operation.Operands[0]).Operands[0], division->Quotient) && isPartOf(operation.Operands[1], division->Remainder);
                    if (ax)
                    {
                        m_Value[i] = quotientReg;
                        continue;
                    }
                    if (isPartOf(i, division->Quotient))
                    {
                        m_Value[i] = quotientReg;
                    }
                    else if (isPartOf(i, division->Remainder))
                    {
                        if (remainderReg == Nothing)
                        {
                            // AH, brought down; the guest's flags are kept where read after.
                            remainderReg = newRegister(RegisterClass::General);
                            copy(gpOf(remainderReg, 64), gpOf(quotientReg, 64));
                            inst(x86::Inst::kIdShr, { gpOf(remainderReg, 32), Imm(8) });
                            garble(AllFlags);
                        }
                        m_Value[i] = remainderReg;
                    }
                }
                for (std::uint32_t flag = 0; flag < FlagCount; flag++)
                {
                    m_Held[flag] = { .What = Held::Kind::Undefined, .Operation = m_FlagSlot[flag], .Instruction = m_Instruction };
                }
                return true;
            }

            // The operations of the instruction at m_At: from first up to end.
            std::pair<std::uint32_t, std::uint32_t> rangeAt() const
            {
                std::uint32_t first = m_At;
                while (first > 0 && m_Ops[first - 1].Source == m_Source)
                {
                    first--;
                }
                std::uint32_t end = m_At;
                while (end < m_Ops.size() && m_Ops[end].Source == m_Source)
                {
                    end++;
                }
                return { first, end };
            }

            // The value the instruction's operations set slot to, or Nothing where the passes left
            // no setstate of it.
            std::uint32_t settingOf(std::uint32_t slot, std::uint32_t first, std::uint32_t end) const
            {
                std::uint32_t value = Nothing;
                for (std::uint32_t i = first; i < end; i++)
                {
                    if (m_Ops[i].Code == Opcode::SetState && m_Ops[i].Immediate == slot)
                    {
                        value = m_Ops[i].Operands[0];
                    }
                }
                return value;
            }

            // Slot becomes reg, which holds what the instruction set it to, where its operations
            // set it.
            bool setFrom(std::uint32_t slot, std::uint32_t reg, std::uint32_t first, std::uint32_t end, bool repeated = false)
            {
                const std::uint32_t value = settingOf(slot, first, end);
                if (value == Nothing)
                {
                    return true;
                }
                // A repeated instruction's operations are one pass: where the passes folded what a
                // pass leaves into a constant, or the value is another operation's too, it is not
                // what the host's instruction left after them all, which is reg alone.
                if (repeated && (value < first || opOf(value).Code == Opcode::Const))
                {
                    const std::uint32_t old = m_Slot[slot] == AtEntry ? m_Entry[slot] : m_Value[m_Slot[slot]];
                    if (old != Nothing)
                    {
                        markThrough(old);
                    }
                    m_Entry[slot] = reg;
                    m_Slot[slot] = AtEntry;
                    return true;
                }
                if (m_Value[value] == Nothing && value >= first)
                {
                    m_Value[value] = reg;
                }
                return setState(slot, value);
            }

            // Whether value is slot's now, as the instruction at m_At starts: its current
            // value, or the passes forwarded a read of it from before.
            bool current(std::uint32_t value, std::uint32_t slot) const
            {
                const Operation& operation = opOf(value);
                const bool read = operation.Code == Opcode::GetState && operation.Immediate == slot;
                if (isRegisterSlot(slot))
                {
                    return m_Slot[slot] == value || (m_Slot[slot] == AtEntry && read);
                }
                return slot == slots::DF && (m_Direction == value || (m_Direction == AtEntry && read));
            }

            // The string instruction at m_At, from what its operations do, as lift::matchString
            // finds it, as the host's own: through ESI, EDI and ECX in their homes, with based
            // addressing plus the base, and a repeated one in one instruction rather than a
            // pass per element. DF is RFLAGS', as setState keeps it. The values its operations leave
            // to the code after it are the registers it leaves them in, or it fails.
            bool string()
            {
                const auto [first, end] = rangeAt();
                const lift::EntryTest entry = [this](std::uint32_t value, std::uint32_t slot)
                {
                    return current(value, slot);
                };
                const std::optional<lift::StringMatch> match = lift::matchString(m_Block, first, end, m_Instructions[m_Instruction].Next, entry);
                if (!match)
                {
                    return failed(m_Instruction);
                }
                const StringForm& form = stringFormOf(match->Operation);
                const bool repeated = match->Repeat != lift::StringRepeat::None;
                const bool stores = match->Operation == lift::StringOperation::Move || match->Operation == lift::StringOperation::Store;
                const bool loads = match->Operation == lift::StringOperation::Load;
                const bool compares = match->Operation == lift::StringOperation::Compare || match->Operation == lift::StringOperation::Scan;
                const auto size = static_cast<std::uint32_t>(match->Size);
                std::uint8_t reads = 0;
                std::uint8_t writes = 0;
                std::array<Operand, 2> operands{};
                for (std::uint32_t i = 0; i < 2; i++)
                {
                    const StringOperand which = i == 0 ? form.First : form.Second;
                    if (which == StringOperand::Accumulator)
                    {
                        operands[i] = AccumulatorRegister[std::countr_zero(size)];
                        (loads ? writes : reads) |= static_cast<std::uint8_t>(1u << slots::EAX);
                        continue;
                    }
                    const std::uint32_t slot = which == StringOperand::Source ? slots::ESI : slots::EDI;
                    const x86::Gp home = x86::gpq(HomeTable[slot]);
                    operands[i] = x86::ptr(m_Based ? home : home.r32(), 0, size);
                    reads |= static_cast<std::uint8_t>(1u << slot);
                    writes |= static_cast<std::uint8_t>(1u << slot);
                }
                if (repeated)
                {
                    reads |= static_cast<std::uint8_t>(1u << slots::ECX);
                    writes |= static_cast<std::uint8_t>(1u << slots::ECX);
                }
                // Its operations' reads of registers, which the passes may have forwarded to later
                // operations: the values the registers have as it starts.
                std::uint8_t set = 0;
                for (std::uint32_t i = first; i < end; i++)
                {
                    const Operation& operation = m_Ops[i];
                    const auto slot = static_cast<std::uint32_t>(operation.Immediate);
                    if (operation.Code == Opcode::SetState && isRegisterSlot(slot))
                    {
                        set |= static_cast<std::uint8_t>(1u << slot);
                    }
                    if (operation.Code != Opcode::GetState || !isRegisterSlot(slot) || (set & (1u << slot)) != 0)
                    {
                        continue;
                    }
                    const std::optional<std::uint32_t> reg = slotRegister(slot);
                    if (!reg)
                    {
                        return failed(m_Instruction);
                    }
                    m_Value[i] = *reg;
                }
                // Guest registers in their homes: every value first, then the copies.
                std::array<std::uint32_t, RegisterCount> homed{};
                for (std::uint32_t slot = 0; slot < RegisterCount; slot++)
                {
                    if ((reads & (1u << slot)) == 0)
                    {
                        continue;
                    }
                    const std::optional<std::uint32_t> reg = slotRegister(slot);
                    if (!reg)
                    {
                        return failed(m_Instruction);
                    }
                    homed[slot] = *reg;
                }
                for (std::uint32_t slot = 0; slot < RegisterCount; slot++)
                {
                    if ((reads & (1u << slot)) != 0)
                    {
                        copy(x86::gpq(HomeTable[slot]), gpOf(homed[slot], 64));
                    }
                }
                const bool ranged = stores && repeated;
                if (ranged)
                {
                    inst(x86::Inst::kIdMov, { x86::r11d, x86::edi });
                }
                const auto rebase = [&](bool on)
                {
                    for (const std::uint32_t slot : { slots::ESI, slots::EDI })
                    {
                        if (!m_Based || (reads & (1u << slot)) == 0)
                        {
                            continue;
                        }
                        const x86::Gp home = x86::gpq(HomeTable[slot]);
                        // The base's low half is zero, so the low half is the guest's address.
                        if (on)
                        {
                            inst(x86::Inst::kIdLea, { home, x86::ptr(home, x86::r12) });
                        }
                        else
                        {
                            inst(x86::Inst::kIdMov, { home.r32(), home.r32() });
                        }
                    }
                };
                rebase(true);
                MachineInstruction& instruction = add(Kind::Instruction);
                instruction.Id = form.Id;
                if (match->Repeat == lift::StringRepeat::WhileNotEqual)
                {
                    instruction.Options = InstOptions::kX86_Repne;
                }
                else if (repeated)
                {
                    instruction.Options = InstOptions::kX86_Rep;
                }
                instruction.Count = 2;
                std::copy_n(operands.begin(), 2, instruction.Operands.begin());
                instruction.Reads = homesOf(reads);
                instruction.Writes = homesOf(writes);
                rebase(false);
                if (ranged)
                {
                    MachineInstruction& mark = add(Kind::MarkRange);
                    mark.Operands[0] = x86::edi;
                    mark.Count = 1;
                    mark.Immediate = size;
                    mark.Reads = maskOf(x86::r11) | maskOf(x86::rdi);
                    mark.Writes = maskOf(x86::r11) | maskOf(x86::r13) | maskOf(x86::r14);
                }
                else if (stores)
                {
                    pendMarks({ .Base = homed[slots::EDI] }, size);
                }
                // What it wrote, as the values its operations set: every copy first.
                std::array<std::uint32_t, RegisterCount> out{};
                for (std::uint32_t slot = 0; slot < RegisterCount; slot++)
                {
                    if ((writes & (1u << slot)) != 0)
                    {
                        out[slot] = newRegister(RegisterClass::General, HomeTable[slot], false);
                        copy(gpOf(out[slot], 64), x86::gpq(HomeTable[slot]));
                    }
                }
                for (std::uint32_t slot = 0; slot < RegisterCount; slot++)
                {
                    if ((writes & (1u << slot)) != 0 && !setFrom(slot, out[slot], first, end, repeated))
                    {
                        return false;
                    }
                }
                // The element LODS loaded is the accumulator's low bits.
                for (std::uint32_t i = first; i < end && loads; i++)
                {
                    if (m_Ops[i].Code == Opcode::Load && m_Value[i] == Nothing)
                    {
                        m_Value[i] = out[slots::EAX];
                    }
                }
                // CMPS and SCAS leave the flags of the comparison in RFLAGS.
                for (std::uint32_t flag = 0; flag < FlagCount && compares; flag++)
                {
                    const std::uint32_t value = settingOf(FlagSlotTable[flag], first, end);
                    if (value == Nothing)
                    {
                        m_Held[flag] = { .What = Held::Kind::Garbage, .Operation = Nothing, .Instruction = m_Instruction };
                        continue;
                    }
                    m_Held[flag] = { .What = Held::Kind::Value, .Operation = value, .Instruction = m_Instruction };
                    m_FlagSlot[flag] = value;
                }
                // Any other value of its operations the code after reads, the host's instruction
                // does not leave anywhere.
                for (std::uint32_t i = end; i < m_Ops.size(); i++)
                {
                    const Operation& operation = m_Ops[i];
                    for (std::uint32_t k = 0; k < bil::info(operation.Code).OperandCount; k++)
                    {
                        const std::uint32_t used = operation.Operands[k];
                        if (used < first || used >= end || m_Value[used] != Nothing)
                        {
                            continue;
                        }
                        const bool flag = compares && std::ranges::any_of(FlagSlotTable, [&](std::uint32_t slot)
                        {
                            return settingOf(slot, first, end) == used;
                        });
                        if (!flag)
                        {
                            return failed(m_Instruction);
                        }
                    }
                }
                // Where its operations end the block, as a repeated one's loop does or where the
                // instructions ran out, the host's goes on after it.
                if (bil::info(m_Ops[end - 1].Code).Terminator)
                {
                    if (!home())
                    {
                        return false;
                    }
                    MachineInstruction& jump = add(Kind::Jump);
                    jump.Reads = AllHomes;
                    jump.Target = m_Instructions[m_Instruction].Next;
                }
                return true;
            }

            bool setState(std::uint32_t slot, std::uint32_t value)
            {
                if (isVectorSlot(slot))
                {
                    if (!compute(value))
                    {
                        return failed(m_Instruction);
                    }
                    m_VectorSlot[slot - slots::XMM] = value;
                    return true;
                }
                if (isRegisterSlot(slot))
                {
                    // Address arithmetic waits until it is read or goes home: LEA, which
                    // computes it then, leaves the flags alone, and its parts may fold
                    // into the addresses that read it meanwhile.
                    if (!deferrable(value) && !compute(value))
                    {
                        return failed(m_Instruction);
                    }
                    // Marks through the slot's old value are made now, as the guest's
                    // register changes, so that it need not outlive it.
                    const std::uint32_t old = m_Slot[slot] == AtEntry ? m_Entry[slot] : m_Value[m_Slot[slot]];
                    if (old != Nothing)
                    {
                        markThrough(old);
                    }
                    m_Slot[slot] = value;
                    return true;
                }
                // DF is RFLAGS', as the host's string instructions read it: CLD and STD, or
                // POPFD's bit merged in.
                if (slot == slots::DF)
                {
                    m_Direction = value;
                    if (opOf(value).Code == Opcode::Const)
                    {
                        inst(opOf(value).Immediate != 0 ? x86::Inst::kIdStd : x86::Inst::kIdCld, {});
                        return true;
                    }
                    return mergeFlags({ { .Position = DirectionBit, .Flag = Nothing, .Value = value } }) || failed(m_Instruction);
                }
                const std::optional<std::uint32_t> flag = flagOfSlot(slot);
                if (!flag)
                {
                    return failed(m_Instruction);
                }
                const std::uint32_t at = m_GroupAt[m_At];
                if (at == Nothing || m_Groups[at].Kind == Form::None || m_Groups[at].Written[*flag] != value)
                {
                    // Not a host instruction's: its bit, now, while what it reads is still
                    // there, for RFLAGS to take where the guest's flags must be in it.
                    if (!computeBit(value))
                    {
                        return failed(m_Instruction);
                    }
                    m_FlagSlot[*flag] = value;
                    m_Held[*flag] = { .What = Held::Kind::Garbage, .Operation = Nothing, .Instruction = m_Instruction };
                    return true;
                }
                if (!m_Groups[at].Emitted)
                {
                    if (!emitGroup(m_Groups[at]))
                    {
                        return false;
                    }
                }
                m_FlagSlot[*flag] = value;
                return true;
            }

            bool store(const Operation& operation)
            {
                if (m_StoreDone[m_At])
                {
                    return true;
                }
                const std::uint32_t value = operation.Operands[1];
                // Singles from f80s are the x87's to store, the others SSE's.
                if (const std::optional<bool> stored = storeX87(operation))
                {
                    return *stored || failed(m_Instruction);
                }
                if (const std::optional<bool> stored = storeVector(operation))
                {
                    return *stored || failed(m_Instruction);
                }
                const std::uint32_t width = widthOf(opOf(value).DataType);
                if (width > 64)
                {
                    return failed(m_Instruction);
                }
                // A constant as a sign-extended immediate where it fits.
                const std::uint64_t constant = opOf(value).Immediate;
                std::optional<Operand> source;
                if (opOf(value).Code == Opcode::Const && (width <= 32 || static_cast<std::int64_t>(constant) == static_cast<std::int32_t>(constant)))
                {
                    source = Imm(static_cast<std::int64_t>(static_cast<std::int32_t>(opOf(value).Immediate)));
                }
                else
                {
                    const std::optional<std::uint32_t> reg = compute(value);
                    // Its operation, done on memory: a flags group's leaves no register.
                    if (m_StoreDone[m_At])
                    {
                        return true;
                    }
                    if (!reg)
                    {
                        return failed(m_Instruction);
                    }
                    source = gpOf(*reg, width);
                }
                AddressForm form;
                const std::optional<x86::Mem> memory = memoryOf(operation.Operands[0], width / 8, form);
                if (!memory)
                {
                    return failed(m_Instruction);
                }
                inst(x86::Inst::kIdMov, { *memory, *source });
                if (!form.Stack)
                {
                    pendMarks(form, width / 8);
                }
                return true;
            }

            // A store of what XMM registers hold: a vector, a single, or a vector's low or
            // high quadword (MOVLPS and MOVHPS). Whether it was stored, or nothing where it
            // is not such a store.
            std::optional<bool> storeVector(const Operation& operation)
            {
                const std::uint32_t value = operation.Operands[1];
                const Operation& stored = opOf(value);
                InstId id = x86::Inst::kIdNone;
                std::uint32_t source = value;
                std::uint32_t size = 0;
                if (stored.DataType == Type::V128)
                {
                    id = x86::Inst::kIdMovups;
                    size = 16;
                }
                else if (stored.DataType == Type::F32)
                {
                    id = x86::Inst::kIdMovss;
                    size = 4;
                }
                else if (stored.DataType == Type::I64 && stored.Code == Opcode::ExtractLane && static_cast<bil::LaneFormat>(stored.Auxiliary) == bil::LaneFormat::I64x2 && opOf(stored.Operands[0]).DataType == Type::V128)
                {
                    id = stored.Immediate == 0 ? x86::Inst::kIdMovlps : x86::Inst::kIdMovhps;
                    source = stored.Operands[0];
                    size = 8;
                }
                else
                {
                    return std::nullopt;
                }
                const std::optional<std::uint32_t> reg = compute(source);
                if (!reg)
                {
                    return false;
                }
                AddressForm form;
                const std::optional<x86::Mem> memory = memoryOf(operation.Operands[0], size, form);
                if (!memory)
                {
                    return false;
                }
                inst(id, { *memory, vecOf(*reg) });
                if (!form.Stack)
                {
                    pendMarks(form, size);
                }
                return true;
            }

            // A store's marks, shared with the other stores through the same base and index
            // that lie within a page's length of it: the pages of the lowest one's first byte
            // and the highest one's last are then exactly the pages they wrote. Registers do
            // not change, so marking them all at once, before the block's state can be seen,
            // marks the same pages.
            void pendMarks(const AddressForm& form, std::uint32_t size)
            {
                const std::int64_t first = static_cast<std::int32_t>(form.Displacement);
                const std::int64_t end = first + size;
                const auto same = std::ranges::find_if(m_PendingMarks, [&](const PendingMarks& pending)
                {
                    return pending.Base == form.Base && pending.Index == form.Index && pending.Shift == form.Shift;
                });
                if (same != m_PendingMarks.end())
                {
                    const std::int64_t lowest = std::min(same->First, first);
                    const std::int64_t highest = std::max(same->End, end);
                    if (highest - lowest <= PageSize && lowest >= INT32_MIN && lowest <= INT32_MAX)
                    {
                        same->First = lowest;
                        same->End = highest;
                        return;
                    }
                    markPages(*same);
                    m_PendingMarks.erase(same);
                }
                m_PendingMarks.push_back({ .Base = form.Base, .Index = form.Index, .Shift = form.Shift, .First = first, .End = end });
            }

            void markPages(const PendingMarks& pending)
            {
                const AddressForm form{ .Base = pending.Base, .Index = pending.Index, .Shift = pending.Shift, .Displacement = static_cast<std::uint32_t>(pending.First) };
                const auto size = static_cast<std::uint64_t>(pending.End - pending.First);
                MachineInstruction& prepare = add(Kind::PreparePages);
                prepare.Operands[0] = guestAddress(form);
                prepare.Count = 1;
                prepare.Immediate = size;
                prepare.Writes = maskOf(x86::r8) | maskOf(x86::r11);
                MachineInstruction& mark = add(Kind::MarkPages);
                mark.Immediate = size;
                mark.Reads = maskOf(x86::r8) | maskOf(x86::r11);
            }

            void markThrough(std::uint32_t reg)
            {
                std::erase_if(m_PendingMarks, [&](const PendingMarks& pending)
                {
                    const bool through = pending.Base == reg || pending.Index == reg;
                    if (through)
                    {
                        markPages(pending);
                    }
                    return through;
                });
            }

            void markPending()
            {
                for (const PendingMarks& pending : m_PendingMarks)
                {
                    markPages(pending);
                }
                m_PendingMarks.clear();
            }

            // The ways out.
            bool end(const Operation& operation)
            {
                std::optional<x86::CondCode> condition;
                const std::optional<CountTest> count = operation.Code == Opcode::Branch ? countTestOf(operation.Operands[0]) : std::nullopt;
                if (operation.Code == Opcode::Branch && (!count || count->Flag != Nothing))
                {
                    const std::uint32_t tested = count ? count->Flag : operation.Operands[0];
                    restoreFlags();
                    condition = conditionOf(tested);
                    if (!condition)
                    {
                        // Of flags RFLAGS does not hold yet.
                        if (!reconcileFlags(AllFlags))
                        {
                            return false;
                        }
                        condition = conditionOf(tested);
                    }
                    if (!condition)
                    {
                        return failed(m_Instruction);
                    }
                }
                const bool targetsValue = operation.Code == Opcode::Indirect || operation.Code == Opcode::CallIndirect || operation.Code == Opcode::Return;
                std::optional<std::uint32_t> target;
                if (targetsValue)
                {
                    target = compute(operation.Operands[0]);
                    if (!target)
                    {
                        return failed(m_Instruction);
                    }
                }
                restoreFlags();
                if (!home() || !arrangeX87(m_At + 1, false))
                {
                    return false;
                }
                if (target)
                {
                    copy(x86::r14, gpOf(*target, 64));
                }
                constexpr std::pair<Opcode, Kind> EndingTable[] = {
                    { Opcode::Jump, Kind::Jump },
                    { Opcode::Branch, Kind::Branch },
                    { Opcode::Exit, Kind::Exit },
                    { Opcode::Indirect, Kind::Indirect },
                    { Opcode::Call, Kind::Call },
                    { Opcode::CallIndirect, Kind::Call },
                    { Opcode::Return, Kind::Return },
                    { Opcode::Stop, Kind::Stop },
                };
                Kind kind = Kind::Stop;
                for (const auto& [code, ending] : EndingTable)
                {
                    if (code == operation.Code)
                    {
                        kind = ending;
                    }
                }
                MachineInstruction& ending = add(count ? Kind::CountBranch : kind);
                ending.Reads = AllHomes | (target ? maskOf(x86::r14) : 0);
                ending.Target = static_cast<Address>(operation.Immediate);
                ending.Other = operation.Auxiliary;
                ending.Immediate = operation.Immediate;
                ending.HasTarget = operation.Code != Opcode::CallIndirect;
                if (condition)
                {
                    ending.Condition = *condition;
                }
                if (count)
                {
                    // JECXZ's goes to the target where ECX is zero and on where it is not;
                    // LOOP's on where it is zero, and to the target where it is not, or where
                    // its flag condition holds too.
                    ending.Immediate = count->WhereZero ? operation.Immediate : operation.Auxiliary;
                    if (count->WhereZero)
                    {
                        ending.Target = operation.Auxiliary;
                    }
                    else if (count->Flag == Nothing)
                    {
                        ending.Other = ending.Target;
                    }
                }
                return true;
            }

            // A branch on ECX against zero, which JECXZ takes without the flags: ECX's
            // value where the block leaves is zero (WhereZero), or is not, and where Flag is
            // a value, that holds too.
            struct CountTest
            {
                bool WhereZero = false;
                std::uint32_t Flag = Nothing;
            };

            std::optional<CountTest> countTestOf(std::uint32_t value) const
            {
                const auto ofCount = [&](std::uint32_t compare, Opcode code)
                {
                    const Operation& operation = opOf(compare);
                    if (operation.Code != code)
                    {
                        return false;
                    }
                    const Operation& zero = opOf(operation.Operands[1]);
                    return zero.Code == Opcode::Const && zero.Immediate == 0 && current(operation.Operands[0], slots::ECX);
                };
                const Operation& operation = opOf(value);
                if (ofCount(value, Opcode::Equal))
                {
                    return CountTest{ .WhereZero = true };
                }
                if (ofCount(value, Opcode::NotEqual))
                {
                    return CountTest{};
                }
                if (operation.Code != Opcode::And || opOf(operation.Operands[0]).DataType != Type::I1)
                {
                    return std::nullopt;
                }
                for (std::uint32_t side = 0; side < 2; side++)
                {
                    if (ofCount(operation.Operands[side], Opcode::NotEqual))
                    {
                        return CountTest{ .Flag = operation.Operands[1 - side] };
                    }
                }
                return std::nullopt;
            }

            // Conditions, of the flags RFLAGS holds.
            std::optional<x86::CondCode> conditionOf(std::uint32_t value) const
            {
                const Operation& operation = opOf(value);
                const auto flagOf = [&](std::uint32_t operand) -> std::uint32_t
                {
                    for (std::uint32_t flag = 0; flag < FlagCount; flag++)
                    {
                        if (FlagConditionTable[flag] && holds(flag, operand))
                        {
                            return flag;
                        }
                    }
                    return Nothing;
                };
                if (const std::uint32_t flag = flagOf(value); flag != Nothing)
                {
                    return FlagConditionTable[flag];
                }
                if (operation.Code == Opcode::Not)
                {
                    const std::optional<x86::CondCode> inner = conditionOf(operation.Operands[0]);
                    if (!inner)
                    {
                        return std::nullopt;
                    }
                    return x86::negate_cond(*inner);
                }
                if (operation.Code != Opcode::Xor && operation.Code != Opcode::Or)
                {
                    return std::nullopt;
                }
                // One value may be several flags (a constant CF and OF both hold), so each
                // side is tested for the flag the pair names.
                const auto pair = [&](std::uint32_t first, std::uint32_t second)
                {
                    return (holds(first, operation.Operands[0]) && holds(second, operation.Operands[1])) || (holds(first, operation.Operands[1]) && holds(second, operation.Operands[0]));
                };
                if (operation.Code == Opcode::Xor && pair(Sign, Overflow))
                {
                    return x86::CondCode::kL;
                }
                if (operation.Code == Opcode::Or)
                {
                    if (pair(Carry, Zero))
                    {
                        return x86::CondCode::kBE;
                    }
                    for (std::uint32_t side = 0; side < 2; side++)
                    {
                        if (holds(Zero, operation.Operands[side]) && conditionOf(operation.Operands[1 - side]) == x86::CondCode::kL)
                        {
                            return x86::CondCode::kLE;
                        }
                    }
                }
                return std::nullopt;
            }

            // Values.

            // The virtual register value is computed into, once.
            std::optional<std::uint32_t> compute(std::uint32_t value)
            {
                if (m_Value[value] != Nothing)
                {
                    return m_Value[value];
                }
                const Operation& operation = opOf(value);
                if (isVectorType(operation.DataType))
                {
                    return computeVector(value);
                }
                const std::uint32_t groupAt = m_GroupAt[value];
                if (groupAt != Nothing && m_Groups[groupAt].Kind != Form::None && m_Groups[groupAt].Result == value && !m_Groups[groupAt].Emitted)
                {
                    if (!emitGroup(m_Groups[groupAt]) || m_Value[value] == Nothing)
                    {
                        return std::nullopt;
                    }
                    return m_Value[value];
                }
                const std::uint32_t width = widthOf(operation.DataType);
                if (m_Covered[value])
                {
                    return std::nullopt;
                }
                if (operation.DataType == Type::I64)
                {
                    return compute64(value);
                }
                if (width > 32)
                {
                    return std::nullopt;
                }
                if (operation.DataType == Type::I1)
                {
                    return computeBit(value);
                }
                const auto fresh = [&]
                {
                    return hinted(value);
                };
                std::uint32_t reg = Nothing;
                switch (operation.Code)
                {
                case Opcode::Const:
                    reg = fresh();
                    inst(x86::Inst::kIdMov, { gpOf(reg, 32), Imm(static_cast<std::int64_t>(static_cast<std::uint32_t>(operation.Immediate))) });
                    break;
                case Opcode::DivUnsigned:
                case Opcode::RemUnsigned:
                    return constantDivision(m_Block, operation) ? divideByConstant(value) : std::nullopt;
                case Opcode::GetState: {
                    // The guest's FS base, the thread's KPCR, from its home in the context.
                    if (operation.Immediate == slots::KPCR)
                    {
                        reg = fresh();
                        inst(x86::Inst::kIdMov, { gpOf(reg, 32), slotHome(slots::KPCR) });
                        break;
                    }
                    // TOP's where the epoch began, which a relative epoch's read is, any time
                    // in it, as the host's TOP is tracked.
                    if (operation.Immediate == slots::FPUTop)
                    {
                        if (m_EpochAbsolute || value < m_EpochBegin)
                        {
                            return std::nullopt;
                        }
                        return readTop(value);
                    }
                    // The control word or MXCSR, the host's, while it is still what was read.
                    const std::optional<std::uint32_t> cell = newTemporaryCell();
                    if (!cell || !storeControl(value, spillCell(*cell, width / 8)))
                    {
                        return std::nullopt;
                    }
                    reg = fresh();
                    inst(width == 32 ? x86::Inst::kIdMov : x86::Inst::kIdMovzx, { gpOf(reg, 32), spillCell(*cell, width / 8) });
                    break;
                }
                case Opcode::Load: {
                    AddressForm form;
                    const std::optional<x86::Mem> memory = memoryOf(operation.Operands[0], width / 8, form);
                    if (!memory)
                    {
                        return std::nullopt;
                    }
                    reg = fresh();
                    inst(width == 32 ? x86::Inst::kIdMov : x86::Inst::kIdMovzx, { gpOf(reg, 32), *memory });
                    break;
                }
                case Opcode::Add:
                case Opcode::Sub: {
                    if (const std::optional<std::uint32_t> carried = withCarry(value))
                    {
                        return carried;
                    }
                    // LEA, which leaves the flags alone, where it can compute it.
                    if (width == 32)
                    {
                        AddressForm form;
                        if (splittable(value) && split(value, form))
                        {
                            reg = fresh();
                            inst(x86::Inst::kIdLea, { gpOf(reg, 32), wideAddress(form) });
                            break;
                        }
                    }
                    return clobbering(value);
                }
                case Opcode::And:
                case Opcode::Or:
                    if (const std::optional<std::uint32_t> bit = bitSet(value))
                    {
                        return bit;
                    }
                    return clobbering(value);
                case Opcode::PackF80High: {
                    // The sign and exponent, through a cell FSTP writes: of a value held, where
                    // it is, loaded back where it is still wanted there.
                    const std::optional<std::uint32_t> cell = newTemporaryCell();
                    if (!cell)
                    {
                        return std::nullopt;
                    }
                    const std::optional<std::uint32_t> position = m_X87Above == 0 ? located(operation.Operands[0]) : std::nullopt;
                    if (position)
                    {
                        moveTop(*position);
                        inst(x86::Inst::kIdFstp, { spillCell(*cell, 10) });
                        inst(x86::Inst::kIdFld, { spillCell(*cell, 10) });
                    }
                    else if (pushX87(operation.Operands[0], 0))
                    {
                        inst(x86::Inst::kIdFstp, { spillCell(*cell, 10) });
                    }
                    else
                    {
                        return std::nullopt;
                    }
                    reg = fresh();
                    inst(x86::Inst::kIdMovzx, { gpOf(reg, 32), contextField(offsetof(ThreadContext, FloatSpill) + std::size_t{ *cell } * 16 + 8, 2) });
                    break;
                }
                case Opcode::Xor:
                case Opcode::Neg:
                    return clobbering(value);
                case Opcode::ByteSwap: {
                    const std::optional<std::uint32_t> source = width == 32 ? compute(operation.Operands[0]) : std::nullopt;
                    if (!source)
                    {
                        return std::nullopt;
                    }
                    reg = fresh();
                    copy(gpOf(reg, 64), gpOf(*source, 64));
                    inst(x86::Inst::kIdBswap, { gpOf(reg, 32) });
                    break;
                }
                case Opcode::TrailingZeros:
                case Opcode::LeadingZeros:
                    return bitScan(value);
                case Opcode::Mul: {
                    // IMUL, whose low half is the product's of either sign; a byte's or a
                    // word's in a whole register, whose low bits are theirs.
                    const std::optional<Operand> right = operandOf(operation.Operands[1], 32, true, width == 32);
                    if (!right)
                    {
                        return std::nullopt;
                    }
                    const std::optional<std::uint32_t> product = twoAddress(x86::Inst::kIdImul, value, operation.Operands[0], operation.Operands[1], 32, right);
                    garble(AllFlags);
                    return product;
                }
                case Opcode::Not: {
                    const std::optional<std::uint32_t> source = compute(operation.Operands[0]);
                    if (!source)
                    {
                        return std::nullopt;
                    }
                    reg = fresh();
                    copy(gpOf(reg, 64), gpOf(*source, 64));
                    inst(x86::Inst::kIdNot, { gpOf(reg, width) });
                    break;
                }
                case Opcode::RotateLeft:
                case Opcode::RotateRight:
                    return wide(value);
                case Opcode::ShiftLeft:
                case Opcode::ShiftRight:
                case Opcode::ShiftRightArithmetic: {
                    if (scaleOf(value))
                    {
                        AddressForm form;
                        if (address(value, form))
                        {
                            reg = fresh();
                            inst(x86::Inst::kIdLea, { gpOf(reg, 32), wideAddress(form) });
                            break;
                        }
                    }
                    if (opOf(operation.Operands[1]).Code != Opcode::Const)
                    {
                        return variableShift(value);
                    }
                    if (opOf(operation.Operands[1]).Immediate >= width)
                    {
                        return std::nullopt;
                    }
                    constexpr std::pair<Opcode, InstId> ShiftTable[] = {
                        { Opcode::ShiftLeft, x86::Inst::kIdShl },
                        { Opcode::ShiftRight, x86::Inst::kIdShr },
                        { Opcode::ShiftRightArithmetic, x86::Inst::kIdSar },
                    };
                    InstId id = x86::Inst::kIdNone;
                    for (const auto& [code, form] : ShiftTable)
                    {
                        if (code == operation.Code)
                        {
                            id = form;
                        }
                    }
                    const std::optional<std::uint32_t> shifted = twoAddress(id, value, operation.Operands[0], Nothing, width, Imm(static_cast<std::int64_t>(opOf(operation.Operands[1]).Immediate)));
                    garble(AllFlags);
                    return shifted;
                }
                case Opcode::Truncate:
                case Opcode::Extract: {
                    if (operation.Code == Opcode::Extract && operation.Immediate != 0)
                    {
                        if (const std::optional<std::uint32_t> high = extractHigh(value))
                        {
                            return high;
                        }
                        return extractField(value);
                    }
                    // EDX:EAX's halves, or a 64-bit register's low bits.
                    if (opOf(operation.Operands[0]).DataType == Type::I64)
                    {
                        if (const std::optional<std::uint32_t> half = wide(value))
                        {
                            return half;
                        }
                    }
                    if (operation.Code == Opcode::Extract && operation.Auxiliary != width && operation.Auxiliary != 8 && operation.Auxiliary != 16)
                    {
                        return extractField(value);
                    }
                    const std::optional<std::uint32_t> source = compute(operation.Operands[0]);
                    if (!source)
                    {
                        return std::nullopt;
                    }
                    if (operation.Code == Opcode::Truncate || operation.Auxiliary == width)
                    {
                        // The low bits of the register the value is in.
                        reg = *source;
                        break;
                    }
                    reg = fresh();
                    inst(x86::Inst::kIdMovzx, { gpOf(reg, 32), gpOf(*source, operation.Auxiliary) });
                    break;
                }
                case Opcode::ZeroExtend:
                case Opcode::SignExtend: {
                    const Operation& source = opOf(operation.Operands[0]);
                    const std::uint32_t from = widthOf(source.DataType);
                    if (source.DataType == Type::I1)
                    {
                        if (operation.Code != Opcode::ZeroExtend)
                        {
                            return std::nullopt;
                        }
                        const std::optional<x86::CondCode> condition = m_Value[operation.Operands[0]] == Nothing ? flagCondition(operation.Operands[0]) : std::nullopt;
                        if (!condition)
                        {
                            // The bit as 0 or 1 in a register.
                            const std::optional<std::uint32_t> bit = computeBit(operation.Operands[0]);
                            if (!bit)
                            {
                                return std::nullopt;
                            }
                            reg = *bit;
                            break;
                        }
                        reg = fresh();
                        inst(x86::Inst::kIdMov, { gpOf(reg, 32), Imm(0) });
                        inst(setccOf(*condition), { gpOf(reg, 8) });
                        break;
                    }
                    const InstId id = operation.Code == Opcode::ZeroExtend ? x86::Inst::kIdMovzx : x86::Inst::kIdMovsx;
                    if (from == width)
                    {
                        reg = *compute(operation.Operands[0]);
                        break;
                    }
                    if (source.Code == Opcode::Load && m_Foldable[operation.Operands[0]])
                    {
                        AddressForm form;
                        const std::optional<x86::Mem> memory = memoryOf(source.Operands[0], from / 8, form);
                        if (!memory)
                        {
                            return std::nullopt;
                        }
                        reg = fresh();
                        inst(id, { gpOf(reg, width < 32 ? 32 : width), *memory });
                        break;
                    }
                    const std::optional<std::uint32_t> inner = compute(operation.Operands[0]);
                    if (!inner)
                    {
                        return std::nullopt;
                    }
                    reg = fresh();
                    inst(id, { gpOf(reg, 32), gpOf(*inner, from) });
                    break;
                }
                case Opcode::Insert: {
                    if (operation.Immediate == 8 && operation.Auxiliary == 8 && width == 32)
                    {
                        return insertHighByte(value);
                    }
                    // A register's low byte or word replaced.
                    if (operation.Immediate != 0 || (operation.Auxiliary != 8 && operation.Auxiliary != 16) || width != 32)
                    {
                        return std::nullopt;
                    }
                    const std::optional<std::uint32_t> whole = compute(operation.Operands[0]);
                    if (!whole)
                    {
                        return std::nullopt;
                    }
                    // SETcc into the low byte.
                    const Operation& partOperation = opOf(operation.Operands[1]);
                    if (operation.Auxiliary == 8 && partOperation.Code == Opcode::ZeroExtend && opOf(partOperation.Operands[0]).DataType == Type::I1)
                    {
                        if (const std::optional<x86::CondCode> condition = flagCondition(partOperation.Operands[0]))
                        {
                            reg = fresh();
                            copy(gpOf(reg, 64), gpOf(*whole, 64));
                            inst(setccOf(*condition), { gpOf(reg, 8) });
                            break;
                        }
                    }
                    const std::optional<Operand> part = operandOf(operation.Operands[1], operation.Auxiliary, true, true);
                    if (!part)
                    {
                        return std::nullopt;
                    }
                    // The part's operation, done in place.
                    if (m_Value[value] != Nothing)
                    {
                        return m_Value[value];
                    }
                    reg = fresh();
                    copy(gpOf(reg, 64), gpOf(*whole, 64));
                    inst(x86::Inst::kIdMov, { gpOf(reg, operation.Auxiliary), *part });
                    break;
                }
                case Opcode::FloatToInt: {
                    if (opOf(operation.Operands[0]).DataType == Type::F80)
                    {
                        return integerOfX87(value);
                    }
                    // CVTTSS2SI, or CVTSS2SI where the single is rounded as MXCSR says, which
                    // is the guest's.
                    std::uint32_t single = operation.Operands[0];
                    InstId id = x86::Inst::kIdCvttss2si;
                    const Operation& rounded = opOf(single);
                    if (rounded.Code == Opcode::FRound)
                    {
                        if (!isVectorRounding(rounded.Operands[1]))
                        {
                            return std::nullopt;
                        }
                        id = x86::Inst::kIdCvtss2si;
                        single = rounded.Operands[0];
                    }
                    if (width != 32 || opOf(single).DataType != Type::F32)
                    {
                        return std::nullopt;
                    }
                    const std::optional<Operand> source = vectorOperandOf(single, 4);
                    if (!source)
                    {
                        return std::nullopt;
                    }
                    reg = fresh();
                    inst(id, { gpOf(reg, 32), *source });
                    break;
                }
                case Opcode::ExtractLane:
                    return laneOf(value);
                case Opcode::SignMask: {
                    if (static_cast<bil::LaneFormat>(operation.Auxiliary) != bil::LaneFormat::F32x4)
                    {
                        return std::nullopt;
                    }
                    const std::optional<std::uint32_t> vector = compute(operation.Operands[0]);
                    if (!vector)
                    {
                        return std::nullopt;
                    }
                    reg = fresh();
                    inst(x86::Inst::kIdMovmskps, { gpOf(reg, 32), vecOf(*vector) });
                    break;
                }
                case Opcode::Select: {
                    // The values first, whose code may write RFLAGS; a byte's by a whole
                    // register's CMOV, which has no 8-bit form.
                    const bool narrow = width < 16;
                    const std::uint32_t size = narrow ? 32 : width;
                    const std::optional<std::uint32_t> otherwise = width > 32 ? std::nullopt : compute(operation.Operands[2]);
                    std::optional<Operand> chosen;
                    if (otherwise && narrow)
                    {
                        if (const std::optional<std::uint32_t> chosenReg = compute(operation.Operands[1]))
                        {
                            chosen = gpOf(*chosenReg, size);
                        }
                    }
                    else if (otherwise)
                    {
                        chosen = operandOf(operation.Operands[1], width, false, true);
                    }
                    std::optional<x86::CondCode> condition = chosen ? flagCondition(operation.Operands[0]) : std::nullopt;
                    if (chosen && !condition)
                    {
                        // Any other condition as a bit, tested.
                        const std::optional<std::uint32_t> bit = computeBit(operation.Operands[0]);
                        if (!bit)
                        {
                            return std::nullopt;
                        }
                        inst(x86::Inst::kIdTest, { gpOf(*bit, 32), gpOf(*bit, 32) });
                        garble(AllFlags);
                        condition = x86::CondCode::kNE;
                    }
                    if (!condition)
                    {
                        return std::nullopt;
                    }
                    reg = fresh();
                    copy(gpOf(reg, 64), gpOf(*otherwise, 64));
                    inst(cmovOf(*condition), { gpOf(reg, size), *chosen });
                    break;
                }
                default:
                    return std::nullopt;
                }
                m_Value[value] = reg;
                return reg;
            }

            // x87, on the host's: an f80 is computed on its stack from what it reads where
            // it is used, and kept in a FloatSpill cell where it is used more than once or
            // where what it reads may change before. The host's control word is the guest's,
            // so operations that round in the guest's are its instructions. TOP, the tags and the
            // registers are in the context, read and written there.

            x86::Mem contextField(std::size_t offset, std::uint32_t size) const
            {
                return x86::ptr(x86::r15, static_cast<std::int32_t>(offset), size);
            }

            // A 32-bit slot's home in the context.
            static x86::Mem slotHome(std::uint32_t slot)
            {
                return x86::dword_ptr(x86::r15, static_cast<std::int32_t>(lift::guestLayout().slot(slot).Home.Offset));
            }

            x86::Mem mmxField(std::uint32_t slot) const
            {
                return contextField(offsetof(ThreadContext, MM) + std::size_t{ slot - slots::MM } * 8, 8);
            }

            // Whether value is insertlane(zero, part, 0) of lanes: a scalar moved into a
            // vector of its own, by MOVD or MOVQ.
            bool isZeroVectorWith(std::uint32_t value, bil::LaneFormat lanes, std::uint32_t part) const
            {
                const Operation& operation = opOf(value);
                if (!isLane(value, Opcode::InsertLane, lanes, 0) || operation.Operands[1] != part)
                {
                    return false;
                }
                const Operation& whole = opOf(operation.Operands[0]);
                return whole.Code == Opcode::Const && whole.DataType == Type::V128 && whole.Immediate == 0 && whole.Auxiliary == 0;
            }

            x86::Mem spillCell(std::uint32_t cell, std::uint32_t size) const
            {
                return contextField(offsetof(ThreadContext, FloatSpill) + std::size_t{ cell } * 16, size);
            }

            // Cells kept for the block, from the first up, and for one statement's code, from
            // the last down.
            std::optional<std::uint32_t> newSpillCell()
            {
                if (m_SpillCount + m_TemporaryCount == FloatSpillCount)
                {
                    return std::nullopt;
                }
                return m_SpillCount++;
            }

            std::optional<std::uint32_t> newTemporaryCell()
            {
                if (m_SpillCount + m_TemporaryCount == FloatSpillCount)
                {
                    return std::nullopt;
                }
                m_TemporaryCount++;
                return static_cast<std::uint32_t>(FloatSpillCount - m_TemporaryCount);
            }

            // Whether value is slot's as m_At reads it: read from it, or what the block set it
            // to, with neither another change nor a barrier that names it since.
            bool isCurrent(std::uint32_t value, std::uint32_t slot) const
            {
                for (std::uint32_t i = m_At; i-- > 0;)
                {
                    const Operation& operation = m_Ops[i];
                    if (operation.Code == Opcode::SetState && operation.Immediate == slot)
                    {
                        const std::uint32_t set = operation.Operands[0];
                        return set == value || (opOf(set).Code == Opcode::Const && opOf(value).Code == Opcode::Const && opOf(set).Immediate == opOf(value).Immediate);
                    }
                    if (i == value)
                    {
                        return operation.Code == Opcode::GetState && operation.Immediate == slot;
                    }
                    if (operation.Code == Opcode::Barrier && bil::namesSlot(operation, slot))
                    {
                        return false;
                    }
                }
                return false;
            }

            // The constant the block last set slot to, where it still has it.
            std::optional<std::uint64_t> currentConstant(std::uint32_t slot) const
            {
                for (std::uint32_t i = m_At; i-- > 0;)
                {
                    const Operation& operation = m_Ops[i];
                    if (operation.Code == Opcode::SetState && operation.Immediate == slot)
                    {
                        const Operation& set = opOf(operation.Operands[0]);
                        return set.Code == Opcode::Const ? std::optional<std::uint64_t>(set.Immediate) : std::nullopt;
                    }
                    if (operation.Code == Opcode::Barrier && bil::namesSlot(operation, slot))
                    {
                        return std::nullopt;
                    }
                }
                return std::nullopt;
            }

            // Whether value is a rounding control field of slot as it is now: extracted from
            // it, or the constant the passes made of it.
            bool isRoundingOf(std::uint32_t value, std::uint32_t slot, std::uint32_t at) const
            {
                const Operation& mode = opOf(value);
                if (mode.Code == Opcode::Const)
                {
                    const std::optional<std::uint64_t> word = currentConstant(slot);
                    return word && ((*word >> at) & 3) == mode.Immediate;
                }
                return mode.Code == Opcode::Extract && mode.Immediate == at && mode.Auxiliary == 2 && isCurrent(mode.Operands[0], slot);
            }

            // Whether value is the control word's rounding control, as FRound takes it.
            bool isX87Rounding(std::uint32_t value) const
            {
                return isRoundingOf(value, slots::FPUControl, 10);
            }

            // Whether guest memory or an x87 register may change after from and before to.
            bool clobberedBetween(std::uint32_t from, std::uint32_t to) const
            {
                constexpr Opcode WriteTable[] = { Opcode::Store, Opcode::AtomicRMW, Opcode::CmpXchg, Opcode::Barrier, Opcode::Fence, Opcode::SetStateAt };
                for (std::uint32_t i = from + 1; i < to; i++)
                {
                    const Operation& operation = m_Ops[i];
                    const bool writes = std::ranges::find(WriteTable, operation.Code) != std::end(WriteTable);
                    if (writes || (operation.Code == Opcode::SetState && isFloatRegisterSlot(static_cast<std::uint32_t>(operation.Immediate))))
                    {
                        return true;
                    }
                }
                return false;
            }

            // Whether an f80 may be computed where it is used: its one use, or every use of
            // a register's read, comes before what it reads may change. That is as late as
            // the last operation that may push it: a use computed where it is used in turn, such
            // as a status word the block's end writes, computes it there.
            bool fusable(std::uint32_t value) const
            {
                if (fusableWhereRead(value))
                {
                    return true;
                }
                // Or it is a rounding FISTP does, its one use, of an f80 the block keeps,
                // which no write changes.
                const Operation& operation = opOf(value);
                if (operation.Code != Opcode::FRound || m_Users[value] != 1 || m_Ops[m_User[value]].Code != Opcode::FloatToInt)
                {
                    return false;
                }
                const std::uint32_t operandCount = bil::info(operation.Code).OperandCount;
                for (std::uint32_t operand = 0; operand < operandCount; operand++)
                {
                    const Operation& from = opOf(operation.Operands[operand]);
                    if (from.DataType == Type::F80 ? fusableWhereRead(operation.Operands[operand]) : from.Code == Opcode::GetState || from.Code == Opcode::GetStateAt || from.Code == Opcode::Load)
                    {
                        return false;
                    }
                }
                return true;
            }

            // Whether value may be computed where it is used, from what it reads there.
            bool fusableWhereRead(std::uint32_t value) const
            {
                const Operation& operation = opOf(value);
                if (operation.Code == Opcode::Const || m_Users[value] == 0)
                {
                    return true;
                }
                const bool read = operation.Code == Opcode::GetState || operation.Code == Opcode::GetStateAt;
                // A single, a double or an integer from memory is its x87 instruction's
                // memory operand wherever it is used, which costs it nothing to read again.
                const bool loaded = (operation.Code == Opcode::FConvert || operation.Code == Opcode::IntToFloat) && opOf(operation.Operands[0]).Code == Opcode::Load && m_Foldable[operation.Operands[0]];
                // So is a sign FABS or FCHS changes of a register's read, by one instruction,
                // which the read, kept as long as its users want it, is there for.
                if ((operation.Code == Opcode::FAbs || operation.Code == Opcode::FNeg) && opOf(operation.Operands[0]).Code == Opcode::GetStateAt)
                {
                    return true;
                }
                return (m_Users[value] == 1 || read || loaded) && !clobberedBetween(loaded ? operation.Operands[0] : value, std::max(lastUse(value), m_Reach[value]));
            }

            // The last operation that computes value where it is used. A single or double narrowed
            // from it is too, wherever that is used: a reload the passes forwarded pushes it
            // again, as FSTP and FLD would round it.
            std::uint32_t lastUse(std::uint32_t value) const
            {
                return m_LastUse[value];
            }

            // The host's x87 holds the guest's (see execute/amd64/FloatState.hpp). Selection
            // keeps a model of it by position: a register's physical number less the
            // guest's TOP where the epoch began, modulo 8. An epoch runs from the block's
            // start, a hook's barrier, the end of an instruction the generic lowering runs, or
            // the first operation that names a register by its physical number, from a TOP made
            // constant (see rebaseX87), to the next, where the host's x87 is made the
            // guest's as the epoch leaves it. Within it, TOP, the tags and the registers are
            // resolved to positions from the operations that compute them from TOP's at the epoch's
            // start, without code; the host's registers hold the guest's, f80s the block keeps,
            // and nothing, the allocator's own values only where the guest's are empty. The
            // guest never overflows the stack: a register it pushes onto is empty, and one it
            // pushes onto before it reads or frees it, above where TOP began, is empty where
            // the epoch begins.

            // A TOP, or a register's position, as an operation computes it from TOP's where the
            // epoch began: that plus Offset, modulo 8; from zero in an absolute epoch.
            struct TopForm
            {
                std::int32_t Offset = 0;
            };

            std::optional<TopForm> topForm(std::uint32_t value) const
            {
                return topForm(value, m_EpochAbsolute);
            }

            // As an epoch computes it whose TOP is zero where absolute; else from TOP's where
            // it began.
            std::optional<TopForm> topForm(std::uint32_t value, bool absolute) const
            {
                const Operation& operation = opOf(value);
                switch (operation.Code)
                {
                case Opcode::GetState:
                    if (operation.Immediate != slots::FPUTop || value < m_EpochBegin || absolute)
                    {
                        return std::nullopt;
                    }
                    return TopForm{};
                case Opcode::Const:
                    if (!absolute)
                    {
                        return std::nullopt;
                    }
                    return TopForm{ .Offset = static_cast<std::int32_t>(operation.Immediate & (RegisterCount - 1)) };
                case Opcode::Add:
                case Opcode::Sub: {
                    const Operation& by = opOf(operation.Operands[1]);
                    std::optional<TopForm> form = topForm(operation.Operands[0], absolute);
                    if (by.Code != Opcode::Const || !form)
                    {
                        return std::nullopt;
                    }
                    const auto amount = static_cast<std::int32_t>(static_cast<std::uint32_t>(by.Immediate));
                    form->Offset += operation.Code == Opcode::Add ? amount : -amount;
                    return form;
                }
                case Opcode::And:
                    return isConstant(operation.Operands[1], RegisterCount - 1) ? topForm(operation.Operands[0], absolute) : std::nullopt;
                case Opcode::Truncate:
                case Opcode::ZeroExtend:
                    return topForm(operation.Operands[0], absolute);
                default:
                    return std::nullopt;
                }
            }

            // Whether operation names a register, or writes TOP, by a physical number, which an
            // epoch from TOP's where it began does not resolve: where the guest's TOP is
            // made a constant, as FNINIT and MMX instructions make it.
            bool isPhysical(const Operation& operation) const
            {
                if ((operation.Code == Opcode::GetStateAt || operation.Code == Opcode::SetStateAt) && operation.Immediate == slots::FPR)
                {
                    return !topForm(operation.Operands[0], false) && topForm(operation.Operands[0], true);
                }
                if ((operation.Code == Opcode::GetState || operation.Code == Opcode::SetState) && isFloatRegisterSlot(static_cast<std::uint32_t>(operation.Immediate)))
                {
                    return true;
                }
                return operation.Code == Opcode::SetState && operation.Immediate == slots::FPUTop && !topForm(operation.Operands[0], false) && topForm(operation.Operands[0], true);
            }

            // Whether a register's position is the TOP a push moves to: TOP less one, masked.
            bool isPush(std::uint32_t value) const
            {
                const Operation* operation = &opOf(value);
                while (operation->Code == Opcode::Truncate || operation->Code == Opcode::ZeroExtend || (operation->Code == Opcode::And && isConstant(operation->Operands[1], RegisterCount - 1) && opOf(operation->Operands[0]).Code == Opcode::And))
                {
                    operation = &opOf(operation->Operands[0]);
                }
                return operation->Code == Opcode::And && isConstant(operation->Operands[1], RegisterCount - 1) && opOf(operation->Operands[0]).Code == Opcode::Add && isConstant(opOf(operation->Operands[0]).Operands[1], 0xFFFFFFFF);
            }

            // Tag bits by position, as an operation computes them: one register's bit, its
            // position's offset and whether a push moves TOP to it.
            struct MaskForm
            {
                std::uint8_t Bits = 0;
                std::int32_t Offset = 0;
                bool Push = false;
            };

            std::optional<MaskForm> maskForm(std::uint32_t value) const
            {
                const Operation& operation = opOf(value);
                switch (operation.Code)
                {
                case Opcode::Const: {
                    // None or all are any epoch's.
                    const auto bits = static_cast<std::uint8_t>(operation.Immediate);
                    if (bits != 0 && bits != 0xFF && !m_EpochAbsolute)
                    {
                        return std::nullopt;
                    }
                    return MaskForm{ .Bits = bits };
                }
                case Opcode::ShiftLeft: {
                    const std::optional<TopForm> position = topForm(operation.Operands[1]);
                    if (!isConstant(operation.Operands[0], 1) || !position)
                    {
                        return std::nullopt;
                    }
                    return MaskForm{ .Bits = static_cast<std::uint8_t>(1u << (position->Offset & (RegisterCount - 1))), .Offset = position->Offset, .Push = isPush(operation.Operands[1]) };
                }
                case Opcode::Not: {
                    const std::optional<MaskForm> form = maskForm(operation.Operands[0]);
                    return form ? std::optional<MaskForm>(MaskForm{ .Bits = static_cast<std::uint8_t>(~form->Bits) }) : std::nullopt;
                }
                case Opcode::And:
                case Opcode::Or: {
                    const std::optional<MaskForm> left = maskForm(operation.Operands[0]);
                    const std::optional<MaskForm> right = maskForm(operation.Operands[1]);
                    if (!left || !right)
                    {
                        return std::nullopt;
                    }
                    return MaskForm{ .Bits = static_cast<std::uint8_t>(operation.Code == Opcode::And ? left->Bits & right->Bits : left->Bits | right->Bits) };
                }
                default:
                    return std::nullopt;
                }
            }

            // The tags, as an operation computes them from the tags where the epoch began: those
            // Keep keeps, and those Set sets valid.
            struct TagForm
            {
                std::uint8_t Keep = 0xFF;
                std::uint8_t Set = 0;
            };

            std::optional<TagForm> tagForm(std::uint32_t value) const
            {
                const Operation& operation = opOf(value);
                switch (operation.Code)
                {
                case Opcode::GetState:
                    if (operation.Immediate != slots::FPUTags || value < m_EpochBegin)
                    {
                        return std::nullopt;
                    }
                    return TagForm{};
                case Opcode::Const: {
                    const std::optional<MaskForm> mask = maskForm(value);
                    return mask ? std::optional<TagForm>(TagForm{ .Keep = 0, .Set = mask->Bits }) : std::nullopt;
                }
                case Opcode::Or:
                case Opcode::And: {
                    std::optional<TagForm> tags = tagForm(operation.Operands[0]);
                    const std::optional<MaskForm> mask = maskForm(operation.Operands[1]);
                    if (!tags || !mask)
                    {
                        return std::nullopt;
                    }
                    if (operation.Code == Opcode::Or)
                    {
                        tags->Set |= mask->Bits;
                    }
                    else
                    {
                        tags->Keep &= mask->Bits;
                        tags->Set &= mask->Bits;
                    }
                    return tags;
                }
                default:
                    return std::nullopt;
                }
            }

            // The position of the x87 register a getstate, setstate, getstateat or setstateat
            // names: a physical number only where TOP is zero.
            std::optional<std::uint32_t> positionOf(const Operation& operation) const
            {
                if (operation.Code == Opcode::GetStateAt || operation.Code == Opcode::SetStateAt)
                {
                    const std::optional<TopForm> form = operation.Immediate == slots::FPR ? topForm(operation.Operands[0]) : std::nullopt;
                    return form ? std::optional<std::uint32_t>(static_cast<std::uint32_t>(form->Offset) & (RegisterCount - 1)) : std::nullopt;
                }
                return m_EpochAbsolute ? std::optional<std::uint32_t>(static_cast<std::uint32_t>(operation.Immediate - slots::FPR)) : std::nullopt;
            }

            bool isRegisterRead(const Operation& operation) const
            {
                return (operation.Code == Opcode::GetStateAt && operation.Immediate == slots::FPR) || (operation.Code == Opcode::GetState && isFloatRegisterSlot(static_cast<std::uint32_t>(operation.Immediate)));
            }

            bool isRegisterWrite(const Operation& operation) const
            {
                return (operation.Code == Opcode::SetStateAt && operation.Immediate == slots::FPR) || (operation.Code == Opcode::SetState && isFloatRegisterSlot(static_cast<std::uint32_t>(operation.Immediate)));
            }

            // What the guest has at a position where the epoch ends.
            enum class FinalTag : std::uint8_t
            {
                Empty,
                Valid,
                // As it was where the epoch began.
                Entry
            };

            FinalTag finalTag(std::uint32_t position) const
            {
                const auto bit = static_cast<std::uint8_t>(1u << position);
                if ((m_FinalTags.Set & bit) != 0)
                {
                    return FinalTag::Valid;
                }
                return (m_FinalTags.Keep & bit) != 0 ? FinalTag::Entry : FinalTag::Empty;
            }

            // Begins an epoch at operation at, with the host's x87 the guest's, TOP zero where
            // absolute, the registers tagged empty where empty says so: what it does to the
            // guest's x87, looked at up to its end, which is at an operation that names a register
            // physically where it is not absolute (see rebaseX87).
            void beginEpoch(std::uint32_t at, bool absolute, bool empty)
            {
                m_EpochBegin = at;
                m_EpochAbsolute = absolute;
                m_EpochPending = false;
                m_EpochRebase = false;
                m_TagsWanted = false;
                m_TagsCell = Nothing;
                m_X87.fill(X87Slot{ .Kind = empty ? X87Kind::Empty : X87Kind::Original });
                m_X87Top = 0;
                m_GuestTop = 0;
                m_Target.fill(Nothing);
                m_EntryValue.fill(Nothing);
                m_EntryReach.fill(0);
                m_FinalTags = TagForm{};
                std::array<std::uint32_t, RegisterCount> written;
                written.fill(Nothing);
                std::uint8_t touched = 0;
                std::uint8_t pushed = 0;
                std::uint32_t tags = Nothing;
                std::uint32_t end = at;
                for (; end < m_Ops.size(); end++)
                {
                    const Operation& operation = m_Ops[end];
                    if (end != at && m_InstructionOf[end] != m_InstructionOf[end - 1])
                    {
                        const BlockInstruction& instruction = m_Instructions[m_InstructionOf[end]];
                        if (instruction.Barrier || instruction.GenericLowering)
                        {
                            break;
                        }
                    }
                    if (!m_EpochAbsolute && isPhysical(operation))
                    {
                        m_EpochRebase = true;
                        break;
                    }
                    if (!m_EpochAbsolute && operation.Code == Opcode::GetState && operation.Immediate == slots::FPUTags && m_Needed[end])
                    {
                        m_TagsWanted = true;
                    }
                    if (operation.Code == Opcode::SetState && operation.Immediate == slots::FPUTags)
                    {
                        tags = operation.Operands[0];
                    }
                    if (isRegisterRead(operation))
                    {
                        const std::optional<std::uint32_t> position = positionOf(operation);
                        if (!position)
                        {
                            continue;
                        }
                        touched |= static_cast<std::uint8_t>(1u << *position);
                        // A read of what the epoch wrote there is that value; of what it
                        // began with, the first such read.
                        std::uint32_t same = Nothing;
                        if (written[*position] != Nothing)
                        {
                            const Operation& write = m_Ops[written[*position]];
                            same = write.Code == Opcode::SetStateAt ? write.Operands[1] : write.Operands[0];
                            m_X87Placed[written[*position]] = true;
                        }
                        else if (m_EntryValue[*position] != Nothing)
                        {
                            same = m_EntryValue[*position];
                        }
                        else
                        {
                            m_EntryValue[*position] = end;
                        }
                        if (same != Nothing)
                        {
                            m_X87Alias[end] = same;
                            m_Reach[same] = std::max({ m_Reach[same], m_Reach[end], end });
                        }
                        if (written[*position] == Nothing)
                        {
                            m_EntryReach[*position] = std::max({ m_EntryReach[*position], m_Reach[end], end });
                        }
                        continue;
                    }
                    if (isRegisterWrite(operation))
                    {
                        const std::optional<std::uint32_t> position = positionOf(operation);
                        if (position)
                        {
                            written[*position] = end;
                            if (operation.Code != Opcode::SetStateAt || !isPush(operation.Operands[0]))
                            {
                                touched |= static_cast<std::uint8_t>(1u << *position);
                            }
                        }
                        continue;
                    }
                    // A tag set valid by a push onto a register nothing read or freed before,
                    // above where TOP began; and the tags set empty.
                    if ((operation.Code == Opcode::Or || operation.Code == Opcode::And) && operation.DataType == Type::I8 && tagForm(end))
                    {
                        const std::optional<MaskForm> mask = maskForm(operation.Operands[1]);
                        if (!mask)
                        {
                            continue;
                        }
                        if (operation.Code == Opcode::Or)
                        {
                            if (mask->Push && mask->Offset < 0 && (touched & mask->Bits) == 0)
                            {
                                pushed |= mask->Bits;
                            }
                            touched |= mask->Bits;
                        }
                        else
                        {
                            touched |= static_cast<std::uint8_t>(~mask->Bits);
                        }
                    }
                }
                m_EpochEnd = end;
                if (tags != Nothing)
                {
                    // Where they are not resolved, the setstate's selection fails.
                    m_FinalTags = tagForm(tags).value_or(TagForm{ .Keep = 0, .Set = 0xFF });
                }
                else if (overwritesX87(end))
                {
                    // None: the instruction the generic lowering runs next replaces them.
                    m_FinalTags = TagForm{ .Keep = 0, .Set = 0 };
                }
                m_EntryFinal = 0;
                for (std::uint32_t position = 0; position < RegisterCount; position++)
                {
                    const auto bit = static_cast<std::uint8_t>(1u << position);
                    if ((pushed & bit) != 0 && m_X87[position].Kind == X87Kind::Original)
                    {
                        m_X87[position].Kind = X87Kind::Empty;
                    }
                    if (written[position] != Nothing && finalTag(position) != FinalTag::Empty)
                    {
                        m_X87Placed[written[position]] = true;
                    }
                    if (written[position] == Nothing && finalTag(position) != FinalTag::Empty && m_X87[position].Kind == X87Kind::Original)
                    {
                        m_EntryFinal |= bit;
                    }
                }
                // The entry reads' values are found where the selection reads them first.
                m_FirstEntryRead = m_EntryValue;
                m_EntryValue.fill(Nothing);
            }

            // Whether the instruction the generic lowering runs from operation at writes the x87's
            // registers and tags without reading them, as FRSTOR does: its barriers say so.
            bool overwritesX87(std::uint32_t at) const
            {
                if (at >= m_Ops.size() || !m_Instructions[m_InstructionOf[at]].GenericLowering || m_Ops[at].Code != Opcode::Barrier)
                {
                    return false;
                }
                std::uint32_t last = at;
                while (last + 1 < m_Ops.size() && m_InstructionOf[last + 1] == m_InstructionOf[at])
                {
                    last++;
                }
                const Operation& before = m_Ops[at];
                const Operation& after = m_Ops[last];
                return last != at && after.Code == Opcode::Barrier && !bil::namesSlot(before, slots::FPUTags) && !bil::namesSlot(before, slots::FPR) && bil::namesSlot(after, slots::FPUTags) && bil::namesSlot(after, slots::FPR);
            }

            std::uint32_t canonical(std::uint32_t value) const
            {
                while (value != Nothing && m_X87Alias[value] != Nothing)
                {
                    value = m_X87Alias[value];
                }
                return value;
            }

            // The position of a host register that holds value, if any.
            std::optional<std::uint32_t> located(std::uint32_t value) const
            {
                value = canonical(value);
                for (std::uint32_t position = 0; position < RegisterCount; position++)
                {
                    if (m_X87[position].Kind == X87Kind::Held && m_X87[position].Value == value)
                    {
                        return position;
                    }
                }
                return std::nullopt;
            }

            // Whether value is held at a position other than position.
            bool heldElsewhere(std::uint32_t value, std::uint32_t position) const
            {
                for (std::uint32_t other = 0; other < RegisterCount; other++)
                {
                    if (other != position && m_X87[other].Kind == X87Kind::Held && m_X87[other].Value == value)
                    {
                        return true;
                    }
                }
                return false;
            }

            bool isTarget(std::uint32_t value) const
            {
                return std::ranges::find(m_Target, value) != m_Target.end();
            }

            // Whether what a held register has is still wanted there or somewhere: used
            // after now, or now where the statement at m_At is being selected, the guest's
            // where the epoch ends, or the entry value the guest keeps.
            bool wanted(std::uint32_t position, bool during = false) const
            {
                const X87Slot& slot = m_X87[position];
                if (slot.Kind != X87Kind::Held)
                {
                    return slot.Kind == X87Kind::Original && ((m_EntryFinal >> position) & 1) != 0;
                }
                if (heldElsewhere(slot.Value, position))
                {
                    return slot.Entry && ((m_EntryFinal >> position) & 1) != 0;
                }
                return m_Reach[slot.Value] > m_At || (during && m_Reach[slot.Value] == m_At) || isTarget(slot.Value) || (slot.Entry && ((m_EntryFinal >> position) & 1) != 0);
            }

            // ST's number for position, under values pushed above the host's TOP.
            std::uint32_t stackNumber(std::uint32_t position, std::uint32_t under = 0) const
            {
                return static_cast<std::uint32_t>(static_cast<std::int32_t>(position) - m_X87Top + static_cast<std::int32_t>(under)) & (RegisterCount - 1);
            }

            std::uint32_t topPosition() const
            {
                return static_cast<std::uint32_t>(m_X87Top) & (RegisterCount - 1);
            }

            // The host's TOP moved to position, by FINCSTP or FDECSTP, which leave the tags.
            void moveTop(std::uint32_t position)
            {
                const std::uint32_t by = (position - topPosition()) & (RegisterCount - 1);
                for (std::uint32_t i = 0; i < (by <= 4 ? by : RegisterCount - by); i++)
                {
                    inst(by <= 4 ? x86::Inst::kIdFincstp : x86::Inst::kIdFdecstp, {});
                }
                m_X87Top = static_cast<std::int32_t>(position);
            }

            // The register at position tagged empty: popped where it is the top.
            void freeX87(std::uint32_t position)
            {
                if (position == topPosition())
                {
                    inst(x86::Inst::kIdFstp, { x86::st0 });
                    m_X87Top++;
                }
                else
                {
                    inst(x86::Inst::kIdFfree, { x86::st(stackNumber(position)) });
                }
                m_X87[position] = X87Slot{ .Kind = X87Kind::Empty };
            }

            // value pushed above the host's TOP, held there.
            void holdPushed(std::uint32_t value)
            {
                m_X87Top--;
                m_X87[topPosition()] = X87Slot{ .Kind = X87Kind::Held, .Value = canonical(value) };
            }

            // The held value at position moved into a cell, its register empty.
            bool spillX87(std::uint32_t position)
            {
                const std::uint32_t value = m_X87[position].Value;
                if (m_Spill[value] == Nothing && !heldElsewhere(value, position))
                {
                    const std::optional<std::uint32_t> cell = newSpillCell();
                    if (!cell)
                    {
                        return false;
                    }
                    moveTop(position);
                    m_Spill[value] = *cell;
                    inst(x86::Inst::kIdFstp, { spillCell(*cell, 10) });
                    m_X87Top++;
                    m_X87[position] = X87Slot{ .Kind = X87Kind::Empty };
                    return true;
                }
                freeX87(position);
                return true;
            }

            // Frees the registers nothing wants: after the statement at m_At, or during it,
            // where it wants room, those the epoch began with as well, but none it uses;
            // whether it freed any.
            bool freeUnwanted(bool during)
            {
                bool freed = false;
                for (std::uint32_t position = 0; position < RegisterCount; position++)
                {
                    const X87Slot& slot = m_X87[position];
                    const bool dead = slot.Kind == X87Kind::Held ? !wanted(position, during) : slot.Kind == X87Kind::Original && during && !wanted(position) && m_EntryReach[position] < m_At && m_FirstEntryRead[position] == Nothing;
                    if (dead)
                    {
                        freeX87(position);
                        freed = true;
                    }
                }
                return freed;
            }

            // After the statement at m_At, the values held that nothing wants after.
            void dropDeadX87()
            {
                freeUnwanted(false);
            }

            // Whether the registers from position up, count of them, are empty.
            bool emptyFrom(std::uint32_t position, std::uint32_t count) const
            {
                for (std::uint32_t i = 0; i < count; i++)
                {
                    if (m_X87[(position - i) & (RegisterCount - 1)].Kind != X87Kind::Empty)
                    {
                        return false;
                    }
                }
                return true;
            }

            // Room above the host's TOP for code that pushes need values at most: TOP moved
            // to the empty registers nearest it, made where there are none by freeing those
            // nothing wants, then by moving values into cells, those wanted latest first.
            bool roomX87(std::uint32_t need)
            {
                if (need > RegisterCount)
                {
                    return false;
                }
                for (;;)
                {
                    if (emptyFrom((topPosition() - 1) & (RegisterCount - 1), need))
                    {
                        return true;
                    }
                    std::optional<std::uint32_t> best;
                    std::uint32_t bestMoves = RegisterCount;
                    for (std::uint32_t position = 0; position < RegisterCount; position++)
                    {
                        if (!emptyFrom(position, need))
                        {
                            continue;
                        }
                        const std::uint32_t by = (position + 1 - topPosition()) & (RegisterCount - 1);
                        const std::uint32_t moves = by <= 4 ? by : RegisterCount - by;
                        if (moves < bestMoves)
                        {
                            best = position;
                            bestMoves = moves;
                        }
                    }
                    if (best)
                    {
                        moveTop((*best + 1) & (RegisterCount - 1));
                        return true;
                    }
                    if (freeUnwanted(true))
                    {
                        continue;
                    }
                    std::optional<std::uint32_t> victim;
                    for (std::uint32_t position = 0; position < RegisterCount; position++)
                    {
                        if (m_X87[position].Kind == X87Kind::Held && (!victim || m_Reach[m_X87[position].Value] > m_Reach[m_X87[*victim].Value]))
                        {
                            victim = position;
                        }
                    }
                    if (!victim || !spillX87(*victim))
                    {
                        return false;
                    }
                }
            }

            // The f80 at value, computed now and kept where it is not fusable: on the host's
            // x87.
            bool keepX87(std::uint32_t value)
            {
                if (!m_Needed[value] || fusable(value) || kept(value))
                {
                    return true;
                }
                if (computeOver(value))
                {
                    return true;
                }
                if (!pushX87(value, 0))
                {
                    return false;
                }
                holdPushed(value);
                return true;
            }

            // value computed now over an operand nothing wants after, as the guest's
            // instruction computes it: one held, or one computed where it is used that can be
            // computed so in turn. Its position, where it is.
            std::optional<std::uint32_t> computeOver(std::uint32_t value)
            {
                const Operation& operation = opOf(value);
                const std::uint32_t count = std::min<std::uint32_t>(bil::info(operation.Code).OperandCount, 2);
                for (std::uint32_t operand = 0; operand < count; operand++)
                {
                    const std::uint32_t from = operation.Operands[operand];
                    if (opOf(from).DataType != Type::F80)
                    {
                        continue;
                    }
                    std::optional<std::uint32_t> position = located(from);
                    if (!position && !kept(from) && fusable(from))
                    {
                        position = computeOver(from);
                    }
                    if (position && consumable(from, *position) && computeInPlace(*position, value))
                    {
                        return position;
                    }
                }
                return std::nullopt;
            }

            // Whether the f80 at value is kept, on the host's x87 or in a cell, rather than
            // computed where it is used.
            bool kept(std::uint32_t value) const
            {
                value = canonical(value);
                return m_Spill[value] != Nothing || located(value).has_value();
            }

            // The ST number of a value held on the host's x87, under what is pushed above.
            std::optional<std::uint32_t> stackIndex(std::uint32_t value) const
            {
                const std::optional<std::uint32_t> position = located(value);
                return position ? std::optional<std::uint32_t>(stackNumber(*position)) : std::nullopt;
            }

            // A read of an x87 register: of what the epoch wrote there, or began with, which
            // the first read finds where the guest has it.
            bool readX87()
            {
                const Operation& operation = m_Ops[m_At];
                const std::optional<std::uint32_t> position = positionOf(operation);
                if (!position)
                {
                    return !m_Needed[m_At] || failed(m_Instruction);
                }
                if (m_X87Alias[m_At] != Nothing)
                {
                    return true;
                }
                X87Slot& slot = m_X87[*position];
                if (slot.Kind != X87Kind::Original || m_FirstEntryRead[*position] != m_At)
                {
                    return failed(m_Instruction);
                }
                slot = X87Slot{ .Kind = X87Kind::Held, .Value = m_At, .Entry = true };
                m_EntryValue[*position] = m_At;
                return true;
            }

            // What the register at position holds moved away where it is still wanted: into
            // an empty register, or a cell.
            bool vacateX87(std::uint32_t position)
            {
                const X87Slot slot = m_X87[position];
                if (slot.Kind != X87Kind::Held || !wanted(position) || heldElsewhere(slot.Value, position))
                {
                    return true;
                }
                for (std::uint32_t other = 0; other < RegisterCount; other++)
                {
                    if (m_X87[other].Kind == X87Kind::Empty)
                    {
                        moveTop(position);
                        inst(x86::Inst::kIdFst, { x86::st(stackNumber(other)) });
                        m_X87[other] = X87Slot{ .Kind = X87Kind::Held, .Value = slot.Value };
                        return true;
                    }
                }
                return spillX87(position);
            }

            // Where an operand of an operation computed into position is: there, and wanted nowhere
            // after, so the operation may write over it.
            bool consumable(std::uint32_t value, std::uint32_t position) const
            {
                const X87Slot& slot = m_X87[position];
                return slot.Kind == X87Kind::Held && slot.Value == canonical(value) && (heldElsewhere(slot.Value, position) || (m_Reach[slot.Value] <= m_At && !isTarget(slot.Value) && !(slot.Entry && ((m_EntryFinal >> position) & 1) != 0)));
            }

            // value computed in place at position, over an operand there: as the guest's
            // instruction on its stack does.
            bool computeInPlace(std::uint32_t position, std::uint32_t value)
            {
                const Operation& operation = opOf(value);
                constexpr std::pair<Opcode, InstId> UnaryTable[] = { { Opcode::FNeg, x86::Inst::kIdFchs }, { Opcode::FAbs, x86::Inst::kIdFabs }, { Opcode::FSin, x86::Inst::kIdFsin }, { Opcode::FCos, x86::Inst::kIdFcos } };
                const auto unary = std::ranges::find(UnaryTable, operation.Code, &std::pair<Opcode, InstId>::first);
                const bool current = (operation.Code == Opcode::FSqrt && isCurrent(operation.Operands[1], slots::FPUControl)) || (operation.Code == Opcode::FRound && isX87Rounding(operation.Operands[1]));
                if (unary != std::end(UnaryTable) || current)
                {
                    if (!consumable(operation.Operands[0], position))
                    {
                        return false;
                    }
                    moveTop(position);
                    inst(unary != std::end(UnaryTable) ? unary->second : operation.Code == Opcode::FSqrt ? x86::Inst::kIdFsqrt
                                                                                                         : x86::Inst::kIdFrndint,
                         {});
                    m_X87[position] = X87Slot{ .Kind = X87Kind::Held, .Value = value };
                    return true;
                }
                if (operation.Code == Opcode::Select)
                {
                    return selectInPlace(position, value);
                }
                const auto form = std::ranges::find(X87ArithmeticTable, operation.Code, &X87Arithmetic::Code);
                if (form == std::end(X87ArithmeticTable) || !isCurrent(operation.Operands[2], slots::FPUControl) || logarithmic(operation))
                {
                    return false;
                }
                // The operand over which it is computed, and the other.
                const bool left = consumable(operation.Operands[0], position);
                if (!left && !consumable(operation.Operands[1], position))
                {
                    return false;
                }
                const std::uint32_t other = canonical(operation.Operands[left ? 1 : 0]);
                const InstId id = left ? form->Real : form->Reversed;
                const InstId popping = left ? form->Popping : form->ReversedPopping;
                const std::optional<std::uint32_t> at = located(other);
                // The other at the host's TOP: into the register at position, popped where
                // nothing wants it after.
                if (at && *at == topPosition() && *at != position)
                {
                    const bool pop = consumable(other, *at);
                    if (pop)
                    {
                        inst(popping, { x86::st(stackNumber(position)) });
                    }
                    else
                    {
                        inst(id, { x86::st(stackNumber(position)), x86::st0 });
                    }
                    if (pop)
                    {
                        m_X87[*at] = X87Slot{ .Kind = X87Kind::Empty };
                        m_X87Top++;
                    }
                    m_X87[position] = X87Slot{ .Kind = X87Kind::Held, .Value = value };
                    return true;
                }
                if (at)
                {
                    moveTop(position);
                    inst(id, { x86::st0, x86::st(stackNumber(*at)) });
                    m_X87[position] = X87Slot{ .Kind = X87Kind::Held, .Value = value };
                    return true;
                }
                if (fromMemory(other))
                {
                    moveTop(position);
                    if (const std::optional<X87Source> source = x87Source(other))
                    {
                        inst(source->Integer ? (left ? form->Integer : form->IntegerReversed) : id, { source->Memory });
                        m_X87[position] = X87Slot{ .Kind = X87Kind::Held, .Value = value };
                        return true;
                    }
                }
                // The other pushed above it, then ST(1) operation ST(0), popped.
                if (!emptyFrom((position - 1) & (RegisterCount - 1), x87Need(other)))
                {
                    return false;
                }
                moveTop(position);
                if (!pushX87(other, 0))
                {
                    return false;
                }
                inst(popping, { x86::st1 });
                m_X87[position] = X87Slot{ .Kind = X87Kind::Held, .Value = value };
                return true;
            }

            // A select of f80s computed at position, over the one there nothing wants after:
            // FCMOVNE of the true one over the false one, or FCMOVE the other way round, as
            // FCMOVcc does on the guest's stack.
            bool selectInPlace(std::uint32_t position, std::uint32_t value)
            {
                const Operation& operation = opOf(value);
                const bool overFalse = consumable(operation.Operands[2], position);
                if (!overFalse && !consumable(operation.Operands[1], position))
                {
                    return false;
                }
                const std::uint32_t moved = operation.Operands[overFalse ? 1 : 2];
                if (!located(moved))
                {
                    return false;
                }
                const std::optional<std::uint32_t> condition = computeBit(operation.Operands[0]);
                const std::optional<std::uint32_t> at = located(moved);
                if (!condition || !at || !consumable(operation.Operands[overFalse ? 2 : 1], position))
                {
                    return false;
                }
                inst(x86::Inst::kIdTest, { gpOf(*condition, 32), gpOf(*condition, 32) });
                garble(AllFlags);
                moveTop(position);
                inst(overFalse ? x86::Inst::kIdFcmovne : x86::Inst::kIdFcmove, { x86::st(stackNumber(*at)) });
                m_X87[position] = X87Slot{ .Kind = X87Kind::Held, .Value = value };
                return true;
            }

            // value computed into the register at position.
            bool computeInto(std::uint32_t position, std::uint32_t value)
            {
                if (computeInPlace(position, value))
                {
                    return true;
                }
                // Over an operand computed in place in turn (FMUL m32 then FADD m32 on ST0);
                // where it lands elsewhere, moved from there.
                if (const std::optional<std::uint32_t> at = computeOver(value); at && *at == position)
                {
                    return true;
                }
                if (!vacateX87(position))
                {
                    return false;
                }
                const std::uint32_t need = x87Need(value);
                if (m_X87[position].Kind == X87Kind::Empty && emptyFrom(position, need))
                {
                    moveTop((position + 1) & (RegisterCount - 1));
                    if (!pushX87(value, 0))
                    {
                        return false;
                    }
                    holdPushed(value);
                    return true;
                }
                if (!pushX87(value, 0))
                {
                    return false;
                }
                if (((topPosition() - 1) & (RegisterCount - 1)) == position)
                {
                    holdPushed(value);
                    return true;
                }
                // Pushed above the host's TOP: stored over the register, and popped.
                m_X87Top--;
                inst(x86::Inst::kIdFstp, { x86::st(stackNumber(position)) });
                m_X87Top++;
                m_X87[position] = X87Slot{ .Kind = X87Kind::Held, .Value = canonical(value) };
                return true;
            }

            // A write of an x87 register: what the guest has there after, put there where it
            // is the epoch's last and the guest has the register valid where the epoch ends,
            // or the epoch reads it.
            bool writeX87(const Operation& operation)
            {
                const std::optional<std::uint32_t> position = positionOf(operation);
                if (!position)
                {
                    return failed(m_Instruction);
                }
                if (!m_X87Placed[m_At])
                {
                    return true;
                }
                const std::uint32_t value = canonical(operation.Code == Opcode::SetStateAt ? operation.Operands[1] : operation.Operands[0]);
                m_Target[*position] = value;
                // A value kept already is put there where the epoch ends.
                if (kept(value))
                {
                    return true;
                }
                return computeInto(*position, value) || failed(m_Instruction);
            }

            // TOP written, resolved.
            bool writeTop(std::uint32_t value)
            {
                const std::optional<TopForm> form = topForm(value);
                if (!form)
                {
                    return false;
                }
                m_GuestTop = form->Offset;
                return true;
            }

            // The tags where the epoch began, the guest's and the host's alike there, stored
            // by FNSTENV into two cells, before the epoch's code changes the host's.
            bool storeEntryTags()
            {
                const std::optional<std::uint32_t> first = newSpillCell();
                const std::optional<std::uint32_t> second = newSpillCell();
                if (!first || !second || *second != *first + 1)
                {
                    return false;
                }
                m_TagsCell = *first;
                // FNSTENV masks the exceptions; the control word it stored is the guest's.
                inst(x86::Inst::kIdFnstenv, { spillCell(*first, 0) });
                inst(x86::Inst::kIdFldcw, { spillCell(*first, 2) });
                return true;
            }

            // The tags as bIL has them, a bit a register valid, from the tag word, two bits a
            // register, 3 where it is empty: read where the epoch began, and not written since.
            bool readEntryTags()
            {
                if (m_TagsCell == Nothing || m_At < m_EpochBegin)
                {
                    return false;
                }
                for (std::uint32_t i = m_EpochBegin; i < m_At; i++)
                {
                    if (m_Ops[i].Code == Opcode::SetState && m_Ops[i].Immediate == slots::FPUTags)
                    {
                        return false;
                    }
                }
                const std::uint32_t reg = hinted(m_At);
                const std::uint32_t other = newRegister(RegisterClass::General);
                const x86::Gp tags = gpOf(reg, 32);
                const x86::Gp shifted = gpOf(other, 32);
                inst(x86::Inst::kIdMovzx, { tags, contextField(offsetof(ThreadContext, FloatSpill) + std::size_t{ m_TagsCell } * 16 + 8, 2) });
                // A bit at each pair's low one where both are set, then those bits together.
                inst(x86::Inst::kIdMov, { shifted, tags });
                inst(x86::Inst::kIdShr, { shifted, Imm(1) });
                inst(x86::Inst::kIdAnd, { tags, shifted });
                inst(x86::Inst::kIdAnd, { tags, Imm(0x5555) });
                constexpr std::pair<std::int64_t, std::int64_t> CompressTable[] = { { 1, 0x3333 }, { 2, 0x0F0F }, { 4, 0x00FF } };
                for (const auto& [by, mask] : CompressTable)
                {
                    inst(x86::Inst::kIdMov, { shifted, tags });
                    inst(x86::Inst::kIdShr, { shifted, Imm(by) });
                    inst(x86::Inst::kIdOr, { tags, shifted });
                    inst(x86::Inst::kIdAnd, { tags, Imm(mask) });
                }
                inst(x86::Inst::kIdXor, { tags, Imm(0xFF) });
                garble(AllFlags);
                m_Value[m_At] = reg;
                return true;
            }

            // The epoch that names registers physically from operation m_At on: the host's x87 made
            // the guest's, then its TOP zero, by an MMX instruction's read, so that host and
            // guest number their registers alike. That tags every register valid, so it needs
            // the tags the guest had there to be dead: the epoch sets them all before it
            // ends. The registers whose values it reads or keeps stay; the rest are tagged
            // empty, all by EMMS where none stay.
            bool rebaseX87()
            {
                if (!arrangeX87(m_At, true))
                {
                    return false;
                }
                beginEpoch(m_At, true, false);
                if (m_FinalTags.Keep != 0)
                {
                    return false;
                }
                const std::optional<std::uint32_t> cell = newTemporaryCell();
                if (!cell)
                {
                    return false;
                }
                inst(x86::Inst::kIdMovq, { spillCell(*cell, 8), x86::mm0 });
                std::uint8_t kept = m_EntryFinal;
                for (std::uint32_t position = 0; position < RegisterCount; position++)
                {
                    if (m_FirstEntryRead[position] != Nothing)
                    {
                        kept |= static_cast<std::uint8_t>(1u << position);
                    }
                }
                if (kept == 0)
                {
                    inst(x86::Inst::kIdEmms, {});
                }
                for (std::uint32_t position = 0; position < RegisterCount; position++)
                {
                    if ((kept & (1u << position)) != 0)
                    {
                        continue;
                    }
                    if (kept != 0)
                    {
                        inst(x86::Inst::kIdFfree, { x86::st(position) });
                    }
                    m_X87[position].Kind = X87Kind::Empty;
                }
                return true;
            }

            // The host's x87 made the guest's as the epoch leaves it, before operation from: the
            // values the guest has there where it has them, those it has empty empty, TOP
            // its. Where code after it may change the host's (boundary), the values operations from
            // from on use are kept in cells too.
            bool arrangeX87(std::uint32_t from, bool boundary)
            {
                // What each position is to hold: Nothing for what it has, where it is what
                // the epoch began with.
                std::array<std::uint32_t, RegisterCount> target{};
                std::array<bool, RegisterCount> empty{};
                for (std::uint32_t position = 0; position < RegisterCount; position++)
                {
                    const X87Slot& slot = m_X87[position];
                    target[position] = Nothing;
                    if (finalTag(position) == FinalTag::Empty)
                    {
                        empty[position] = true;
                    }
                    else if (m_Target[position] != Nothing)
                    {
                        target[position] = m_Target[position];
                    }
                    else if (((m_EntryFinal >> position) & 1) == 0)
                    {
                        // Empty where the epoch began, and still.
                        empty[position] = true;
                    }
                    else if (!(slot.Kind == X87Kind::Original || (slot.Kind == X87Kind::Held && slot.Entry)))
                    {
                        target[position] = m_EntryValue[position];
                        if (target[position] == Nothing)
                        {
                            return failed(m_Instruction);
                        }
                    }
                }
                const auto targeted = [&](std::uint32_t value)
                {
                    return std::ranges::find(target, value) != target.end();
                };
                if (boundary)
                {
                    for (std::uint32_t position = 0; position < RegisterCount; position++)
                    {
                        const X87Slot slot = m_X87[position];
                        if (slot.Kind != X87Kind::Held || m_Reach[slot.Value] < from || m_Spill[slot.Value] != Nothing)
                        {
                            continue;
                        }
                        const std::optional<std::uint32_t> cell = newSpillCell();
                        if (!cell)
                        {
                            return failed(m_Instruction);
                        }
                        moveTop(position);
                        m_Spill[slot.Value] = *cell;
                        inst(x86::Inst::kIdFstp, { spillCell(*cell, 10) });
                        inst(x86::Inst::kIdFld, { spillCell(*cell, 10) });
                    }
                }
                // What nothing wants freed; EMMS where that is most.
                std::uint32_t freeing = 0;
                bool allEmpty = true;
                for (std::uint32_t position = 0; position < RegisterCount; position++)
                {
                    const X87Slot& slot = m_X87[position];
                    allEmpty = allEmpty && empty[position];
                    const bool keep = slot.Kind == X87Kind::Held ? targeted(slot.Value) || (target[position] == Nothing && !empty[position] && slot.Entry) : slot.Kind == X87Kind::Original && !empty[position];
                    freeing += slot.Kind != X87Kind::Empty && !keep ? 1 : 0;
                }
                if (allEmpty && freeing > 2)
                {
                    inst(x86::Inst::kIdEmms, {});
                    m_X87.fill(X87Slot{ .Kind = X87Kind::Empty });
                }
                for (std::uint32_t position = 0; position < RegisterCount; position++)
                {
                    const X87Slot& slot = m_X87[position];
                    const bool keep = slot.Kind == X87Kind::Held ? targeted(slot.Value) || (target[position] == Nothing && !empty[position] && slot.Entry) : slot.Kind == X87Kind::Original && !empty[position];
                    if (slot.Kind != X87Kind::Empty && !keep)
                    {
                        freeX87(position);
                    }
                }
                // Each value into its position: those whose positions hold a value wanted
                // elsewhere, and only there, after it has gone; a cycle of them by FXCH.
                const auto satisfied = [&](std::uint32_t position)
                {
                    return target[position] == Nothing || (m_X87[position].Kind == X87Kind::Held && m_X87[position].Value == target[position]);
                };
                const auto blocking = [&](std::uint32_t position)
                {
                    const X87Slot& slot = m_X87[position];
                    if (slot.Kind != X87Kind::Held || heldElsewhere(slot.Value, position))
                    {
                        return false;
                    }
                    for (std::uint32_t other = 0; other < RegisterCount; other++)
                    {
                        if (other != position && target[other] == slot.Value && !satisfied(other))
                        {
                            return true;
                        }
                    }
                    return false;
                };
                for (std::uint32_t rounds = 0; rounds < 4 * RegisterCount; rounds++)
                {
                    bool progress = false;
                    bool pending = false;
                    for (std::uint32_t position = 0; position < RegisterCount; position++)
                    {
                        if (satisfied(position))
                        {
                            continue;
                        }
                        pending = true;
                        if (blocking(position))
                        {
                            continue;
                        }
                        if (!placeX87(position, target[position]))
                        {
                            return failed(m_Instruction);
                        }
                        progress = true;
                    }
                    if (!pending)
                    {
                        break;
                    }
                    if (progress)
                    {
                        continue;
                    }
                    // A cycle: one of its values swapped into place.
                    for (std::uint32_t position = 0; position < RegisterCount; position++)
                    {
                        const std::optional<std::uint32_t> at = satisfied(position) ? std::nullopt : located(target[position]);
                        if (at)
                        {
                            moveTop(position);
                            inst(x86::Inst::kIdFxch, { x86::st(stackNumber(*at)) });
                            std::swap(m_X87[position], m_X87[*at]);
                            m_X87[position].Entry = false;
                            m_X87[*at].Entry = false;
                            break;
                        }
                    }
                }
                for (std::uint32_t position = 0; position < RegisterCount; position++)
                {
                    if (!satisfied(position))
                    {
                        return failed(m_Instruction);
                    }
                    const X87Slot& slot = m_X87[position];
                    if (slot.Kind == X87Kind::Held && target[position] == Nothing && (empty[position] || !slot.Entry))
                    {
                        freeX87(position);
                    }
                }
                moveTop(static_cast<std::uint32_t>(m_GuestTop) & (RegisterCount - 1));
                m_X87Top = m_GuestTop;
                return true;
            }

            // value put into the register at position, for the epoch's end: from where the
            // host's x87 has it, moved where nothing else wants it there, or pushed.
            bool placeX87(std::uint32_t position, std::uint32_t value)
            {
                X87Slot& slot = m_X87[position];
                if (const std::optional<std::uint32_t> at = located(value))
                {
                    // Copied: what is left where it was nothing targets is freed after.
                    moveTop(*at);
                    inst(x86::Inst::kIdFst, { x86::st(stackNumber(position)) });
                    slot = X87Slot{ .Kind = X87Kind::Held, .Value = value };
                    return true;
                }
                if (slot.Kind != X87Kind::Empty)
                {
                    freeX87(position);
                }
                if (emptyFrom(position, x87Need(value)))
                {
                    moveTop((position + 1) & (RegisterCount - 1));
                    if (!pushX87(value, 0))
                    {
                        return false;
                    }
                    holdPushed(value);
                    return true;
                }
                return computeInto(position, value);
            }

            // Whether an arithmetic operation's right operand is a single, a double or a 16- or
            // 32-bit integer from memory, which the instruction takes as its operand.
            bool fromMemory(std::uint32_t right) const
            {
                const Operation& rightOperation = opOf(right);
                return !kept(right) && (rightOperation.Code == Opcode::FConvert || (rightOperation.Code == Opcode::IntToFloat && widthOf(opOf(rightOperation.Operands[0]).DataType) != 64));
            }

            // How many host x87 registers pushX87 takes to push value: at most, its own and
            // those it pushes above it meanwhile.
            std::uint32_t x87Need(std::uint32_t value) const
            {
                if (kept(value))
                {
                    return 1;
                }
                const Operation& operation = opOf(value);
                // FYL2X and FYL2XP1 of their operands pushed, F2XM1 of its.
                if (std::ranges::find(X87ArithmeticTable, operation.Code, &X87Arithmetic::Code) != std::end(X87ArithmeticTable) && isCurrent(operation.Operands[2], slots::FPUControl) && logarithmic(operation))
                {
                    if (operation.Code == Opcode::FSub)
                    {
                        return x87Need(opOf(operation.Operands[0]).Operands[0]);
                    }
                    std::uint32_t x = opOf(operation.Operands[1]).Operands[0];
                    const Operation& sum = opOf(x);
                    if (sum.Code == Opcode::FAdd && !kept(x) && isX87Constant(sum.Operands[1], lift::x87constants::One) && sum.Operands[2] == operation.Operands[2])
                    {
                        x = sum.Operands[0];
                    }
                    return std::max(x87Need(operation.Operands[0]), x87Need(x) + 1);
                }
                // An arithmetic operation on an operand a register holds, the other pushed.
                if (std::ranges::find(X87ArithmeticTable, operation.Code, &X87Arithmetic::Code) != std::end(X87ArithmeticTable) && !(isCurrent(operation.Operands[2], slots::FPUControl) && logarithmic(operation)))
                {
                    if (located(operation.Operands[1]))
                    {
                        return x87Need(operation.Operands[0]);
                    }
                    if (located(operation.Operands[0]) && !fromMemory(operation.Operands[1]))
                    {
                        return x87Need(operation.Operands[1]);
                    }
                    if (fromMemory(operation.Operands[1]))
                    {
                        return x87Need(operation.Operands[0]);
                    }
                }
                // An f80 narrowed and back, through a cell.
                if (operation.Code == Opcode::FConvert && opOf(operation.Operands[0]).Code == Opcode::FConvert && opOf(opOf(operation.Operands[0]).Operands[0]).DataType == Type::F80)
                {
                    return x87Need(opOf(operation.Operands[0]).Operands[0]);
                }
                std::uint32_t pushed = 0;
                std::uint32_t most = 1;
                const std::uint32_t operandCount = bil::info(operation.Code).OperandCount;
                for (std::uint32_t operand = 0; operand < operandCount; operand++)
                {
                    if (opOf(operation.Operands[operand]).DataType == Type::F80)
                    {
                        most = std::max(most, x87Need(operation.Operands[operand]));
                        pushed++;
                    }
                }
                // FPTAN's 1 and FLD1 under FYL2X's operand take one more.
                const std::uint32_t extra = operation.Code == Opcode::FTan || operation.Code == Opcode::FLog2 ? 1 : 0;
                return most + (pushed == 0 ? 0 : pushed - 1) + extra;
            }

            // An x87 register, the tags, TOP, a condition code or an MMX register, read now,
            // before the block changes them.
            bool getContext(std::uint32_t slot)
            {
                if (isFloatRegisterSlot(slot))
                {
                    return readX87();
                }
                if (!m_Needed[m_At])
                {
                    return true;
                }
                if (isMMXSlot(slot))
                {
                    // Read now, before the block may write it: into the vector an MMX
                    // instruction puts it in where that is its one use, else a register.
                    const std::uint32_t user = m_User[m_At];
                    if (m_Users[m_At] == 1 && isZeroVectorWith(user, bil::LaneFormat::I64x2, m_At))
                    {
                        return compute(user).has_value();
                    }
                    const std::uint32_t reg = hinted(m_At);
                    inst(x86::Inst::kIdMov, { gpOf(reg, 64), mmxField(slot) });
                    m_Value[m_At] = reg;
                    return true;
                }
                if (slot == slots::FPUTags)
                {
                    return readEntryTags();
                }
                if (slot == slots::FPUTop)
                {
                    return readTop(m_At).has_value();
                }
                const std::uint32_t reg = hinted(m_At);
                inst(x86::Inst::kIdMovzx, { gpOf(reg, 32), contextField(offsetof(ThreadContext, FPUStatus), 2) });
                inst(x86::Inst::kIdShr, { gpOf(reg, 32), Imm(static_cast<std::int64_t>(ConditionBitTable[slot - slots::C0])) });
                inst(x86::Inst::kIdAnd, { gpOf(reg, 32), Imm(1) });
                garble(AllFlags);
                m_Value[m_At] = reg;
                return true;
            }

            // A read of TOP: the epoch's, from the host's, which is as far from it as the
            // host's TOP's position, less the values pushed above it.
            std::optional<std::uint32_t> readTop(std::uint32_t value)
            {
                const std::optional<std::uint32_t> cell = newTemporaryCell();
                if (!cell)
                {
                    return std::nullopt;
                }
                const std::uint32_t reg = hinted(value);
                inst(x86::Inst::kIdFnstsw, { spillCell(*cell, 2) });
                inst(x86::Inst::kIdMovzx, { gpOf(reg, 32), spillCell(*cell, 2) });
                inst(x86::Inst::kIdShr, { gpOf(reg, 32), Imm(11) });
                inst(x86::Inst::kIdSub, { gpOf(reg, 32), Imm(static_cast<std::int64_t>((topPosition() - m_X87Above) & (RegisterCount - 1))) });
                inst(x86::Inst::kIdAnd, { gpOf(reg, 32), Imm(static_cast<std::int64_t>(RegisterCount - 1)) });
                garble(AllFlags);
                m_Value[value] = reg;
                return reg;
            }

            // A condition bit written in FPUStatus.
            bool setCondition(std::uint32_t slot, std::uint32_t value)
            {
                const std::uint32_t mask = 1u << ConditionBitTable[slot - slots::C0];
                const x86::Mem status = contextField(offsetof(ThreadContext, FPUStatus), 2);
                const Operation& operation = opOf(value);
                if (operation.Code == Opcode::Const)
                {
                    inst(operation.Immediate != 0 ? x86::Inst::kIdOr : x86::Inst::kIdAnd, { status, Imm(static_cast<std::int64_t>(operation.Immediate != 0 ? mask : ~mask & 0xFFFF)) });
                    garble(AllFlags);
                    return true;
                }
                const std::optional<std::uint32_t> bit = compute(value);
                if (!bit)
                {
                    return false;
                }
                const std::uint32_t shifted = newRegister(RegisterClass::General);
                copy(gpOf(shifted, 64), gpOf(*bit, 64));
                inst(x86::Inst::kIdShl, { gpOf(shifted, 32), Imm(static_cast<std::int64_t>(ConditionBitTable[slot - slots::C0])) });
                inst(x86::Inst::kIdAnd, { status, Imm(static_cast<std::int64_t>(~mask & 0xFFFF)) });
                inst(x86::Inst::kIdOr, { status, gpOf(shifted, 16) });
                garble(AllFlags);
                return true;
            }

            // The load value masks as FLDCW keeps a control word, or of(and(load, 0x1F3F),
            // 0x40), each used once, and the load nowhere else.
            std::optional<std::uint32_t> controlLoadOf(std::uint32_t value) const
            {
                const Operation& set = opOf(value);
                if (set.Code != Opcode::Or || m_Users[value] != 1 || m_Value[value] != Nothing || !isConstant(set.Operands[1], 0x40))
                {
                    return std::nullopt;
                }
                const std::uint32_t kept = set.Operands[0];
                const Operation& mask = opOf(kept);
                if (mask.Code != Opcode::And || m_Users[kept] != 1 || m_Value[kept] != Nothing || !isConstant(mask.Operands[1], 0x1F3F))
                {
                    return std::nullopt;
                }
                return mask.Operands[0];
            }

            // The control word, by FLDCW, or MXCSR, by LDMXCSR: from the memory a load reads,
            // or through a cell.
            bool setControl(const Operation& operation)
            {
                const auto slot = static_cast<std::uint32_t>(operation.Immediate);
                const std::uint32_t value = operation.Operands[0];
                const std::uint32_t size = slot == slots::FPUControl ? 2 : 4;
                const InstId id = slot == slots::FPUControl ? x86::Inst::kIdFldcw : x86::Inst::kIdLdmxcsr;
                // Its reads used after, while what they read is still the host's.
                for (std::uint32_t read = 0; read < m_At; read++)
                {
                    const Operation& earlier = m_Ops[read];
                    if (earlier.Code == Opcode::GetState && earlier.Immediate == slot && m_Value[read] == Nothing && m_Users[read] != 0 && m_User[read] > m_At && !compute(read))
                    {
                        return false;
                    }
                }
                // A control word loaded and masked as FLDCW masks it: FLDCW of the load.
                const std::uint32_t loaded = slot == slots::FPUControl ? controlLoadOf(value).value_or(value) : value;
                const Operation& from = opOf(value);
                if (opOf(loaded).Code == Opcode::Load && m_Foldable[loaded] && m_Value[loaded] == Nothing)
                {
                    AddressForm form;
                    if (const std::optional<x86::Mem> memory = memoryOf(opOf(loaded).Operands[0], size, form))
                    {
                        inst(id, { *memory });
                        return true;
                    }
                }
                const std::optional<std::uint32_t> cell = newTemporaryCell();
                if (!cell)
                {
                    return false;
                }
                if (from.Code == Opcode::Const)
                {
                    inst(x86::Inst::kIdMov, { spillCell(*cell, size), Imm(static_cast<std::int64_t>(from.Immediate & (size == 2 ? 0xFFFFu : 0xFFFFFFFFu))) });
                }
                else
                {
                    const std::optional<std::uint32_t> reg = compute(value);
                    if (!reg)
                    {
                        return false;
                    }
                    inst(x86::Inst::kIdMov, { spillCell(*cell, size), gpOf(*reg, size * 8) });
                }
                inst(id, { spillCell(*cell, size) });
                return true;
            }

            // An x87 register, TOP, the tags, a condition code or an MMX register, written now.
            bool setContext(const Operation& operation)
            {
                const auto slot = static_cast<std::uint32_t>(operation.Immediate);
                if (operation.Code == Opcode::SetStateAt || isFloatRegisterSlot(slot))
                {
                    return writeX87(operation);
                }
                if (slot == slots::FPUTop)
                {
                    return writeTop(operation.Operands[0]);
                }
                // The epoch's last tags, which beginEpoch took, where they are resolved.
                if (slot == slots::FPUTags)
                {
                    return tagForm(operation.Operands[0]).has_value();
                }
                const std::uint32_t value = operation.Operands[0];
                if (isConditionSlot(slot))
                {
                    return setCondition(slot, value);
                }
                if (isMMXSlot(slot))
                {
                    // An MMX instruction's result, a vector's low quadword, or a register.
                    if (isLane(value, Opcode::ExtractLane, bil::LaneFormat::I64x2, 0) && opOf(opOf(value).Operands[0]).DataType == Type::V128)
                    {
                        const std::optional<std::uint32_t> vector = compute(opOf(value).Operands[0]);
                        if (!vector)
                        {
                            return false;
                        }
                        inst(x86::Inst::kIdMovq, { mmxField(slot), vecOf(*vector) });
                        return true;
                    }
                    const std::optional<std::uint32_t> reg = compute(value);
                    if (!reg)
                    {
                        return false;
                    }
                    inst(x86::Inst::kIdMov, { mmxField(slot), gpOf(*reg, 64) });
                    return true;
                }
                return false;
            }

            // A single, double or integer the x87 reads from memory, as an f80: a load that
            // folds, or a register's value put in a cell.
            struct X87Source
            {
                x86::Mem Memory;
                bool Integer = false;
            };

            std::optional<X87Source> x87Source(std::uint32_t value)
            {
                const Operation& operation = opOf(value);
                if (operation.Code != Opcode::FConvert && operation.Code != Opcode::IntToFloat)
                {
                    return std::nullopt;
                }
                const std::uint32_t source = operation.Operands[0];
                const Operation& from = opOf(source);
                const std::uint32_t size = widthOf(from.DataType) / 8;
                const bool integer = operation.Code == Opcode::IntToFloat;
                if (size != 2 && size != 4 && size != 8)
                {
                    return std::nullopt;
                }
                if (from.Code == Opcode::Load && m_Foldable[source])
                {
                    AddressForm form;
                    const std::optional<x86::Mem> memory = memoryOf(from.Operands[0], size, form);
                    if (!memory)
                    {
                        return std::nullopt;
                    }
                    return X87Source{ .Memory = *memory, .Integer = integer };
                }
                // A single in an XMM register, or an integer in a general one.
                if ((size == 8 && !integer) || (!integer && from.DataType != Type::F32))
                {
                    return std::nullopt;
                }
                const std::optional<std::uint32_t> reg = compute(source);
                const std::optional<std::uint32_t> cell = newTemporaryCell();
                if (!reg || !cell)
                {
                    return std::nullopt;
                }
                const x86::Mem memory = spillCell(*cell, size);
                if (integer)
                {
                    inst(x86::Inst::kIdMov, { memory, gpOf(*reg, std::max(size * 8, 32u)) });
                }
                else
                {
                    inst(x86::Inst::kIdMovss, { memory, vecOf(*reg) });
                }
                return X87Source{ .Memory = memory, .Integer = integer };
            }

            // An f80 constant, which FLDZ and FLD1 load exactly; others from a cell.
            bool pushConstant(const Operation& operation)
            {
                namespace constants = lift::x87constants;
                constexpr std::pair<lift::X87Constant, InstId> LoadTable[] = { { constants::Zero, x86::Inst::kIdFldz }, { constants::One, x86::Inst::kIdFld1 } };
                for (const auto& [constant, id] : LoadTable)
                {
                    if (operation.Immediate == constant.Significand && operation.Auxiliary == constant.Top)
                    {
                        inst(id, {});
                        return true;
                    }
                }
                const std::optional<std::uint32_t> cell = newTemporaryCell();
                if (!cell)
                {
                    return false;
                }
                const std::uint32_t reg = newRegister(RegisterClass::General);
                inst(x86::Inst::kIdMov, { gpOf(reg, 64), Imm(static_cast<std::int64_t>(operation.Immediate)) });
                inst(x86::Inst::kIdMov, { spillCell(*cell, 8), gpOf(reg, 64) });
                inst(x86::Inst::kIdMov, { contextField(offsetof(ThreadContext, FloatSpill) + std::size_t{ *cell } * 16 + 8, 2), Imm(static_cast<std::int64_t>(operation.Auxiliary & 0xFFFF)) });
                inst(x86::Inst::kIdFld, { spillCell(*cell, 10) });
                return true;
            }

            // An f80 of its two halves, not loaded together, as the passes forward them: in a
            // cell, which FLD loads.
            bool pushHalves(const Operation& operation)
            {
                const Operation& high = opOf(operation.Operands[1]);
                const std::optional<std::uint32_t> low = significandOf(operation.Operands[0]);
                const std::optional<std::uint32_t> highReg = !low || high.Code == Opcode::Const ? std::nullopt : compute(operation.Operands[1]);
                const std::optional<std::uint32_t> cell = low && (high.Code == Opcode::Const || highReg) ? newTemporaryCell() : std::nullopt;
                if (!cell)
                {
                    return false;
                }
                const x86::Mem top = contextField(offsetof(ThreadContext, FloatSpill) + std::size_t{ *cell } * 16 + 8, 2);
                inst(x86::Inst::kIdMov, { spillCell(*cell, 8), gpOf(*low, 64) });
                if (highReg)
                {
                    inst(x86::Inst::kIdMov, { top, gpOf(*highReg, 16) });
                }
                else
                {
                    inst(x86::Inst::kIdMov, { top, Imm(static_cast<std::int64_t>(high.Immediate & 0xFFFF)) });
                }
                inst(x86::Inst::kIdFld, { spillCell(*cell, 10) });
                return true;
            }

            // An f80's significand in a register: a constant, or a load that folds.
            std::optional<std::uint32_t> significandOf(std::uint32_t value)
            {
                const Operation& operation = opOf(value);
                const std::uint32_t reg = newRegister(RegisterClass::General);
                if (operation.Code == Opcode::Const)
                {
                    inst(x86::Inst::kIdMov, { gpOf(reg, 64), Imm(static_cast<std::int64_t>(operation.Immediate)) });
                    return reg;
                }
                AddressForm form;
                const std::optional<x86::Mem> memory = operation.Code == Opcode::Load && m_Foldable[value] ? memoryOf(operation.Operands[0], 8, form) : std::nullopt;
                if (!memory)
                {
                    return std::nullopt;
                }
                inst(x86::Inst::kIdMov, { gpOf(reg, 64), *memory });
                return reg;
            }

            // An arithmetic operation's host forms: on ST(0) and another or memory, on ST(i) and
            // ST(0) popped after, and those with the operands the other way round.
            struct X87Arithmetic
            {
                Opcode Code;
                InstId Real;
                InstId Integer;
                InstId Popping;
                InstId Reversed;
                InstId IntegerReversed;
                InstId ReversedPopping;
            };

            static constexpr X87Arithmetic X87ArithmeticTable[] = {
                { Opcode::FAdd, x86::Inst::kIdFadd, x86::Inst::kIdFiadd, x86::Inst::kIdFaddp, x86::Inst::kIdFadd, x86::Inst::kIdFiadd, x86::Inst::kIdFaddp },
                { Opcode::FSub, x86::Inst::kIdFsub, x86::Inst::kIdFisub, x86::Inst::kIdFsubp, x86::Inst::kIdFsubr, x86::Inst::kIdFisubr, x86::Inst::kIdFsubrp },
                { Opcode::FMul, x86::Inst::kIdFmul, x86::Inst::kIdFimul, x86::Inst::kIdFmulp, x86::Inst::kIdFmul, x86::Inst::kIdFimul, x86::Inst::kIdFmulp },
                { Opcode::FDiv, x86::Inst::kIdFdiv, x86::Inst::kIdFidiv, x86::Inst::kIdFdivp, x86::Inst::kIdFdivr, x86::Inst::kIdFidivr, x86::Inst::kIdFdivrp },
            };

            // What run returns, where code it runs may push values of its own onto the host's
            // x87 above depth values the code calling it pushed.
            template <typename Run>
            auto above(std::uint32_t depth, const Run& run)
            {
                m_X87Above += depth;
                auto result = run();
                m_X87Above -= depth;
                return result;
            }

            // value pushed onto the host's x87 stack, which holds depth values below it, above
            // those code it runs in pushed and the values kept there. At the start of a
            // statement's pushes, room is made for those it takes.
            bool pushX87(std::uint32_t value, std::uint32_t depth)
            {
                value = canonical(value);
                if (m_X87Above == 0 && depth == 0 && !roomX87(x87Need(value)))
                {
                    return false;
                }
                const std::uint32_t under = m_X87Above + depth;
                if (!freeAbove(under))
                {
                    return false;
                }
                if (const std::optional<std::uint32_t> index = stackIndex(value))
                {
                    inst(x86::Inst::kIdFld, { x86::st(under + *index) });
                    return true;
                }
                if (m_Spill[value] != Nothing)
                {
                    inst(x86::Inst::kIdFld, { spillCell(m_Spill[value], 10) });
                    return true;
                }
                const Operation& operation = opOf(value);
                const auto unary = [&](InstId id)
                {
                    if (!pushX87(operation.Operands[0], depth))
                    {
                        return false;
                    }
                    inst(id, {});
                    return true;
                };
                switch (operation.Code)
                {
                case Opcode::Const:
                    return pushConstant(operation);
                case Opcode::GetState:
                case Opcode::GetStateAt:
                    // Held where its read found it, or not at all.
                    return false;
                case Opcode::FConvert:
                case Opcode::IntToFloat: {
                    // An f80 rounded to a single or double, as FSTP stores it, and back.
                    const Operation& from = opOf(operation.Operands[0]);
                    const bool narrowed = operation.Code == Opcode::FConvert && from.Code == Opcode::FConvert && opOf(from.Operands[0]).DataType == Type::F80;
                    if (narrowed && m_Value[operation.Operands[0]] == Nothing)
                    {
                        const std::optional<std::uint32_t> cell = newTemporaryCell();
                        const std::uint32_t size = widthOf(from.DataType) / 8;
                        if (!cell || !pushX87(from.Operands[0], depth))
                        {
                            return false;
                        }
                        // In a control word of its own where the guest's is another.
                        const bool current = isCurrent(from.Operands[1], slots::FPUControl);
                        const std::optional<x86::Mem> saved = current ? std::nullopt : switchControl(from.Operands[1], false, depth + 1);
                        if (!current && !saved)
                        {
                            return false;
                        }
                        inst(x86::Inst::kIdFstp, { spillCell(*cell, size) });
                        if (saved)
                        {
                            inst(x86::Inst::kIdFldcw, { *saved });
                        }
                        inst(x86::Inst::kIdFld, { spillCell(*cell, size) });
                        return true;
                    }
                    const std::optional<X87Source> source = above(depth, [&]
                    {
                        return x87Source(value);
                    });
                    if (!source)
                    {
                        return false;
                    }
                    inst(source->Integer ? x86::Inst::kIdFild : x86::Inst::kIdFld, { source->Memory });
                    return true;
                }
                case Opcode::FAdd:
                case Opcode::FSub:
                case Opcode::FMul:
                case Opcode::FDiv: {
                    const bool current = isCurrent(operation.Operands[2], slots::FPUControl);
                    if (current)
                    {
                        if (const std::optional<bool> pushed = pushLogarithmic(operation, depth))
                        {
                            return *pushed;
                        }
                    }
                    const X87Arithmetic& form = *std::ranges::find(X87ArithmeticTable, operation.Code, &X87Arithmetic::Code);
                    const std::uint32_t right = operation.Operands[1];
                    // The operation in its control word, where that is not the guest's: the
                    // operands pushed first, in theirs.
                    const auto operate = [&](InstId id, std::initializer_list<Operand> operands, std::uint32_t pushed)
                    {
                        const std::optional<x86::Mem> saved = current ? std::nullopt : switchControl(operation.Operands[2], false, pushed);
                        if (!current && !saved)
                        {
                            return false;
                        }
                        inst(id, operands);
                        if (saved)
                        {
                            inst(x86::Inst::kIdFldcw, { *saved });
                        }
                        return true;
                    };
                    // An operand a register holds, as the instruction's other: the other
                    // pushed, then ST(0) operation ST(i), or ST(i) operation ST(0) where it is the left.
                    if (const std::optional<std::uint32_t> at = located(right))
                    {
                        if (!pushX87(operation.Operands[0], depth))
                        {
                            return false;
                        }
                        return operate(form.Real, { x86::st0, x86::st(stackNumber(*at, under + 1)) }, depth + 1);
                    }
                    if (const std::optional<std::uint32_t> at = located(operation.Operands[0]); at && !fromMemory(right))
                    {
                        if (!pushX87(right, depth))
                        {
                            return false;
                        }
                        return operate(form.Reversed, { x86::st0, x86::st(stackNumber(*at, under + 1)) }, depth + 1);
                    }
                    if (!pushX87(operation.Operands[0], depth))
                    {
                        return false;
                    }
                    // A single, a double or a 16- or 32-bit integer from memory, as the
                    // instruction's operand, which it converts exactly.
                    if (fromMemory(right))
                    {
                        if (const std::optional<X87Source> source = above(depth + 1, [&]
                        {
                            return x87Source(right);
                        }))
                        {
                            return operate(source->Integer ? form.Integer : form.Real, { source->Memory }, depth + 1);
                        }
                    }
                    if (!pushX87(right, depth + 1))
                    {
                        return false;
                    }
                    // ST(1) operation ST(0), into ST(1), popped.
                    return operate(form.Popping, { x86::st1 }, depth + 2);
                }
                case Opcode::FSqrt: {
                    if (isCurrent(operation.Operands[1], slots::FPUControl))
                    {
                        return unary(x86::Inst::kIdFsqrt);
                    }
                    // In a control word of its own.
                    if (!pushX87(operation.Operands[0], depth))
                    {
                        return false;
                    }
                    const std::optional<x86::Mem> saved = switchControl(operation.Operands[1], false, depth + 1);
                    if (!saved)
                    {
                        return false;
                    }
                    inst(x86::Inst::kIdFsqrt, {});
                    inst(x86::Inst::kIdFldcw, { *saved });
                    return true;
                }
                case Opcode::FNeg:
                    return unary(x86::Inst::kIdFchs);
                case Opcode::FAbs:
                    return unary(x86::Inst::kIdFabs);
                case Opcode::FRound: {
                    if (isX87Rounding(operation.Operands[1]))
                    {
                        return unary(x86::Inst::kIdFrndint);
                    }
                    // In a rounding of its own.
                    if (!pushX87(operation.Operands[0], depth))
                    {
                        return false;
                    }
                    const std::optional<x86::Mem> saved = switchControl(operation.Operands[1], true, depth + 1);
                    if (!saved)
                    {
                        return false;
                    }
                    inst(x86::Inst::kIdFrndint, {});
                    inst(x86::Inst::kIdFldcw, { *saved });
                    return true;
                }
                case Opcode::FScale:
                    // ST(0) scaled by ST(1), which is popped after.
                    if (!pushX87(operation.Operands[1], depth) || !pushX87(operation.Operands[0], depth + 1))
                    {
                        return false;
                    }
                    inst(x86::Inst::kIdFscale, {});
                    inst(x86::Inst::kIdFstp, { x86::st1 });
                    return true;
                // The transcendentals, as the host's x87 computes them, which bIL leaves to
                // the lowering: the guest's own instructions' results.
                case Opcode::FSin:
                    return unary(x86::Inst::kIdFsin);
                case Opcode::FCos:
                    return unary(x86::Inst::kIdFcos);
                case Opcode::FTan:
                    // FPTAN pushes 1 after the tangent.
                    if (!freeAbove(under + 1) || !unary(x86::Inst::kIdFptan))
                    {
                        return false;
                    }
                    inst(x86::Inst::kIdFstp, { x86::st0 });
                    return true;
                case Opcode::FAtan2:
                    // ST(1) = atan(ST(1) / ST(0)), popped.
                    if (!pushX87(operation.Operands[0], depth) || !pushX87(operation.Operands[1], depth + 1))
                    {
                        return false;
                    }
                    inst(x86::Inst::kIdFpatan, {});
                    return true;
                case Opcode::FRem:
                case Opcode::FRemNearest: {
                    // ST(0) = the remainder of ST(0) by ST(1), as many FPREMs or FPREM1s as
                    // it takes, the divisor popped.
                    const std::optional<std::uint32_t> cell = newTemporaryCell();
                    if (!cell || !pushX87(operation.Operands[1], depth) || !pushX87(operation.Operands[0], depth + 1))
                    {
                        return false;
                    }
                    // Its loop tests the status word it stores.
                    if (m_GuardFlags && !m_FlagsSaved)
                    {
                        keepFlags(m_GuardFrom);
                    }
                    MachineInstruction& remainder = add(Kind::Remainder);
                    remainder.Id = operation.Code == Opcode::FRem ? x86::Inst::kIdFprem : x86::Inst::kIdFprem1;
                    remainder.Operands[0] = spillCell(*cell, 2);
                    remainder.Count = 1;
                    garble(AllFlags);
                    inst(x86::Inst::kIdFstp, { x86::st1 });
                    return true;
                }
                case Opcode::FLog2:
                    // 1 · log2(x), by FYL2X.
                    if (!freeAbove(under + 1))
                    {
                        return false;
                    }
                    inst(x86::Inst::kIdFld1, {});
                    if (!pushX87(operation.Operands[0], depth + 1))
                    {
                        return false;
                    }
                    inst(x86::Inst::kIdFyl2x, {});
                    return true;
                case Opcode::UnpackF80: {
                    if (const std::optional<x86::Mem> memory = above(depth, [&]
                    {
                        return extendedOperand(value);
                    }))
                    {
                        inst(x86::Inst::kIdFld, { *memory });
                        return true;
                    }
                    return above(depth, [&]
                    {
                        return pushHalves(operation);
                    });
                }
                case Opcode::Select: {
                    // The condition as a bit before the pushes change the flags, then FCMOVNE
                    // of the true one over the false one.
                    const std::optional<std::uint32_t> condition = above(depth, [&]
                    {
                        return computeBit(operation.Operands[0]);
                    });
                    if (!condition || !pushX87(operation.Operands[1], depth) || !pushX87(operation.Operands[2], depth + 1))
                    {
                        return false;
                    }
                    inst(x86::Inst::kIdTest, { gpOf(*condition, 32), gpOf(*condition, 32) });
                    garble(AllFlags);
                    inst(x86::Inst::kIdFcmovne, { x86::st1 });
                    inst(x86::Inst::kIdFstp, { x86::st1 });
                    return true;
                }
                default:
                    return false;
                }
            }

            // The host's control word set to the environment mode names, a whole control word
            // or, where rounding is, a rounding control in the guest's: the guest's kept in a
            // cell, which FLDCW restores from after. A mode that is not a constant, such as
            // one the passes left the block no write of, is computed above the pushed values
            // the code calling it pushed.
            std::optional<x86::Mem> switchControl(std::uint32_t mode, bool rounding, std::uint32_t pushed)
            {
                const Operation& operation = opOf(mode);
                const bool constant = operation.Code == Opcode::Const;
                const std::optional<std::uint32_t> computed = constant ? std::optional<std::uint32_t>(Nothing) : above(pushed, [&]
                {
                    return compute(mode);
                });
                const std::optional<std::uint32_t> cell = computed ? newTemporaryCell() : std::nullopt;
                if (!cell)
                {
                    return std::nullopt;
                }
                const x86::Mem saved = spillCell(*cell, 2);
                const x86::Mem changed = contextField(offsetof(ThreadContext, FloatSpill) + std::size_t{ *cell } * 16 + 2, 2);
                inst(x86::Inst::kIdFnstcw, { saved });
                if (rounding)
                {
                    constexpr std::uint32_t RoundingShift = 10;
                    const std::uint32_t reg = newRegister(RegisterClass::General);
                    inst(x86::Inst::kIdMovzx, { gpOf(reg, 32), saved });
                    inst(x86::Inst::kIdAnd, { gpOf(reg, 32), Imm(~(3 << RoundingShift)) });
                    if (constant)
                    {
                        inst(x86::Inst::kIdOr, { gpOf(reg, 32), Imm(static_cast<std::int64_t>((operation.Immediate & 3) << RoundingShift)) });
                    }
                    else
                    {
                        const std::uint32_t field = newRegister(RegisterClass::General);
                        copy(gpOf(field, 64), gpOf(*computed, 64));
                        inst(x86::Inst::kIdAnd, { gpOf(field, 32), Imm(3) });
                        inst(x86::Inst::kIdShl, { gpOf(field, 32), Imm(RoundingShift) });
                        inst(x86::Inst::kIdOr, { gpOf(reg, 32), gpOf(field, 32) });
                    }
                    garble(AllFlags);
                    inst(x86::Inst::kIdMov, { changed, gpOf(reg, 16) });
                }
                else if (constant)
                {
                    inst(x86::Inst::kIdMov, { changed, Imm(static_cast<std::int64_t>(operation.Immediate & 0xFFFF)) });
                }
                else
                {
                    inst(x86::Inst::kIdMov, { changed, gpOf(*computed, 16) });
                }
                inst(x86::Inst::kIdFldcw, { changed });
                return saved;
            }

            // FYL2X, FYL2XP1 and F2XM1, which round in the control word: y · log2(x),
            // y · log2(x + 1) and 2^x - 1. Whether they were pushed, or nothing where operation is
            // none of them.
            // Whether pushLogarithmic takes operation.
            bool logarithmic(const Operation& operation) const
            {
                const Operation& leftOperation = opOf(operation.Operands[0]);
                const Operation& rightOperation = opOf(operation.Operands[1]);
                return (operation.Code == Opcode::FMul && rightOperation.Code == Opcode::FLog2 && !kept(operation.Operands[1])) || (operation.Code == Opcode::FSub && leftOperation.Code == Opcode::FExp2 && !kept(operation.Operands[0]) && isX87Constant(operation.Operands[1], lift::x87constants::One));
            }

            // value pushed for code that pops it: where it is held, or computed in place over
            // an operand nothing wants after, as the guest's instructions compute it on its
            // stack, and wanted nowhere after, taken from there.
            bool pushOrTakeX87(std::uint32_t value)
            {
                if (m_X87Above == 0)
                {
                    std::optional<std::uint32_t> position = located(value);
                    if (!position && fusable(value))
                    {
                        position = computeOver(value);
                    }
                    if (position && consumable(value, *position) && !heldElsewhere(canonical(value), *position))
                    {
                        moveTop(*position);
                        m_X87[*position] = X87Slot{ .Kind = X87Kind::Empty };
                        m_X87Top++;
                        return true;
                    }
                }
                return pushX87(value, 0);
            }

            // Whether the register under values pushed above the host's TOP is empty.
            bool freeAbove(std::uint32_t under) const
            {
                return m_X87[(topPosition() - under - 1) & (RegisterCount - 1)].Kind == X87Kind::Empty;
            }

            std::optional<bool> pushLogarithmic(const Operation& operation, std::uint32_t depth)
            {
                const std::uint32_t right = operation.Operands[1];
                const Operation& rightOperation = opOf(right);
                if (operation.Code == Opcode::FMul && rightOperation.Code == Opcode::FLog2 && !kept(right))
                {
                    std::uint32_t x = rightOperation.Operands[0];
                    const Operation& sum = opOf(x);
                    const bool plusOne = sum.Code == Opcode::FAdd && !kept(x) && isX87Constant(sum.Operands[1], lift::x87constants::One) && sum.Operands[2] == operation.Operands[2];
                    if (plusOne)
                    {
                        x = sum.Operands[0];
                    }
                    if (!pushX87(operation.Operands[0], depth) || !pushX87(x, depth + 1))
                    {
                        return false;
                    }
                    inst(plusOne ? x86::Inst::kIdFyl2xp1 : x86::Inst::kIdFyl2x, {});
                    return true;
                }
                const Operation& leftOperation = opOf(operation.Operands[0]);
                if (operation.Code == Opcode::FSub && leftOperation.Code == Opcode::FExp2 && !kept(operation.Operands[0]) && isX87Constant(right, lift::x87constants::One))
                {
                    if (!pushX87(leftOperation.Operands[0], depth))
                    {
                        return false;
                    }
                    inst(x86::Inst::kIdF2xm1, {});
                    return true;
                }
                return std::nullopt;
            }

            bool isX87Constant(std::uint32_t value, const lift::X87Constant& constant) const
            {
                const Operation& operation = opOf(value);
                return operation.Code == Opcode::Const && operation.Immediate == constant.Significand && operation.Auxiliary == constant.Top;
            }

            // An 80-bit memory operand: the significand's and the sign and exponent's loads,
            // eight bytes apart, of memory nothing wrote since.
            std::optional<x86::Mem> extendedOperand(std::uint32_t value)
            {
                const Operation& operation = opOf(value);
                const std::uint32_t low = operation.Operands[0];
                const std::uint32_t high = operation.Operands[1];
                const Operation& lowOperation = opOf(low);
                const Operation& highOperation = opOf(high);
                if (lowOperation.Code != Opcode::Load || highOperation.Code != Opcode::Load || !m_Foldable[low] || !m_Foldable[high] || !eightApart(lowOperation.Operands[0], highOperation.Operands[0]) || clobberedBetween(std::min(low, high), m_At + 1))
                {
                    return std::nullopt;
                }
                AddressForm form;
                return memoryOf(lowOperation.Operands[0], 10, form);
            }

            // Whether high is low's address plus 8.
            bool eightApart(std::uint32_t low, std::uint32_t high) const
            {
                const Operation& lowOperation = opOf(low);
                const Operation& highOperation = opOf(high);
                if (lowOperation.Code == Opcode::Const && highOperation.Code == Opcode::Const)
                {
                    return static_cast<std::uint32_t>(highOperation.Immediate - lowOperation.Immediate) == 8;
                }
                return highOperation.Code == Opcode::Add && highOperation.Operands[0] == low && isConstant(highOperation.Operands[1], 8);
            }

            // Compares left with right on the host's x87, which sets ZF, PF and CF as FCOMI
            // does: 111 unordered, 100 equal, 001 less, 000 greater.
            bool compareX87(std::uint32_t left, std::uint32_t right)
            {
                if ((m_X87Above == 0 && !roomX87(std::max(x87Need(right), 1 + x87Need(left)))) || !pushX87(right, 0) || !pushX87(left, 1))
                {
                    return false;
                }
                inst(x86::Inst::kIdFucomip, { x86::st1 });
                inst(x86::Inst::kIdFstp, { x86::st0 });
                return true;
            }

            // A comparison of floats as the conditions after compareX87, UCOMISS or UCOMISD
            // say it: less or unordered is CF, equal or unordered ZF, unordered PF; less is
            // the other way round's above, and equal ZF without PF.
            struct FloatCondition
            {
                std::uint32_t Left = Nothing;
                std::uint32_t Right = Nothing;
                x86::CondCode Condition = x86::CondCode::kE;
                // ZF without PF.
                bool Ordered = false;
            };

            std::optional<FloatCondition> floatCondition(std::uint32_t value) const
            {
                const Operation& operation = opOf(value);
                const auto compares = [&](std::uint32_t operand, Opcode code) -> const Operation*
                {
                    const Operation& compare = opOf(operand);
                    const Type type = opOf(compare.Operands[0]).DataType;
                    return compare.Code == code && (type == Type::F80 || type == Type::F32 || type == Type::F64) ? &compare : nullptr;
                };
                if (operation.Code == Opcode::Or)
                {
                    constexpr std::pair<Opcode, x86::CondCode> OrderedTable[] = { { Opcode::FCmpLess, x86::CondCode::kB }, { Opcode::FCmpEqual, x86::CondCode::kE } };
                    for (std::uint32_t i = 0; i < 2; i++)
                    {
                        const Operation* unordered = compares(operation.Operands[1 - i], Opcode::FCmpUnordered);
                        for (const auto& [code, condition] : OrderedTable)
                        {
                            const Operation* ordered = compares(operation.Operands[i], code);
                            if (ordered && unordered && ordered->Operands[0] == unordered->Operands[0] && ordered->Operands[1] == unordered->Operands[1])
                            {
                                return FloatCondition{ .Left = ordered->Operands[0], .Right = ordered->Operands[1], .Condition = condition };
                            }
                        }
                    }
                    return std::nullopt;
                }
                if (!compares(value, operation.Code))
                {
                    return std::nullopt;
                }
                switch (operation.Code)
                {
                case Opcode::FCmpUnordered:
                    return FloatCondition{ .Left = operation.Operands[0], .Right = operation.Operands[1], .Condition = x86::CondCode::kP };
                case Opcode::FCmpLess:
                    return FloatCondition{ .Left = operation.Operands[1], .Right = operation.Operands[0], .Condition = x86::CondCode::kA };
                case Opcode::FCmpEqual:
                    return FloatCondition{ .Left = operation.Operands[0], .Right = operation.Operands[1], .Condition = x86::CondCode::kE, .Ordered = true };
                default:
                    return std::nullopt;
                }
            }

            // The status word's condition codes FCOM sets, as conditions after it: C0 less
            // or unordered, C3 equal or unordered, C2 unordered.
            struct StatusCondition
            {
                x86::CondCode Condition = x86::CondCode::kE;
                std::uint32_t Mask = 0;
                // Mask's bits equal to Equal, rather than any or none of them set.
                std::uint32_t Equal = Nothing;
            };

            // A comparison of an f80 the host's x87 holds, where it is, as the guest's FCOM
            // compares it, rather than pushed with the other: by FUCOMI with another held, or
            // FCOM or FICOM of one in memory, whose status word's condition codes FNSTSW
            // stores. The condition as a bit, or nothing where neither is so.
            static constexpr std::uint32_t C0 = 0x0100;
            static constexpr std::uint32_t C2 = 0x0400;
            static constexpr std::uint32_t C3 = 0x4000;

            // A comparison that tells a class of f80 FXAM tells, as its condition codes
            // say it: x equal to zero, |x| to infinity, or the least normal above |x|.
            struct ExaminedClass
            {
                x86::CondCode Condition = x86::CondCode::kE;
                // The constant is the comparison's left, x or |x| its right.
                bool ConstantLeft = false;
                lift::X87Constant Constant;
                bool Absolute = false;
                std::uint32_t Mask = 0;
                std::uint32_t Equal = 0;
            };

            // A comparison of a held f80 with a constant as FXAM's class, which it examines
            // where it is: FXAM, its status word stored by FNSTSW, the codes compared. The
            // condition as a bit, or nothing where it is not one.
            std::optional<std::uint32_t> examined(std::uint32_t value, const FloatCondition& condition)
            {
                const ExaminedClass ClassTable[] = {
                    { .Condition = x86::CondCode::kE, .Constant = lift::x87constants::Zero, .Mask = C0 | C2 | C3, .Equal = C3 },
                    { .Condition = x86::CondCode::kE, .Constant = lift::x87constants::Infinity, .Absolute = true, .Mask = C0 | C2 | C3, .Equal = C0 | C2 },
                    { .Condition = x86::CondCode::kA, .ConstantLeft = true, .Constant = lift::x87constants::LeastNormal, .Absolute = true, .Mask = C0 | C3, .Equal = C3 },
                };
                if (m_X87Above != 0 || (condition.Condition == x86::CondCode::kE && !condition.Ordered))
                {
                    return std::nullopt;
                }
                for (const ExaminedClass& form : ClassTable)
                {
                    if (form.Condition != condition.Condition || !isX87Constant(form.ConstantLeft ? condition.Left : condition.Right, form.Constant))
                    {
                        continue;
                    }
                    std::uint32_t x = form.ConstantLeft ? condition.Right : condition.Left;
                    if (form.Absolute)
                    {
                        if (opOf(x).Code != Opcode::FAbs)
                        {
                            continue;
                        }
                        x = opOf(x).Operands[0];
                    }
                    const std::optional<std::uint32_t> position = located(x);
                    const std::optional<std::uint32_t> cell = position ? newTemporaryCell() : std::nullopt;
                    if (!cell)
                    {
                        return std::nullopt;
                    }
                    moveTop(*position);
                    inst(x86::Inst::kIdFxam, {});
                    inst(x86::Inst::kIdFnstsw, { spillCell(*cell, 2) });
                    const std::uint32_t reg = hinted(value);
                    inst(x86::Inst::kIdMovzx, { gpOf(reg, 32), spillCell(*cell, 2) });
                    inst(x86::Inst::kIdAnd, { gpOf(reg, 32), Imm(form.Mask) });
                    inst(x86::Inst::kIdCmp, { gpOf(reg, 32), Imm(form.Equal) });
                    inst(x86::Inst::kIdSete, { gpOf(reg, 8) });
                    inst(x86::Inst::kIdMovzx, { gpOf(reg, 32), gpOf(reg, 8) });
                    garble(AllFlags);
                    m_Value[value] = reg;
                    return reg;
                }
                return std::nullopt;
            }

            std::optional<std::uint32_t> conditionInPlace(std::uint32_t value, const FloatCondition& condition)
            {
                constexpr std::pair<x86::CondCode, StatusCondition> StatusTable[] = {
                    { x86::CondCode::kB, { .Condition = x86::CondCode::kNZ, .Mask = C0 } },
                    { x86::CondCode::kE, { .Condition = x86::CondCode::kNZ, .Mask = C3 } },
                    { x86::CondCode::kP, { .Condition = x86::CondCode::kNZ, .Mask = C2 } },
                    { x86::CondCode::kA, { .Condition = x86::CondCode::kZ, .Mask = C0 | C3 } },
                };
                if (const std::optional<std::uint32_t> reg = examined(value, condition))
                {
                    return reg;
                }
                const std::optional<std::uint32_t> left = m_X87Above == 0 ? located(condition.Left) : std::nullopt;
                if (!left)
                {
                    return std::nullopt;
                }
                std::uint32_t reg = Nothing;
                if (const std::optional<std::uint32_t> right = located(condition.Right))
                {
                    reg = hinted(value);
                    moveTop(*left);
                    inst(x86::Inst::kIdFucomi, { x86::st(stackNumber(*right)) });
                    inst(x86::Inst::setcc_from_cond(condition.Condition), { gpOf(reg, 8) });
                    if (condition.Ordered)
                    {
                        const std::uint32_t ordered = newRegister(RegisterClass::General);
                        inst(x86::Inst::kIdSetnp, { gpOf(ordered, 8) });
                        inst(x86::Inst::kIdAnd, { gpOf(reg, 8), gpOf(ordered, 8) });
                    }
                }
                else
                {
                    const auto status = std::ranges::find(StatusTable, condition.Condition, &std::pair<x86::CondCode, StatusCondition>::first);
                    const std::optional<X87Source> source = fromMemory(condition.Right) && status != std::end(StatusTable) ? x87Source(condition.Right) : std::nullopt;
                    const std::optional<std::uint32_t> cell = source && (!source->Integer || source->Memory.size() != 8) ? newTemporaryCell() : std::nullopt;
                    if (!cell)
                    {
                        return std::nullopt;
                    }
                    reg = hinted(value);
                    moveTop(*left);
                    inst(source->Integer ? x86::Inst::kIdFicom : x86::Inst::kIdFcom, { source->Memory });
                    inst(x86::Inst::kIdFnstsw, { spillCell(*cell, 2) });
                    StatusCondition form = status->second;
                    if (condition.Ordered)
                    {
                        form = StatusCondition{ .Condition = x86::CondCode::kE, .Mask = C0 | C2 | C3, .Equal = C3 };
                    }
                    if (form.Equal == Nothing)
                    {
                        inst(x86::Inst::kIdTest, { spillCell(*cell, 2), Imm(form.Mask) });
                    }
                    else
                    {
                        inst(x86::Inst::kIdMovzx, { gpOf(reg, 32), spillCell(*cell, 2) });
                        inst(x86::Inst::kIdAnd, { gpOf(reg, 32), Imm(form.Mask) });
                        inst(x86::Inst::kIdCmp, { gpOf(reg, 32), Imm(form.Equal) });
                    }
                    inst(x86::Inst::setcc_from_cond(form.Condition), { gpOf(reg, 8) });
                }
                inst(x86::Inst::kIdMovzx, { gpOf(reg, 32), gpOf(reg, 8) });
                garble(AllFlags);
                m_Value[value] = reg;
                return reg;
            }

            std::optional<std::uint32_t> conditionOfFloat(std::uint32_t value, const FloatCondition& condition)
            {
                const Type type = opOf(condition.Left).DataType;
                if (type == Type::F80)
                {
                    if (const std::optional<std::uint32_t> reg = conditionInPlace(value, condition))
                    {
                        return reg;
                    }
                    if (!compareX87(condition.Left, condition.Right))
                    {
                        return std::nullopt;
                    }
                }
                else
                {
                    const std::uint32_t size = type == Type::F32 ? 4 : 8;
                    const std::optional<std::uint32_t> left = compute(condition.Left);
                    const std::optional<Operand> right = left ? vectorOperandOf(condition.Right, size) : std::nullopt;
                    if (!right)
                    {
                        return std::nullopt;
                    }
                    inst(size == 4 ? x86::Inst::kIdUcomiss : x86::Inst::kIdUcomisd, { vecOf(*left), *right });
                }
                const std::uint32_t reg = hinted(value);
                inst(x86::Inst::setcc_from_cond(condition.Condition), { gpOf(reg, 8) });
                if (condition.Ordered)
                {
                    const std::uint32_t ordered = newRegister(RegisterClass::General);
                    inst(x86::Inst::kIdSetnp, { gpOf(ordered, 8) });
                    inst(x86::Inst::kIdAnd, { gpOf(reg, 8), gpOf(ordered, 8) });
                }
                inst(x86::Inst::kIdMovzx, { gpOf(reg, 32), gpOf(reg, 8) });
                garble(AllFlags);
                m_Value[value] = reg;
                return reg;
            }

            // An integer from an f80, as FISTP stores it, rounded as the control word says,
            // or as SSE3's FISTTP does, truncated.
            struct X87Integer
            {
                std::uint32_t Operand = Nothing;
                InstId Store = x86::Inst::kIdNone;
            };

            std::optional<X87Integer> x87Integer(std::uint32_t value) const
            {
                const Operation& operation = opOf(value);
                if (operation.Code != Opcode::FloatToInt || opOf(operation.Operands[0]).DataType != Type::F80)
                {
                    return std::nullopt;
                }
                const std::uint32_t operand = operation.Operands[0];
                const Operation& rounded = opOf(operand);
                if (rounded.Code == Opcode::FRound && !kept(operand) && isX87Rounding(rounded.Operands[1]))
                {
                    return X87Integer{ .Operand = rounded.Operands[0], .Store = x86::Inst::kIdFistp };
                }
                if (m_SSE3)
                {
                    return X87Integer{ .Operand = operand, .Store = x86::Inst::kIdFisttp };
                }
                return std::nullopt;
            }

            // An f80 as an integer register's value, through FISTP.
            std::optional<std::uint32_t> integerOfX87(std::uint32_t value)
            {
                const std::uint32_t width = widthOf(opOf(value).DataType);
                const std::optional<X87Integer> integer = x87Integer(value);
                if (!integer)
                {
                    return std::nullopt;
                }
                const std::optional<std::uint32_t> cell = newTemporaryCell();
                if (!cell || !pushOrTakeX87(integer->Operand))
                {
                    return std::nullopt;
                }
                inst(integer->Store, { spillCell(*cell, width / 8) });
                const std::uint32_t reg = hinted(value);
                inst(width >= 32 ? x86::Inst::kIdMov : x86::Inst::kIdMovzx, { gpOf(reg, std::max(width, 32u)), spillCell(*cell, width / 8) });
                m_Value[value] = reg;
                return reg;
            }

            // The control word, by FNSTCW, or MXCSR, by STMXCSR, stored to memory where value
            // is what the guest's is now.
            bool storeControl(std::uint32_t value, const x86::Mem& memory)
            {
                const Operation& operation = opOf(value);
                const auto slot = static_cast<std::uint32_t>(operation.Immediate);
                if (operation.Code != Opcode::GetState || (slot != slots::FPUControl && slot != slots::MXCSR) || !isCurrent(value, slot))
                {
                    return false;
                }
                inst(slot == slots::FPUControl ? x86::Inst::kIdFnstcw : x86::Inst::kIdStmxcsr, { memory });
                return true;
            }

            // A store of an f80 as a single or double, rounded in the guest's control word,
            // or as an integer, by FSTP, FISTP and FISTTP. Whether it was stored, or nothing
            // where it is not such a store.
            std::optional<bool> storeX87(const Operation& operation)
            {
                const std::uint32_t value = operation.Operands[1];
                const Operation& stored = opOf(value);
                // One read before the control word changed, in a register since: stored from it.
                if (stored.Code == Opcode::GetState && (stored.Immediate == slots::FPUControl || stored.Immediate == slots::MXCSR) && m_Value[value] == Nothing)
                {
                    AddressForm form;
                    const std::uint32_t size = widthOf(stored.DataType) / 8;
                    const std::optional<x86::Mem> memory = memoryOf(operation.Operands[0], size, form);
                    if (!memory || !storeControl(value, *memory))
                    {
                        return false;
                    }
                    if (!form.Stack)
                    {
                        pendMarks(form, size);
                    }
                    return true;
                }
                if (stored.Code == Opcode::PackF80Low || stored.Code == Opcode::PackF80High)
                {
                    return storeExtended(operation);
                }
                std::uint32_t operand = Nothing;
                InstId id = x86::Inst::kIdNone;
                // The control word the store rounds in, where it is not the guest's.
                std::uint32_t mode = Nothing;
                if (stored.Code == Opcode::FConvert && opOf(stored.Operands[0]).DataType == Type::F80)
                {
                    if (!isCurrent(stored.Operands[1], slots::FPUControl))
                    {
                        mode = stored.Operands[1];
                    }
                    operand = stored.Operands[0];
                    id = x86::Inst::kIdFstp;
                }
                else if (stored.Code == Opcode::FloatToInt && opOf(stored.Operands[0]).DataType == Type::F80)
                {
                    // An integer a register has already is stored from it.
                    if (m_Value[value] != Nothing)
                    {
                        return std::nullopt;
                    }
                    const std::optional<X87Integer> integer = x87Integer(value);
                    if (!integer)
                    {
                        return false;
                    }
                    operand = integer->Operand;
                    id = integer->Store;
                }
                else
                {
                    return std::nullopt;
                }
                const std::uint32_t size = widthOf(stored.DataType) / 8;
                AddressForm form;
                const std::optional<x86::Mem> memory = memoryOf(operation.Operands[0], size, form);
                if (!memory || !pushOrTakeX87(operand))
                {
                    return false;
                }
                const std::optional<x86::Mem> saved = mode == Nothing ? std::nullopt : switchControl(mode, false, 1);
                if (mode != Nothing && !saved)
                {
                    return false;
                }
                inst(id, { *memory });
                if (saved)
                {
                    inst(x86::Inst::kIdFldcw, { *saved });
                }
                if (!form.Stack)
                {
                    pendMarks(form, size);
                }
                return true;
            }

            // Whether value is known to be below limit: a constant, masked by one, or the
            // x87's TOP, through truncations and zero extensions.
            bool below(std::uint32_t value, std::uint32_t limit) const
            {
                const Operation* at = &opOf(value);
                while (at->Code == Opcode::Truncate || at->Code == Opcode::ZeroExtend)
                {
                    at = &opOf(at->Operands[0]);
                }
                const Operation& operation = *at;
                if (operation.Code == Opcode::Const)
                {
                    return operation.Immediate < limit;
                }
                // The x87's TOP, three bits.
                if (operation.Code == Opcode::GetState && operation.Immediate == slots::FPUTop)
                {
                    return limit >= RegisterCount;
                }
                return operation.Code == Opcode::And && opOf(operation.Operands[1]).Code == Opcode::Const && opOf(operation.Operands[1]).Immediate < limit;
            }

            // An f80 stored to 80 bits of memory, as the lifter writes it: its significand,
            // then its sign and exponent eight bytes on, with nothing touching memory between.
            // FSTP writes both at the first store.
            bool storeExtended(const Operation& operation)
            {
                const std::uint32_t value = operation.Operands[1];
                if (opOf(value).Code != Opcode::PackF80Low)
                {
                    return false;
                }
                const std::uint32_t extended = opOf(value).Operands[0];
                constexpr Opcode MemoryTable[] = { Opcode::Load, Opcode::AtomicRMW, Opcode::CmpXchg, Opcode::Barrier, Opcode::Fence };
                for (std::uint32_t i = m_At + 1; i < m_Ops.size(); i++)
                {
                    const Operation& next = m_Ops[i];
                    if (next.Code == Opcode::Store)
                    {
                        const Operation& high = opOf(next.Operands[1]);
                        if (high.Code != Opcode::PackF80High || high.Operands[0] != extended || !eightApart(operation.Operands[0], next.Operands[0]))
                        {
                            return false;
                        }
                        AddressForm form;
                        const std::optional<x86::Mem> memory = memoryOf(operation.Operands[0], 10, form);
                        if (!memory || !pushOrTakeX87(extended))
                        {
                            return false;
                        }
                        inst(x86::Inst::kIdFstp, { *memory });
                        if (!form.Stack)
                        {
                            pendMarks(form, 10);
                        }
                        m_StoreDone[i] = true;
                        return true;
                    }
                    if (std::ranges::find(MemoryTable, next.Code) != std::end(MemoryTable) || bil::info(next.Code).Terminator)
                    {
                        return false;
                    }
                }
                return false;
            }

            // A register's bit set or cleared, as the tags are: or(x, shl(1, n)) and
            // and(x, not(shl(1, n))), by BTS and BTR.
            std::optional<std::uint32_t> bitSet(std::uint32_t value)
            {
                const Operation& operation = opOf(value);
                const auto shiftOf = [&](std::uint32_t operand)
                {
                    return singleBitOf(operand);
                };
                std::uint32_t whole = Nothing;
                std::optional<std::uint32_t> count;
                if (operation.Code == Opcode::Or)
                {
                    for (std::uint32_t i = 0; i < 2 && !count; i++)
                    {
                        count = shiftOf(operation.Operands[i]);
                        whole = operation.Operands[1 - i];
                    }
                }
                else if (operation.Code == Opcode::And && opOf(operation.Operands[1]).Code == Opcode::Not)
                {
                    count = shiftOf(opOf(operation.Operands[1]).Operands[0]);
                    whole = operation.Operands[0];
                }
                // shl takes its count modulo the value's width, BTS and BTR modulo the
                // register's: a byte's or a word's count must be known to be below it.
                const std::uint32_t width = widthOf(operation.DataType);
                if (!count || (width < 32 && !below(*count, width)))
                {
                    return std::nullopt;
                }
                const std::optional<std::uint32_t> source = compute(whole);
                const std::optional<std::uint32_t> bit = source ? bitIndexOf(*count) : std::nullopt;
                if (!bit)
                {
                    return std::nullopt;
                }
                const std::uint32_t size = std::max(width, 32u);
                const std::uint32_t reg = hinted(value);
                copy(gpOf(reg, 64), gpOf(*source, 64));
                inst(operation.Code == Opcode::Or ? x86::Inst::kIdBts : x86::Inst::kIdBtr, { gpOf(reg, size), gpOf(*bit, size) });
                garble(AllFlags);
                m_Value[value] = reg;
                return reg;
            }

            // The count of shl(1, count), operand being one.
            std::optional<std::uint32_t> singleBitOf(std::uint32_t operand) const
            {
                const Operation& shift = opOf(operand);
                if (shift.Code != Opcode::ShiftLeft || !isConstant(shift.Operands[0], 1))
                {
                    return std::nullopt;
                }
                return shift.Operands[1];
            }

            // A bit's index for BT, BTS and BTR, which read the whole register: a byte's or a
            // word's zero-extended.
            std::optional<std::uint32_t> bitIndexOf(std::uint32_t count)
            {
                const std::optional<std::uint32_t> index = compute(count);
                const std::uint32_t width = widthOf(opOf(count).DataType);
                if (!index || width >= 32)
                {
                    return index;
                }
                const std::uint32_t reg = newRegister(RegisterClass::General);
                inst(x86::Inst::kIdMovzx, { gpOf(reg, 32), gpOf(*index, width) });
                return reg;
            }

            // A bit tested, as FXAM tests the tags: eq or ne of and(x, shl(1, n)) and zero, by BT.
            std::optional<std::uint32_t> bitTest(std::uint32_t value)
            {
                const Operation& operation = opOf(value);
                const Operation& tested = opOf(operation.Operands[0]);
                if (!isConstant(operation.Operands[1], 0) || tested.Code != Opcode::And)
                {
                    return std::nullopt;
                }
                std::uint32_t whole = Nothing;
                std::optional<std::uint32_t> count;
                for (std::uint32_t i = 0; i < 2 && !count; i++)
                {
                    count = singleBitOf(tested.Operands[i]);
                    whole = tested.Operands[1 - i];
                }
                // As in bitSet: BT takes its count modulo the register's width.
                const std::uint32_t width = widthOf(tested.DataType);
                if (!count || width > 32 || (width < 32 && !below(*count, width)))
                {
                    return std::nullopt;
                }
                const std::optional<std::uint32_t> source = compute(whole);
                const std::optional<std::uint32_t> bit = source ? bitIndexOf(*count) : std::nullopt;
                if (!bit)
                {
                    return std::nullopt;
                }
                inst(x86::Inst::kIdBt, { gpOf(*source, 32), gpOf(*bit, 32) });
                garble(AllFlags);
                const std::uint32_t reg = hinted(value);
                inst(operation.Code == Opcode::Equal ? x86::Inst::kIdSetnc : x86::Inst::kIdSetc, { gpOf(reg, 8) });
                inst(x86::Inst::kIdMovzx, { gpOf(reg, 32), gpOf(reg, 8) });
                m_Value[value] = reg;
                return reg;
            }

            // XMM registers' values.

            // Whether operation, if it rounds, does so in MXCSR as the guest's is now: its whole
            // environment, or a conversion's rounding control.
            bool roundsInGuestMXCSR(const Operation& operation) const
            {
                const bil::Shape shape = bil::info(operation.Code).Shape;
                const std::uint32_t mode = operation.Operands[bil::info(operation.Code).OperandCount - 1];
                if (shape == bil::Shape::RoundedBinary || shape == bil::Shape::RoundedUnary)
                {
                    return isCurrent(mode, slots::MXCSR);
                }
                if (operation.Code == Opcode::VIntToFloat || (operation.Code == Opcode::IntToFloat && operation.DataType == Type::F32))
                {
                    return isVectorRounding(mode);
                }
                return true;
            }

            // MXCSR set to the value mode, or where rounding is, to the guest's with mode as
            // its rounding control, which the code after rounds in: the guest's kept in a
            // cell, which LDMXCSR restores from after.
            std::optional<x86::Mem> switchMXCSR(std::uint32_t mode, bool rounding)
            {
                const std::optional<std::uint32_t> computed = compute(mode);
                const std::optional<std::uint32_t> cell = computed ? newTemporaryCell() : std::nullopt;
                if (!cell)
                {
                    return std::nullopt;
                }
                const x86::Mem saved = spillCell(*cell, 4);
                const x86::Mem changed = contextField(offsetof(ThreadContext, FloatSpill) + std::size_t{ *cell } * 16 + 4, 4);
                inst(x86::Inst::kIdStmxcsr, { saved });
                if (rounding)
                {
                    constexpr std::uint32_t RoundingShift = 13;
                    const std::uint32_t reg = newRegister(RegisterClass::General);
                    const std::uint32_t field = newRegister(RegisterClass::General);
                    inst(x86::Inst::kIdMov, { gpOf(reg, 32), saved });
                    inst(x86::Inst::kIdAnd, { gpOf(reg, 32), Imm(~(3 << RoundingShift)) });
                    copy(gpOf(field, 64), gpOf(*computed, 64));
                    inst(x86::Inst::kIdAnd, { gpOf(field, 32), Imm(3) });
                    inst(x86::Inst::kIdShl, { gpOf(field, 32), Imm(RoundingShift) });
                    inst(x86::Inst::kIdOr, { gpOf(reg, 32), gpOf(field, 32) });
                    garble(AllFlags);
                    inst(x86::Inst::kIdMov, { changed, gpOf(reg, 32) });
                }
                else
                {
                    inst(x86::Inst::kIdMov, { changed, gpOf(*computed, 32) });
                }
                inst(x86::Inst::kIdLdmxcsr, { changed });
                return saved;
            }

            // Whether value is MXCSR's rounding control, as FRound takes it.
            bool isVectorRounding(std::uint32_t value) const
            {
                return isRoundingOf(value, slots::MXCSR, 13);
            }

            bool isLane(std::uint32_t value, Opcode code, bil::LaneFormat lanes, std::uint64_t lane) const
            {
                const Operation& operation = opOf(value);
                return operation.Code == code && static_cast<bil::LaneFormat>(operation.Auxiliary) == lanes && operation.Immediate == lane;
            }

            // Whether value is a single or doubleword lane 0 of vector, which its register
            // holds as it is.
            bool isLowLaneOf(std::uint32_t value, std::uint32_t vector) const
            {
                return (isLane(value, Opcode::ExtractLane, bil::LaneFormat::F32x4, 0) || isLane(value, Opcode::ExtractLane, bil::LaneFormat::I32x4, 0)) && opOf(value).Operands[0] == vector;
            }

            // value as an XMM operand of size bytes: a memory operand where its load folds,
            // or its register.
            std::optional<Operand> vectorOperandOf(std::uint32_t value, std::uint32_t size)
            {
                const Operation& operation = opOf(value);
                if (operation.Code == Opcode::Load && m_Foldable[value] && m_Value[value] == Nothing)
                {
                    AddressForm form;
                    std::optional<x86::Mem> memory = memoryOf(operation.Operands[0], size, form);
                    if (!memory)
                    {
                        return std::nullopt;
                    }
                    return *memory;
                }
                std::uint32_t source = value;
                // A doubleword lane 0 is its vector's register.
                if (operation.DataType == Type::I32 && isLane(value, Opcode::ExtractLane, bil::LaneFormat::I32x4, 0))
                {
                    source = operation.Operands[0];
                }
                const std::optional<std::uint32_t> reg = compute(source);
                if (!reg || !isVectorType(opOf(source).DataType))
                {
                    return std::nullopt;
                }
                return vecOf(*reg);
            }

            // Host instruction id on a copy of left, with right and an immediate where it has
            // them; the copy becomes result.
            std::optional<std::uint32_t> vectorTwoAddress(InstId id, std::uint32_t result, std::uint32_t left, const std::optional<Operand>& right, std::optional<std::uint32_t> immediate = std::nullopt)
            {
                const std::optional<std::uint32_t> source = compute(left);
                if (!source || !right)
                {
                    return std::nullopt;
                }
                const std::uint32_t reg = hinted(result);
                copy(vecOf(reg), vecOf(*source));
                if (immediate)
                {
                    inst(id, { vecOf(reg), *right, Imm(*immediate) });
                }
                else
                {
                    inst(id, { vecOf(reg), *right });
                }
                m_Value[result] = reg;
                return reg;
            }

            // Host instruction id from source, which writes a register of its own's low lane.
            std::optional<std::uint32_t> vectorUnary(InstId id, std::uint32_t result, const std::optional<Operand>& source)
            {
                if (!source)
                {
                    return std::nullopt;
                }
                const std::uint32_t reg = hinted(result);
                inst(id, { vecOf(reg), *source });
                m_Value[result] = reg;
                return reg;
            }

            // A shift of each lane by a constant, or by the count in a vector's low quadword.
            std::optional<std::uint32_t> vectorShift(InstId id, std::uint32_t value)
            {
                const Operation& operation = opOf(value);
                const std::uint32_t count = operation.Operands[1];
                const Operation& countOperation = opOf(count);
                if (countOperation.Code == Opcode::Const && countOperation.Immediate < 256)
                {
                    return vectorTwoAddress(id, value, operation.Operands[0], Imm(static_cast<std::int64_t>(countOperation.Immediate)));
                }
                std::optional<std::uint32_t> vector;
                if (countOperation.DataType == Type::V128)
                {
                    vector = compute(count);
                }
                else if (countOperation.DataType == Type::I64)
                {
                    vector = newRegister(RegisterClass::Vector);
                    if (countOperation.Code == Opcode::Load && m_Foldable[count] && m_Value[count] == Nothing)
                    {
                        AddressForm form;
                        const std::optional<x86::Mem> memory = memoryOf(countOperation.Operands[0], 8, form);
                        if (!memory)
                        {
                            return std::nullopt;
                        }
                        inst(x86::Inst::kIdMovq, { vecOf(*vector), *memory });
                    }
                    else
                    {
                        const std::optional<std::uint32_t> scalar = compute(count);
                        if (!scalar)
                        {
                            return std::nullopt;
                        }
                        inst(x86::Inst::kIdMovq, { vecOf(*vector), gpOf(*scalar, 64) });
                    }
                }
                return vector ? vectorTwoAddress(id, value, operation.Operands[0], vecOf(*vector)) : std::nullopt;
            }

            // A shuffle of words within one operand's half, its other half kept: PSHUFLW or
            // PSHUFHW.
            std::optional<std::uint32_t> wordShuffle(std::uint32_t value)
            {
                const Operation& operation = opOf(value);
                std::uint32_t low = 0;
                std::uint32_t high = 0;
                bool lowKept = true;
                bool highKept = true;
                for (std::uint32_t i = 0; i < 8; i++)
                {
                    const auto from = static_cast<std::uint32_t>((operation.Immediate >> (i * 4)) & 0xF);
                    const std::uint32_t half = i < 4 ? 0 : 4;
                    if (from < half || from >= half + 4)
                    {
                        return std::nullopt;
                    }
                    (i < 4 ? low : high) |= (from - half) << ((i % 4) * 2);
                    (i < 4 ? lowKept : highKept) = (i < 4 ? lowKept : highKept) && from == i;
                }
                if (!lowKept && !highKept)
                {
                    return std::nullopt;
                }
                const std::optional<std::uint32_t> source = compute(operation.Operands[0]);
                if (!source)
                {
                    return std::nullopt;
                }
                const std::uint32_t reg = hinted(value);
                inst(highKept ? x86::Inst::kIdPshuflw : x86::Inst::kIdPshufhw, { vecOf(reg), vecOf(*source), Imm(static_cast<std::int64_t>(highKept ? low : high)) });
                m_Value[value] = reg;
                return reg;
            }

            // A vector's lane as a general register's value: MOVD, MOVQ and PEXTRW.
            std::optional<std::uint32_t> laneOf(std::uint32_t value)
            {
                const Operation& operation = opOf(value);
                const auto lanes = static_cast<bil::LaneFormat>(operation.Auxiliary);
                const std::optional<std::uint32_t> vector = opOf(operation.Operands[0]).DataType == Type::V128 ? compute(operation.Operands[0]) : std::nullopt;
                if (!vector)
                {
                    return std::nullopt;
                }
                const std::uint32_t reg = hinted(value);
                if (lanes == bil::LaneFormat::I16x8 && operation.Immediate < 8)
                {
                    inst(x86::Inst::kIdPextrw, { gpOf(reg, 32), vecOf(*vector), Imm(static_cast<std::int64_t>(operation.Immediate)) });
                }
                else if (lanes == bil::LaneFormat::I32x4 && operation.Immediate == 0)
                {
                    inst(x86::Inst::kIdMovd, { gpOf(reg, 32), vecOf(*vector) });
                }
                else if (lanes == bil::LaneFormat::I64x2 && operation.Immediate <= 1)
                {
                    std::uint32_t from = *vector;
                    if (operation.Immediate == 1)
                    {
                        // The high quadword brought down first.
                        from = newRegister(RegisterClass::Vector);
                        inst(x86::Inst::kIdPshufd, { vecOf(from), vecOf(*vector), Imm(0xEE) });
                    }
                    inst(x86::Inst::kIdMovq, { gpOf(reg, 64), vecOf(from) });
                }
                else
                {
                    return std::nullopt;
                }
                m_Value[value] = reg;
                return reg;
            }

            // A vector, or a single in a register's low lane, computed into a vector
            // register once.
            std::optional<std::uint32_t> computeVector(std::uint32_t value)
            {
                using bil::LaneFormat;
                const Operation& operation = opOf(value);
                const auto lanes = static_cast<LaneFormat>(operation.Auxiliary);
                // Single-precision operations on the low lane, and those on whole vectors, of
                // single-precision lanes where they are arithmetic.
                constexpr std::pair<Opcode, InstId> ScalarTable[] = {
                    { Opcode::FAdd, x86::Inst::kIdAddss },
                    { Opcode::FSub, x86::Inst::kIdSubss },
                    { Opcode::FMul, x86::Inst::kIdMulss },
                    { Opcode::FDiv, x86::Inst::kIdDivss },
                    { Opcode::FMin, x86::Inst::kIdMinss },
                    { Opcode::FMax, x86::Inst::kIdMaxss },
                };
                constexpr std::pair<Opcode, InstId> ScalarUnaryTable[] = {
                    { Opcode::FSqrt, x86::Inst::kIdSqrtss },
                    { Opcode::FRecip, x86::Inst::kIdRcpss },
                    { Opcode::FRSqrt, x86::Inst::kIdRsqrtss },
                };
                constexpr std::pair<Opcode, InstId> PackedTable[] = {
                    { Opcode::VAdd, x86::Inst::kIdAddps },
                    { Opcode::VSub, x86::Inst::kIdSubps },
                    { Opcode::VMul, x86::Inst::kIdMulps },
                    { Opcode::VDiv, x86::Inst::kIdDivps },
                    { Opcode::VMin, x86::Inst::kIdMinps },
                    { Opcode::VMax, x86::Inst::kIdMaxps },
                    { Opcode::VUnpackLow, x86::Inst::kIdUnpcklps },
                    { Opcode::VUnpackHigh, x86::Inst::kIdUnpckhps },
                };
                constexpr std::pair<Opcode, InstId> PackedUnaryTable[] = {
                    { Opcode::VSqrt, x86::Inst::kIdSqrtps },
                    { Opcode::VRecip, x86::Inst::kIdRcpps },
                    { Opcode::VRSqrt, x86::Inst::kIdRsqrtps },
                };
                // Bitwise operations, of lanes of any format.
                constexpr std::pair<Opcode, InstId> BitwiseTable[] = {
                    { Opcode::VAnd, x86::Inst::kIdAndps },
                    { Opcode::VOr, x86::Inst::kIdOrps },
                    { Opcode::VXor, x86::Inst::kIdXorps },
                    { Opcode::VAndNot, x86::Inst::kIdAndnps },
                };
                const auto find = [&](const auto& table) -> InstId
                {
                    for (const auto& [code, id] : table)
                    {
                        if (code == operation.Code)
                        {
                            return id;
                        }
                    }
                    return x86::Inst::kIdNone;
                };
                std::uint32_t reg = Nothing;
                // An operation that rounds does so in MXCSR, the host's: the guest's as the operation reads
                // it, or else one of its own, which the host's is switched to around it. Its
                // last operand is the whole environment, or for a conversion from integers, a
                // rounding control.
                const bil::Shape shape = bil::info(operation.Code).Shape;
                const std::uint32_t mode = operation.Operands[bil::info(operation.Code).OperandCount - 1];
                const bool environment = shape == bil::Shape::RoundedBinary || shape == bil::Shape::RoundedUnary;
                const bool rounding = operation.Code == Opcode::VIntToFloat || (operation.Code == Opcode::IntToFloat && operation.DataType == Type::F32);
                if ((environment || rounding) && mode != m_SwitchedMXCSR && !(environment ? isCurrent(mode, slots::MXCSR) : isVectorRounding(mode)))
                {
                    const std::optional<x86::Mem> saved = switchMXCSR(mode, rounding);
                    if (!saved)
                    {
                        return std::nullopt;
                    }
                    m_SwitchedMXCSR = mode;
                    const std::optional<std::uint32_t> computed = computeVector(value);
                    m_SwitchedMXCSR = Nothing;
                    inst(x86::Inst::kIdLdmxcsr, { *saved });
                    return computed;
                }
                if (const InstId id = find(ScalarTable); id != x86::Inst::kIdNone && operation.DataType == Type::F32)
                {
                    return vectorTwoAddress(id, value, operation.Operands[0], vectorOperandOf(operation.Operands[1], 4));
                }
                if (const InstId id = find(ScalarUnaryTable); id != x86::Inst::kIdNone && operation.DataType == Type::F32)
                {
                    return vectorUnary(id, value, vectorOperandOf(operation.Operands[0], 4));
                }
                if (const InstId id = find(PackedTable); id != x86::Inst::kIdNone && lanes == LaneFormat::F32x4)
                {
                    return vectorTwoAddress(id, value, operation.Operands[0], vectorOperandOf(operation.Operands[1], 16));
                }
                if (const InstId id = find(PackedUnaryTable); id != x86::Inst::kIdNone && lanes == LaneFormat::F32x4)
                {
                    return vectorUnary(id, value, vectorOperandOf(operation.Operands[0], 16));
                }
                if (const InstId id = find(BitwiseTable); id != x86::Inst::kIdNone)
                {
                    return vectorTwoAddress(id, value, operation.Operands[0], vectorOperandOf(operation.Operands[1], 16));
                }
                if (const auto integer = std::ranges::find_if(IntegerVectorTable, [&](const IntegerVectorForm& form)
                {
                    return form.Code == operation.Code && form.Lanes == lanes;
                });
                    integer != std::end(IntegerVectorTable))
                {
                    return vectorTwoAddress(integer->Id, value, operation.Operands[0], vectorOperandOf(operation.Operands[1], 16));
                }
                if (const auto shift = std::ranges::find_if(VectorShiftTable, [&](const IntegerVectorForm& form)
                {
                    return form.Code == operation.Code && form.Lanes == lanes;
                });
                    shift != std::end(VectorShiftTable))
                {
                    return vectorShift(shift->Id, value);
                }
                switch (operation.Code)
                {
                case Opcode::VIntToFloat:
                    return lanes == LaneFormat::I32x4 ? vectorUnary(x86::Inst::kIdCvtdq2ps, value, vectorOperandOf(operation.Operands[0], 16)) : std::nullopt;
                case Opcode::VFloatToInt: {
                    // In MXCSR's rounding, or truncated.
                    InstId id = x86::Inst::kIdNone;
                    if (isVectorRounding(operation.Operands[1]))
                    {
                        id = x86::Inst::kIdCvtps2dq;
                    }
                    else if (isConstant(operation.Operands[1], 3))
                    {
                        id = x86::Inst::kIdCvttps2dq;
                    }
                    return id != x86::Inst::kIdNone && lanes == LaneFormat::F32x4 ? vectorUnary(id, value, vectorOperandOf(operation.Operands[0], 16)) : std::nullopt;
                }
                case Opcode::Const:
                    // Zero, the only vector the lifter writes.
                    if (operation.DataType != Type::V128 || operation.Immediate != 0 || operation.Auxiliary != 0)
                    {
                        return std::nullopt;
                    }
                    reg = hinted(value);
                    inst(x86::Inst::kIdXorps, { vecOf(reg), vecOf(reg) });
                    break;
                case Opcode::Load: {
                    const std::uint32_t size = operation.DataType == Type::V128 ? 16 : 4;
                    AddressForm form;
                    const std::optional<x86::Mem> memory = memoryOf(operation.Operands[0], size, form);
                    if (!memory)
                    {
                        return std::nullopt;
                    }
                    reg = hinted(value);
                    inst(size == 16 ? x86::Inst::kIdMovups : x86::Inst::kIdMovss, { vecOf(reg), *memory });
                    break;
                }
                case Opcode::FConvert: {
                    // An f80 rounded to a single, as FSTP stores it in the control word the
                    // conversion reads, through a cell.
                    if (operation.DataType != Type::F32 || opOf(operation.Operands[0]).DataType != Type::F80)
                    {
                        return std::nullopt;
                    }
                    const std::uint32_t control = isCurrent(operation.Operands[1], slots::FPUControl) ? Nothing : operation.Operands[1];
                    const std::optional<std::uint32_t> cell = newTemporaryCell();
                    if (!cell || !pushOrTakeX87(operation.Operands[0]))
                    {
                        return std::nullopt;
                    }
                    const std::optional<x86::Mem> saved = control == Nothing ? std::nullopt : switchControl(control, false, 1);
                    if (control != Nothing && !saved)
                    {
                        return std::nullopt;
                    }
                    inst(x86::Inst::kIdFstp, { spillCell(*cell, 4) });
                    if (saved)
                    {
                        inst(x86::Inst::kIdFldcw, { *saved });
                    }
                    reg = hinted(value);
                    inst(x86::Inst::kIdMovss, { vecOf(reg), spillCell(*cell, 4) });
                    break;
                }
                case Opcode::ExtractLane:
                    // A single in lane 0 is its vector's register.
                    if (!isLane(value, Opcode::ExtractLane, LaneFormat::F32x4, 0))
                    {
                        return std::nullopt;
                    }
                    return compute(operation.Operands[0]);
                case Opcode::IntToFloat: {
                    // CVTSI2SS into a register of its own.
                    const std::optional<Operand> integer = opOf(operation.Operands[0]).DataType == Type::I32 ? operandOf(operation.Operands[0], 32, false, true) : std::nullopt;
                    return vectorUnary(x86::Inst::kIdCvtsi2ss, value, integer);
                }
                case Opcode::VFCmp:
                    if (lanes != LaneFormat::F32x4 || operation.Immediate > 7)
                    {
                        return std::nullopt;
                    }
                    return vectorTwoAddress(x86::Inst::kIdCmpps, value, operation.Operands[0], vectorOperandOf(operation.Operands[1], 16), static_cast<std::uint32_t>(operation.Immediate));
                case Opcode::VShuffle: {
                    if (lanes == LaneFormat::I16x8)
                    {
                        return wordShuffle(value);
                    }
                    // SHUFPS: lanes 0 and 1 from the first operand, 2 and 3 from the second.
                    if (lanes != LaneFormat::F32x4)
                    {
                        return std::nullopt;
                    }
                    std::uint32_t order = 0;
                    for (std::uint32_t i = 0; i < 4; i++)
                    {
                        const auto from = static_cast<std::uint32_t>((operation.Immediate >> (i * 4)) & 0xF);
                        const std::uint32_t first = i < 2 ? 0 : 4;
                        if (from < first || from >= first + 4)
                        {
                            return std::nullopt;
                        }
                        order |= (from - first) << (i * 2);
                    }
                    return vectorTwoAddress(x86::Inst::kIdShufps, value, operation.Operands[0], vectorOperandOf(operation.Operands[1], 16), order);
                }
                case Opcode::InsertLane:
                    return insertLane(value);
                default:
                    return std::nullopt;
                }
                m_Value[value] = reg;
                return reg;
            }

            // A vector with one lane replaced, as SSE's moves and scalar operations leave it.
            std::optional<std::uint32_t> insertLane(std::uint32_t value)
            {
                using bil::LaneFormat;
                const Operation& operation = opOf(value);
                const auto lanes = static_cast<LaneFormat>(operation.Auxiliary);
                const std::uint32_t whole = operation.Operands[0];
                const std::uint32_t part = operation.Operands[1];
                const Operation& partOperation = opOf(part);
                // MOVQ and MOVD into a vector of their own: from memory, an MMX register or a
                // general one.
                if ((lanes == LaneFormat::I64x2 || lanes == LaneFormat::I32x4) && isZeroVectorWith(value, lanes, part))
                {
                    const bool quad = lanes == LaneFormat::I64x2;
                    const InstId id = quad ? x86::Inst::kIdMovq : x86::Inst::kIdMovd;
                    const std::uint32_t reg = hinted(value);
                    if (partOperation.Code == Opcode::Load && m_Foldable[part] && m_Value[part] == Nothing)
                    {
                        AddressForm form;
                        const std::optional<x86::Mem> memory = memoryOf(partOperation.Operands[0], quad ? 8 : 4, form);
                        if (!memory)
                        {
                            return std::nullopt;
                        }
                        inst(id, { vecOf(reg), *memory });
                    }
                    else if (quad && partOperation.Code == Opcode::GetState && isMMXSlot(static_cast<std::uint32_t>(partOperation.Immediate)) && m_Value[part] == Nothing)
                    {
                        inst(id, { vecOf(reg), mmxField(static_cast<std::uint32_t>(partOperation.Immediate)) });
                    }
                    else
                    {
                        const std::optional<std::uint32_t> scalar = compute(part);
                        if (!scalar)
                        {
                            return std::nullopt;
                        }
                        inst(id, { vecOf(reg), gpOf(*scalar, quad ? 64 : 32) });
                    }
                    m_Value[value] = reg;
                    return reg;
                }
                // PINSRW.
                if (lanes == LaneFormat::I16x8 && operation.Immediate < 8)
                {
                    const std::optional<std::uint32_t> scalar = compute(part);
                    return scalar ? vectorTwoAddress(x86::Inst::kIdPinsrw, value, whole, gpOf(*scalar, 32), static_cast<std::uint32_t>(operation.Immediate)) : std::nullopt;
                }
                if (lanes == LaneFormat::I64x2 && operation.Immediate <= 1)
                {
                    // MOVLPS and MOVHPS loads; MOVHLPS and MOVLHPS.
                    if (partOperation.Code == Opcode::Load && m_Foldable[part] && m_Value[part] == Nothing)
                    {
                        AddressForm form;
                        const std::optional<x86::Mem> memory = memoryOf(partOperation.Operands[0], 8, form);
                        return vectorTwoAddress(operation.Immediate == 0 ? x86::Inst::kIdMovlps : x86::Inst::kIdMovhps, value, whole, memory ? std::optional<Operand>(*memory) : std::nullopt);
                    }
                    // A quadword of another vector, or of a general register moved into one:
                    // MOVSD, MOVHLPS, MOVLHPS, or SHUFPD of the high ones.
                    std::uint32_t lane = 0;
                    std::optional<std::uint32_t> source;
                    if (partOperation.Code == Opcode::ExtractLane && static_cast<LaneFormat>(partOperation.Auxiliary) == LaneFormat::I64x2 && partOperation.Immediate <= 1 && opOf(partOperation.Operands[0]).DataType == Type::V128)
                    {
                        lane = static_cast<std::uint32_t>(partOperation.Immediate);
                        source = compute(partOperation.Operands[0]);
                    }
                    else if (const std::optional<std::uint32_t> scalar = compute(part))
                    {
                        source = newRegister(RegisterClass::Vector);
                        inst(x86::Inst::kIdMovq, { vecOf(*source), gpOf(*scalar, 64) });
                    }
                    if (!source)
                    {
                        return std::nullopt;
                    }
                    constexpr InstId MoveTable[2][2] = { { x86::Inst::kIdMovsd, x86::Inst::kIdMovhlps }, { x86::Inst::kIdMovlhps, x86::Inst::kIdShufpd } };
                    const InstId id = MoveTable[operation.Immediate][lane];
                    return id == x86::Inst::kIdShufpd ? vectorTwoAddress(id, value, whole, vecOf(*source), 2) : vectorTwoAddress(id, value, whole, vecOf(*source));
                }
                if ((lanes != LaneFormat::F32x4 && lanes != LaneFormat::I32x4) || operation.Immediate != 0)
                {
                    return std::nullopt;
                }
                // MOVSS and loads of a single, which zero the rest.
                const Operation& wholeOperation = opOf(whole);
                if (wholeOperation.Code == Opcode::Const && wholeOperation.Immediate == 0 && wholeOperation.Auxiliary == 0 && partOperation.Code == Opcode::Load && m_Foldable[part] && m_Value[part] == Nothing)
                {
                    AddressForm form;
                    const std::optional<x86::Mem> memory = memoryOf(partOperation.Operands[0], 4, form);
                    if (!memory)
                    {
                        return std::nullopt;
                    }
                    const std::uint32_t reg = hinted(value);
                    inst(x86::Inst::kIdMovss, { vecOf(reg), *memory });
                    m_Value[value] = reg;
                    return reg;
                }
                // A scalar operation on the vector's own low lane, done in place, used nowhere else,
                // where it rounds in MXCSR as the guest's is.
                if (m_Users[part] == 1 && m_Value[part] == Nothing && roundsInGuestMXCSR(partOperation))
                {
                    for (const auto& [code, id] : { std::pair{ Opcode::FAdd, x86::Inst::kIdAddss }, std::pair{ Opcode::FSub, x86::Inst::kIdSubss }, std::pair{ Opcode::FMul, x86::Inst::kIdMulss }, std::pair{ Opcode::FDiv, x86::Inst::kIdDivss }, std::pair{ Opcode::FMin, x86::Inst::kIdMinss }, std::pair{ Opcode::FMax, x86::Inst::kIdMaxss } })
                    {
                        if (partOperation.Code == code && partOperation.DataType == Type::F32 && isLowLaneOf(partOperation.Operands[0], whole))
                        {
                            const std::optional<std::uint32_t> reg = vectorTwoAddress(id, value, whole, vectorOperandOf(partOperation.Operands[1], 4));
                            if (reg)
                            {
                                m_Value[part] = *reg;
                            }
                            return reg;
                        }
                    }
                    if (partOperation.Code == Opcode::IntToFloat && opOf(partOperation.Operands[0]).DataType == Type::I32)
                    {
                        const std::optional<std::uint32_t> reg = vectorTwoAddress(x86::Inst::kIdCvtsi2ss, value, whole, operandOf(partOperation.Operands[0], 32, false, true));
                        if (reg)
                        {
                            m_Value[part] = *reg;
                        }
                        return reg;
                    }
                }
                // Any single or doubleword lane: MOVSS from its register.
                return vectorTwoAddress(x86::Inst::kIdMovss, value, whole, vectorOperandOf(part, 4).and_then([](const Operand& operand) -> std::optional<Operand>
                {
                    return operand.is_reg() ? std::optional<Operand>(operand) : std::nullopt;
                }));
            }

            static InstId setccOf(x86::CondCode condition)
            {
                return x86::Inst::setcc_from_cond(condition);
            }

            static InstId cmovOf(x86::CondCode condition)
            {
                return x86::Inst::cmovcc_from_cond(condition);
            }

            // An arithmetic operation whose flags no guest instruction reads: its host instruction,
            // which leaves RFLAGS as nothing may read it.
            // A bit as 0 or 1 in a register: a condition RFLAGS holds, an x87 comparison,
            // or the logic, comparisons and bits the lifter computes bits with (FXAM's).
            std::optional<std::uint32_t> computeBit(std::uint32_t value)
            {
                if (m_Value[value] != Nothing)
                {
                    return m_Value[value];
                }
                const Operation& operation = opOf(value);
                if (const std::optional<x86::CondCode> condition = flagCondition(value))
                {
                    const std::uint32_t reg = hinted(value);
                    inst(setccOf(*condition), { gpOf(reg, 8) });
                    inst(x86::Inst::kIdMovzx, { gpOf(reg, 32), gpOf(reg, 8) });
                    m_Value[value] = reg;
                    return reg;
                }
                if (const std::optional<FloatCondition> condition = floatCondition(value))
                {
                    return conditionOfFloat(value, *condition);
                }
                // A flag RFLAGS holds that no condition code reads, AF: from its image, or
                // where RFLAGS is kept, as any flag RFLAGS lost since is.
                for (std::uint32_t flag = 0; flag < FlagCount; flag++)
                {
                    const bool live = holds(flag, value);
                    std::swap(m_Held, m_SavedHeld);
                    const bool kept = m_FlagsSaved && holds(flag, value);
                    std::swap(m_Held, m_SavedHeld);
                    if ((!FlagConditionTable[flag] && live) || (kept && !live))
                    {
                        const std::uint32_t reg = hinted(value);
                        if (live)
                        {
                            inst(x86::Inst::kIdPushfq, {});
                            inst(x86::Inst::kIdPop, { gpOf(reg, 64) });
                        }
                        else
                        {
                            inst(x86::Inst::kIdMov, { gpOf(reg, 32), spillCell(m_FlagCell, 4) });
                        }
                        inst(x86::Inst::kIdShr, { gpOf(reg, 32), Imm(static_cast<std::int64_t>(FlagBitTable[flag])) });
                        inst(x86::Inst::kIdAnd, { gpOf(reg, 32), Imm(1) });
                        garble(AllFlags);
                        m_Value[value] = reg;
                        return reg;
                    }
                }
                // PF of a value no group's host instruction computed: its low byte tested.
                if (const FlagMatch match = bil::matchFlag(m_Block, value); match.Idiom == FlagIdiom::Parity && widthOf(opOf(match.Root).DataType) <= 32)
                {
                    const std::optional<std::uint32_t> root = compute(match.Root);
                    if (!root)
                    {
                        return std::nullopt;
                    }
                    inst(x86::Inst::kIdTest, { gpOf(*root, 8), gpOf(*root, 8) });
                    garble(AllFlags);
                    const std::uint32_t reg = hinted(value);
                    inst(x86::Inst::kIdSetp, { gpOf(reg, 8) });
                    inst(x86::Inst::kIdMovzx, { gpOf(reg, 32), gpOf(reg, 8) });
                    m_Value[value] = reg;
                    return reg;
                }
                constexpr std::pair<Opcode, InstId> LogicTable[] = { { Opcode::Or, x86::Inst::kIdOr }, { Opcode::And, x86::Inst::kIdAnd }, { Opcode::Xor, x86::Inst::kIdXor } };
                std::uint32_t reg = Nothing;
                switch (operation.Code)
                {
                case Opcode::Const:
                    reg = hinted(value);
                    inst(x86::Inst::kIdMov, { gpOf(reg, 32), Imm(static_cast<std::int64_t>(operation.Immediate & 1)) });
                    break;
                case Opcode::Or:
                case Opcode::And:
                case Opcode::Xor: {
                    const std::optional<std::uint32_t> left = computeBit(operation.Operands[0]);
                    const std::optional<std::uint32_t> right = left ? computeBit(operation.Operands[1]) : std::nullopt;
                    if (!right)
                    {
                        return std::nullopt;
                    }
                    reg = hinted(value);
                    copy(gpOf(reg, 64), gpOf(*left, 64));
                    inst(std::ranges::find(LogicTable, operation.Code, &std::pair<Opcode, InstId>::first)->second, { gpOf(reg, 32), gpOf(*right, 32) });
                    garble(AllFlags);
                    break;
                }
                case Opcode::Not: {
                    const std::optional<std::uint32_t> bit = computeBit(operation.Operands[0]);
                    if (!bit)
                    {
                        return std::nullopt;
                    }
                    reg = hinted(value);
                    copy(gpOf(reg, 64), gpOf(*bit, 64));
                    inst(x86::Inst::kIdXor, { gpOf(reg, 32), Imm(1) });
                    garble(AllFlags);
                    break;
                }
                case Opcode::Select: {
                    // The bits first, then the condition, tested where RFLAGS holds none.
                    const std::optional<std::uint32_t> chosen = computeBit(operation.Operands[1]);
                    const std::optional<std::uint32_t> otherwise = chosen ? computeBit(operation.Operands[2]) : std::nullopt;
                    std::optional<x86::CondCode> condition = otherwise ? flagCondition(operation.Operands[0]) : std::nullopt;
                    if (otherwise && !condition)
                    {
                        const std::optional<std::uint32_t> bit = computeBit(operation.Operands[0]);
                        if (!bit)
                        {
                            return std::nullopt;
                        }
                        inst(x86::Inst::kIdTest, { gpOf(*bit, 32), gpOf(*bit, 32) });
                        garble(AllFlags);
                        condition = x86::CondCode::kNE;
                    }
                    if (!condition)
                    {
                        return std::nullopt;
                    }
                    reg = hinted(value);
                    copy(gpOf(reg, 64), gpOf(*otherwise, 64));
                    inst(cmovOf(*condition), { gpOf(reg, 32), gpOf(*chosen, 32) });
                    break;
                }
                case Opcode::AddCarry:
                case Opcode::AddOverflow:
                case Opcode::SubBorrow:
                case Opcode::SubOverflow: {
                    // No group's host instruction holds it: the host's ADD, ADC, SUB or SBB on a
                    // copy of the left operand, from the carry in CF, which BT puts there.
                    const std::uint32_t width = widthOf(opOf(operation.Operands[0]).DataType);
                    const Operation& carry = opOf(operation.Operands[2]);
                    const bool constant = carry.Code == Opcode::Const;
                    const std::optional<std::uint32_t> left = width >= 8 && width <= 64 ? compute(operation.Operands[0]) : std::nullopt;
                    const std::optional<Operand> right = left ? operandOf(operation.Operands[1], width, width < 64, false) : std::nullopt;
                    const std::optional<std::uint32_t> in = right && !constant ? computeBit(operation.Operands[2]) : std::optional<std::uint32_t>(Nothing);
                    if (!right || !in)
                    {
                        return std::nullopt;
                    }
                    const bool adds = operation.Code == Opcode::AddCarry || operation.Code == Opcode::AddOverflow;
                    const std::uint32_t scratch = newRegister(RegisterClass::General);
                    copy(gpOf(scratch, 64), gpOf(*left, 64));
                    if (constant && (carry.Immediate & 1) == 0)
                    {
                        inst(adds ? x86::Inst::kIdAdd : x86::Inst::kIdSub, { gpOf(scratch, width), *right });
                    }
                    else
                    {
                        if (constant)
                        {
                            inst(x86::Inst::kIdStc, {});
                        }
                        else
                        {
                            inst(x86::Inst::kIdBt, { gpOf(*in, 32), Imm(0) });
                        }
                        inst(adds ? x86::Inst::kIdAdc : x86::Inst::kIdSbb, { gpOf(scratch, width), *right });
                    }
                    garble(AllFlags);
                    reg = hinted(value);
                    const bool overflow = operation.Code == Opcode::AddOverflow || operation.Code == Opcode::SubOverflow;
                    inst(overflow ? x86::Inst::kIdSeto : x86::Inst::kIdSetc, { gpOf(reg, 8) });
                    inst(x86::Inst::kIdMovzx, { gpOf(reg, 32), gpOf(reg, 8) });
                    break;
                }
                case Opcode::Equal:
                case Opcode::NotEqual: {
                    if (const std::optional<std::uint32_t> bit = bitTest(value))
                    {
                        return bit;
                    }
                    const std::uint32_t width = widthOf(opOf(operation.Operands[0]).DataType);
                    const std::optional<std::uint32_t> left = width <= 64 && width >= 8 ? compute(operation.Operands[0]) : std::nullopt;
                    // A quadword's immediate only where it fits sign-extended.
                    const std::uint64_t constant = opOf(operation.Operands[1]).Immediate;
                    const bool immediate = width < 64 || static_cast<std::int64_t>(constant) == static_cast<std::int32_t>(constant);
                    const std::optional<Operand> right = left ? operandOf(operation.Operands[1], width, immediate, false) : std::nullopt;
                    if (!right)
                    {
                        return std::nullopt;
                    }
                    inst(x86::Inst::kIdCmp, { gpOf(*left, width), *right });
                    garble(AllFlags);
                    reg = hinted(value);
                    inst(operation.Code == Opcode::Equal ? x86::Inst::kIdSete : x86::Inst::kIdSetne, { gpOf(reg, 8) });
                    inst(x86::Inst::kIdMovzx, { gpOf(reg, 32), gpOf(reg, 8) });
                    break;
                }
                case Opcode::Extract:
                case Opcode::Truncate: {
                    const std::uint32_t from = widthOf(opOf(operation.Operands[0]).DataType);
                    if (from > 64)
                    {
                        return std::nullopt;
                    }
                    const std::optional<std::uint32_t> source = compute(operation.Operands[0]);
                    if (!source)
                    {
                        return std::nullopt;
                    }
                    reg = hinted(value);
                    copy(gpOf(reg, 64), gpOf(*source, 64));
                    if (operation.Code == Opcode::Extract && operation.Immediate != 0)
                    {
                        inst(x86::Inst::kIdShr, { gpOf(reg, from == 64 ? 64 : 32), Imm(static_cast<std::int64_t>(operation.Immediate)) });
                    }
                    inst(x86::Inst::kIdAnd, { gpOf(reg, 32), Imm(1) });
                    garble(AllFlags);
                    break;
                }
                default:
                    return std::nullopt;
                }
                m_Value[value] = reg;
                return reg;
            }

            std::optional<std::uint32_t> clobbering(std::uint32_t value)
            {
                const Operation& operation = opOf(value);
                const std::uint32_t width = widthOf(operation.DataType);
                constexpr std::pair<Opcode, InstId> ClobberingTable[] = {
                    { Opcode::Add, x86::Inst::kIdAdd },
                    { Opcode::Sub, x86::Inst::kIdSub },
                    { Opcode::And, x86::Inst::kIdAnd },
                    { Opcode::Or, x86::Inst::kIdOr },
                    { Opcode::Xor, x86::Inst::kIdXor },
                    { Opcode::Neg, x86::Inst::kIdNeg },
                };
                InstId id = x86::Inst::kIdNone;
                for (const auto& [code, form] : ClobberingTable)
                {
                    if (code == operation.Code)
                    {
                        id = form;
                    }
                }
                std::optional<Operand> right;
                if (operation.Code != Opcode::Neg)
                {
                    right = operandOf(operation.Operands[1], width, true, true);
                    if (!right)
                    {
                        return std::nullopt;
                    }
                }
                const std::optional<std::uint32_t> reg = twoAddress(id, value, operation.Operands[0], operation.Code == Opcode::Neg ? Nothing : operation.Operands[1], width, right);
                garble(AllFlags);
                return reg;
            }

            // ADC and SBB whose flags nothing reads: (left operation right) operation zext(carry), where
            // RFLAGS still holds carry once the operands are computed.
            std::optional<std::uint32_t> withCarry(std::uint32_t value)
            {
                const Operation& operation = opOf(value);
                const Operation& outer = opOf(operation.Operands[1]);
                const Operation& inner = opOf(operation.Operands[0]);
                if (outer.Code != Opcode::ZeroExtend || opOf(outer.Operands[0]).DataType != Type::I1 || inner.Code != operation.Code || !isWidth(value))
                {
                    return std::nullopt;
                }
                const std::uint32_t width = widthOf(operation.DataType);
                if (!compute(inner.Operands[0]))
                {
                    return std::nullopt;
                }
                const std::optional<Operand> right = operandOf(inner.Operands[1], width, true, true);
                if (!right || !holds(Carry, outer.Operands[0]))
                {
                    return std::nullopt;
                }
                const std::optional<std::uint32_t> reg = twoAddress(operation.Code == Opcode::Add ? x86::Inst::kIdAdc : x86::Inst::kIdSbb, value, inner.Operands[0], inner.Operands[1], width, right);
                garble(AllFlags);
                return reg;
            }

            // A shift, rotate or IMUL whose flags nothing reads.
            std::optional<std::uint32_t> wide(std::uint32_t value)
            {
                const Operation& operation = opOf(value);
                const std::uint32_t width = widthOf(operation.DataType);
                WideShape shape;
                if (isRotate(operation.Code))
                {
                    std::uint32_t count = operation.Operands[1];
                    if (opOf(count).Code == Opcode::Truncate)
                    {
                        count = opOf(count).Operands[0];
                    }
                    if (!isWidth(value))
                    {
                        return std::nullopt;
                    }
                    // A rotate by any count in CL: the host's takes it modulo 32, and the
                    // width divides 32.
                    const bool constant = opOf(count).Code == Opcode::Const;
                    shape = { .Kind = operation.Code == Opcode::RotateLeft ? Form::RotateLeft : Form::RotateRight, .Left = operation.Operands[0], .Count = constant ? static_cast<std::uint32_t>(opOf(count).Immediate) : 0, .Counted = constant ? Nothing : count };
                }
                else if (const std::optional<WideShape> found = wideShape(value))
                {
                    shape = *found;
                }
                else
                {
                    return std::nullopt;
                }
                std::optional<Operand> right = Imm(static_cast<std::int64_t>(shape.Count));
                if (shape.Counted != Nothing)
                {
                    if (!computeBeforeCount(shape.Left))
                    {
                        return std::nullopt;
                    }
                    right = countInCL(shape.Counted);
                    if (!right)
                    {
                        return std::nullopt;
                    }
                }
                else if (shape.Kind == Form::Multiply)
                {
                    right = operandOf(shape.Right, width, true, true);
                    if (!right)
                    {
                        return std::nullopt;
                    }
                }
                const std::optional<std::uint32_t> reg = twoAddress(infoOf(shape.Kind).Id, value, shape.Left, shape.Kind == Form::Multiply ? shape.Right : Nothing, width, right);
                // By CL, as by a count other than one.
                leaveFlags(shape.Kind, shape.Counted != Nothing ? 2 : shape.Count);
                return reg;
            }

            // Host instruction id on the memory left was loaded from, where result goes back
            // there and nowhere else: whether it could, or nothing where it is not such an
            // operation. The store is then done.
            std::optional<bool> onMemory(InstId id, std::uint32_t result, std::uint32_t left, std::uint32_t width, const std::optional<Operand>& right)
            {
                constexpr InstId MemoryFormTable[] = {
                    x86::Inst::kIdAdd,
                    x86::Inst::kIdSub,
                    x86::Inst::kIdAdc,
                    x86::Inst::kIdSbb,
                    x86::Inst::kIdAnd,
                    x86::Inst::kIdOr,
                    x86::Inst::kIdXor,
                    x86::Inst::kIdInc,
                    x86::Inst::kIdDec,
                    x86::Inst::kIdNeg,
                };
                const std::uint32_t stored = result != Nothing ? m_StoredInto[result] : Nothing;
                if (stored == Nothing || m_Value[left] != Nothing || opOf(left).Code != Opcode::Load || (right && right->is_mem()) || std::ranges::find(MemoryFormTable, id) == std::end(MemoryFormTable))
                {
                    return std::nullopt;
                }
                AddressForm form;
                const std::optional<x86::Mem> memory = memoryOf(opOf(left).Operands[0], width / 8, form);
                if (!memory)
                {
                    return false;
                }
                if (right)
                {
                    inst(id, { *memory, *right });
                }
                else
                {
                    inst(id, { *memory });
                }
                if (!form.Stack)
                {
                    pendMarks(form, width / 8);
                }
                m_StoreDone[stored] = true;
                return true;
            }

            // Host instruction id on a copy of left, with right, the operand of value right
            // where it has one; the copy becomes result. Where result goes back into the low
            // byte or word of the register left was taken from, the copy is of that whole
            // register, which becomes the Insert's value too; where right is left, the copy
            // is both operands, so that left need not outlive it.
            std::optional<std::uint32_t> twoAddress(InstId id, std::uint32_t result, std::uint32_t left, std::uint32_t rightValue, std::uint32_t width, const std::optional<Operand>& right)
            {
                if (const std::optional<bool> done = onMemory(id, result, left, width, right))
                {
                    return *done ? std::optional<std::uint32_t>(Nothing) : std::nullopt;
                }
                const std::uint32_t inserted = result != Nothing ? m_InsertedInto[result] : Nothing;
                const bool inPlace = inserted != Nothing && m_Value[inserted] == Nothing && width < 32 && isLowPartOf(left, opOf(inserted).Operands[0], width);
                const std::uint32_t target = inPlace ? inserted : result;
                const std::optional<std::uint32_t> source = compute(inPlace ? opOf(inserted).Operands[0] : left);
                if (!source)
                {
                    return std::nullopt;
                }
                const std::uint32_t reg = hinted(target);
                const std::uint8_t hint = m_Code.Registers[reg].Hint;
                if (id == x86::Inst::kIdImul && right && right->is_imm() && !inPlace)
                {
                    // IMUL by a constant writes a register of its own.
                    inst(id, { gpOf(reg, width), gpOf(*source, width), *right });
                    if (result != Nothing)
                    {
                        m_Value[result] = reg;
                    }
                    return reg;
                }
                // Where the source dies at the copy, its register passes on: it may as well
                // be the one the result wants. The last such copy is where it dies, unless
                // it is a slot's value and has that slot's home.
                if (!m_HintOwn[*source] && hint != 0xFF)
                {
                    m_Code.Registers[*source].Hint = hint;
                }
                copy(gpOf(reg, 64), gpOf(*source, 64));
                if (!right)
                {
                    inst(id, { gpOf(reg, width) });
                }
                else if (rightValue == left && right->is_reg())
                {
                    inst(id, { gpOf(reg, width), gpOf(reg, width) });
                }
                else
                {
                    inst(id, { gpOf(reg, width), *right });
                }
                if (result != Nothing)
                {
                    m_Value[result] = reg;
                }
                if (inPlace)
                {
                    m_Value[inserted] = reg;
                }
                return reg;
            }

            // RFLAGS no longer holds those flags: the current instruction's code changed
            // them.
            // The flags a shift, rotate or IMUL by count leaves: those it defines, which the
            // passes found nothing reads, garbage; those the guest's leaves undefined, as
            // Held::Kind::Undefined; the rest as they were.
            void leaveFlags(Form kind, std::uint32_t count)
            {
                std::uint8_t defined = 0;
                std::uint8_t undefined = 0;
                const bool once = (count & 31) == 1;
                if (kind == Form::Multiply)
                {
                    defined = bitOf(Carry) | bitOf(Overflow);
                    undefined = bitOf(Parity) | bitOf(Adjust) | bitOf(Zero) | bitOf(Sign);
                }
                else if ((count & 31) == 0)
                {
                    return;
                }
                else if (kind == Form::RotateLeft || kind == Form::RotateRight)
                {
                    defined = bitOf(Carry) | (once ? bitOf(Overflow) : 0);
                    undefined = once ? 0 : bitOf(Overflow);
                }
                else
                {
                    defined = bitOf(Carry) | bitOf(Parity) | bitOf(Zero) | bitOf(Sign) | (once ? bitOf(Overflow) : 0);
                    undefined = bitOf(Adjust) | (once ? 0 : bitOf(Overflow));
                }
                garble(defined);
                for (std::uint32_t flag = 0; flag < FlagCount; flag++)
                {
                    if ((undefined & bitOf(flag)) != 0)
                    {
                        m_Held[flag] = { .What = Held::Kind::Undefined, .Operation = m_FlagSlot[flag], .Instruction = m_Instruction };
                    }
                }
            }

            void garble(std::uint8_t flags)
            {
                for (std::uint32_t flag = 0; flag < FlagCount; flag++)
                {
                    if ((flags & bitOf(flag)) != 0)
                    {
                        m_Held[flag] = { .What = Held::Kind::Garbage, .Operation = Nothing, .Instruction = m_Instruction };
                    }
                }
            }

            // value as an operand of width bits: an immediate, a memory operand where its
            // load folds, or its register.
            std::optional<Operand> operandOf(std::uint32_t value, std::uint32_t width, bool immediate, bool memory)
            {
                const Operation& operation = opOf(value);
                if (immediate && operation.Code == Opcode::Const && m_Value[value] == Nothing)
                {
                    return Imm(static_cast<std::int64_t>(static_cast<std::int32_t>(static_cast<std::uint32_t>(operation.Immediate))));
                }
                if (memory && operation.Code == Opcode::Load && m_Foldable[value] && m_Value[value] == Nothing)
                {
                    AddressForm form;
                    std::optional<x86::Mem> mem = memoryOf(operation.Operands[0], width / 8, form);
                    if (!mem)
                    {
                        return std::nullopt;
                    }
                    return *mem;
                }
                const std::optional<std::uint32_t> reg = compute(value);
                if (!reg)
                {
                    return std::nullopt;
                }
                return gpOf(*reg, width);
            }

            // The flags group's host instruction, in an instruction that writes the guest's
            // flags with RFLAGS kept from then on, while what it holds is read after: see
            // saveFlags.
            bool emitGroup(Group& group)
            {
                if (!keepUndefined(group))
                {
                    return false;
                }
                // A carry alone, which no flag of the guest keeps: see the groups.
                if (!m_SetsFlags || group.Mask == 0)
                {
                    return selectGroup(group);
                }
                // Its operands' code first, while RFLAGS is still kept from what that code
                // writes: once restored, it no longer is.
                if (!computeOperands(group))
                {
                    return failed(m_Instruction);
                }
                // An earlier group's flags, kept, are RFLAGS' again for this one to write.
                restoreFlags();
                if (!selectGroup(group))
                {
                    return false;
                }
                m_GuardFlags = true;
                m_GuardFrom = m_At + 1;
                return true;
            }

            // A group's integer operands in registers, but for constants and the loads that
            // fold into its host instruction, whose code runs with it.
            bool computeOperands(const Group& group)
            {
                for (const std::uint32_t value : { group.Left, group.Right, group.Counted })
                {
                    if (value == Nothing)
                    {
                        continue;
                    }
                    const Operation& operation = opOf(value);
                    if (!bil::isIn(operation.DataType, bil::IntegerTypeMask) || operation.Code == Opcode::Const || (operation.Code == Opcode::Load && m_Foldable[value]))
                    {
                        continue;
                    }
                    if (!compute(value))
                    {
                        return false;
                    }
                }
                return true;
            }

            // The flags group's host instruction leaves undefined that the guest's leaves
            // as they were (AND's AF), where RFLAGS holds them and an operation after reads them:
            // computed as bits first, which the flags' reconciliation merges back.
            bool keepUndefined(const Group& group)
            {
                for (std::uint32_t flag = 0; flag < FlagCount; flag++)
                {
                    const std::uint32_t current = m_FlagSlot[flag];
                    if ((group.Undefined & bitOf(flag)) == 0 || group.Written[flag] != Nothing || current == AtEntry || m_Value[current] != Nothing || !holdsCurrent(flag))
                    {
                        continue;
                    }
                    const bool read = std::ranges::any_of(std::span(m_Ops).subspan(m_At + 1), [&](const Operation& operation)
                    {
                        const std::uint32_t count = bil::info(operation.Code).OperandCount;
                        return operation.Code != Opcode::SetState && std::ranges::find(std::span(operation.Operands).first(count), current) != std::span(operation.Operands).first(count).end();
                    });
                    if (read && !computeBit(current))
                    {
                        return false;
                    }
                }
                return true;
            }

            bool selectGroup(Group& group)
            {
                group.Emitted = true;
                const FormInfo& info = infoOf(group.Kind);
                const std::uint32_t width = widthOf(opOf(group.Left).DataType);
                // The operands first, whose code may change RFLAGS, then the carry in CF: one an
                // earlier group computes, from its host instruction, or a bit by BT.
                if (group.CarryIn != Nothing && (!compute(group.Left) || (opOf(group.Right).Code != Opcode::Const && !(opOf(group.Right).Code == Opcode::Load && m_Foldable[group.Right]) && !compute(group.Right))))
                {
                    return failed(m_Instruction);
                }
                if (group.CarryIn != Nothing && !holds(Carry, group.CarryIn) && m_GroupAt[group.CarryIn] != Nothing)
                {
                    Group& earlier = m_Groups[m_GroupAt[group.CarryIn]];
                    if (&earlier != &group && earlier.Kind != Form::None && !earlier.Emitted && earlier.Written[Carry] == group.CarryIn && !emitGroup(earlier))
                    {
                        return false;
                    }
                }
                if (group.CarryIn != Nothing && !holds(Carry, group.CarryIn))
                {
                    // Into RFLAGS as it is, where the guest's flags may be kept apart.
                    const std::optional<std::uint32_t> bit = computeBit(group.CarryIn);
                    if (!bit)
                    {
                        return failed(m_Held[Carry].Instruction != Nothing ? m_Held[Carry].Instruction : m_Instruction);
                    }
                    inst(x86::Inst::kIdBt, { gpOf(*bit, 32), Imm(0) });
                    garble(AllFlags);
                    m_Held[Carry] = { .What = Held::Kind::Value, .Operation = group.CarryIn, .Instruction = m_Instruction };
                }
                if (group.Kind == Form::FloatCompare && opOf(group.Left).DataType == Type::F80)
                {
                    // FCOMI's flags, which FUCOMIP's are but for the invalid operation on
                    // quiet NaNs, which bIL does not keep.
                    if (!compareX87(group.Left, group.Right))
                    {
                        return failed(m_Instruction);
                    }
                    holdFlags(group);
                    return true;
                }
                if (group.Kind == Form::FloatCompare)
                {
                    const std::optional<std::uint32_t> left = compute(group.Left);
                    const std::optional<Operand> right = vectorOperandOf(group.Right, 4);
                    if (!left || !right)
                    {
                        return failed(m_Instruction);
                    }
                    inst(info.Id, { vecOf(*left), *right });
                    holdFlags(group);
                    return true;
                }
                const bool needed = group.Result != Nothing && m_Needed[group.Result];
                const bool unary = group.Kind == Form::Increment || group.Kind == Form::Decrement || group.Kind == Form::Negate;
                const bool counted = group.Kind >= Form::ShiftLeft;
                std::optional<Operand> right;
                if (group.Counted != Nothing)
                {
                    // By CL, which leaves the flags where it is zero: they must hold what
                    // the guest's do as it starts, once the count's code has run.
                    if (!computeBeforeCount(group.Left))
                    {
                        return failed(m_Instruction);
                    }
                    right = countInCL(group.Counted);
                    if (!right)
                    {
                        return failed(m_Instruction);
                    }
                    if (!keepCounted(group))
                    {
                        return false;
                    }
                }
                else if (counted)
                {
                    right = Imm(static_cast<std::int64_t>(group.Count));
                }
                else if (!unary)
                {
                    right = operandOf(group.Right, width, true, true);
                    if (!right)
                    {
                        return failed(m_Instruction);
                    }
                }
                if (!needed && (group.Kind == Form::Sub || group.Kind == Form::And))
                {
                    // CMP and TEST, whose left operand may be memory where the right is
                    // not.
                    const bool rightInMemory = right->is_mem();
                    const std::optional<Operand> left = operandOf(group.Left, width, false, !rightInMemory);
                    if (!left)
                    {
                        return failed(m_Instruction);
                    }
                    Operand second = *right;
                    Operand first = *left;
                    if (group.Kind == Form::And && first.is_reg() && second.is_mem())
                    {
                        std::swap(first, second);
                    }
                    inst(group.Kind == Form::Sub ? x86::Inst::kIdCmp : x86::Inst::kIdTest, { first, second });
                }
                else if (!twoAddress(info.Id, group.Result, group.Left, unary || counted ? Nothing : group.Right, width, right))
                {
                    return failed(m_Instruction);
                }
                holdFlags(group);
                return true;
            }

            // The value a shift or rotate by CL takes, computed before its count goes to CL:
            // its own code may shift by CL too. A load folded into the instruction reads
            // memory there instead.
            bool computeBeforeCount(std::uint32_t left)
            {
                return (opOf(left).Code == Opcode::Load && m_Foldable[left]) || compute(left).has_value();
            }

            // A count in a register, in CL for the host's shift or rotate, which masks it to
            // five bits itself: a byte's masked so, the byte. Computed last before the
            // instruction, as code computing anything else may use CL.
            std::optional<Operand> countInCL(std::uint32_t count)
            {
                const Operation& masked = opOf(count);
                if (masked.Code == Opcode::And && isConstant(masked.Operands[1], 31) && opOf(masked.Operands[0]).Code == Opcode::ZeroExtend && widthOf(opOf(opOf(masked.Operands[0]).Operands[0]).DataType) == 8)
                {
                    count = opOf(masked.Operands[0]).Operands[0];
                }
                const std::optional<std::uint32_t> reg = compute(count);
                if (!reg)
                {
                    return std::nullopt;
                }
                copy(x86::rcx, gpOf(*reg, 64));
                return x86::cl;
            }

            // Whether RFLAGS holds, or holds once merged, the flags a group by CL keeps
            // where its count is zero.
            bool keepCounted(const Group& group)
            {
                // A flag RFLAGS does not hold is merged as its bit, computed if no code has
                // computed it yet (an ADD on ESP folded into addresses computes no flags).
                std::vector<FlagBit> merged;
                for (std::uint32_t flag = 0; flag < FlagCount; flag++)
                {
                    const std::uint32_t kept = group.Kept[flag];
                    if (kept == Nothing || holds(flag, kept))
                    {
                        continue;
                    }
                    if (kept == AtEntry || opOf(kept).DataType != Type::I1)
                    {
                        return failed(m_Held[flag].Instruction != Nothing ? m_Held[flag].Instruction : m_Instruction);
                    }
                    merged.push_back({ .Position = FlagBitTable[flag], .Flag = flag, .Value = kept });
                }
                return merged.empty() || mergeFlags(merged);
            }

            // RFLAGS as group's host instruction left it.
            void holdFlags(const Group& group)
            {
                for (std::uint32_t flag = 0; flag < FlagCount; flag++)
                {
                    const std::uint8_t bit = bitOf(flag);
                    // One the guest's leaves undefined holds what the lifter wrote, which any
                    // value is.
                    if (((group.Defined | group.Undefined) & bit) != 0 && group.Written[flag] != Nothing)
                    {
                        m_Held[flag] = { .What = Held::Kind::Value, .Operation = group.Written[flag], .Instruction = m_Instruction };
                    }
                    else if ((group.Undefined & bit) != 0)
                    {
                        m_Held[flag] = { .What = Held::Kind::Undefined, .Operation = m_FlagSlot[flag], .Instruction = m_Instruction };
                    }
                    else if ((group.Defined & bit) != 0)
                    {
                        m_Held[flag] = { .What = Held::Kind::Garbage, .Operation = Nothing, .Instruction = m_Instruction };
                    }
                }
            }

            // Addresses.

            bool place(AddressForm& form, std::uint32_t value, std::uint32_t shift)
            {
                if (shift == 0 && form.Base == Nothing)
                {
                    form.Base = value;
                    return true;
                }
                if (form.Index == Nothing)
                {
                    form.Index = value;
                    form.Shift = shift;
                    return true;
                }
                return false;
            }

            // Whether value is ESP's, as the instruction starts or after it moves.
            bool isStackValue(std::uint32_t value) const
            {
                const Operation& operation = opOf(value);
                return (operation.Code == Opcode::GetState && operation.Immediate == slots::ESP) || m_Slot[slots::ESP] == value;
            }

            // A byte or word from above bit 0, as AH and its kind: RORX brings it to the
            // bottom without changing the flags.
            std::optional<std::uint32_t> extractHigh(std::uint32_t value)
            {
                const Operation& operation = opOf(value);
                const std::uint32_t width = widthOf(operation.DataType);
                const std::uint32_t field = operation.Auxiliary;
                const std::uint32_t from = widthOf(opOf(operation.Operands[0]).DataType);
                if (!m_BMI2 || (field != 8 && field != 16) || operation.Immediate + field > from || from > 32 || width < field)
                {
                    return std::nullopt;
                }
                const std::optional<std::uint32_t> source = compute(operation.Operands[0]);
                if (!source)
                {
                    return std::nullopt;
                }
                const std::uint32_t reg = hinted(value);
                inst(x86::Inst::kIdRorx, { gpOf(reg, 32), gpOf(*source, 32), Imm(static_cast<std::int64_t>(operation.Immediate)) });
                if (width > field)
                {
                    inst(x86::Inst::kIdMovzx, { gpOf(reg, 32), gpOf(reg, field) });
                }
                m_Value[value] = reg;
                return reg;
            }

            // A shift by a count in a register: by BMI2's SHLX, SHRX and SARX, which leave the
            // flags alone, or by CL. bIL's shifts take the count modulo the width, as the
            // host's of 32 and 64 bits do; a byte's or word's, extended first, must be known
            // to be below it.
            std::optional<std::uint32_t> variableShift(std::uint32_t value)
            {
                const Operation& operation = opOf(value);
                const std::uint32_t width = widthOf(operation.DataType);

                struct VariableShift
                {
                    Opcode Code;
                    InstId Flagless;
                    InstId ByCL;
                };

                constexpr VariableShift ShiftTable[] = {
                    { Opcode::ShiftLeft, x86::Inst::kIdShlx, x86::Inst::kIdShl },
                    { Opcode::ShiftRight, x86::Inst::kIdShrx, x86::Inst::kIdShr },
                    { Opcode::ShiftRightArithmetic, x86::Inst::kIdSarx, x86::Inst::kIdSar },
                };
                const auto form = std::ranges::find(ShiftTable, operation.Code, &VariableShift::Code);
                if (form == std::end(ShiftTable) || (width < 32 && !below(operation.Operands[1], width)))
                {
                    return std::nullopt;
                }
                const std::optional<std::uint32_t> source = compute(operation.Operands[0]);
                const std::optional<std::uint32_t> count = source ? compute(operation.Operands[1]) : std::nullopt;
                if (!count)
                {
                    return std::nullopt;
                }
                const std::uint32_t size = std::max(width, 32u);
                std::uint32_t from = *source;
                if (width < 32 && operation.Code != Opcode::ShiftLeft)
                {
                    from = newRegister(RegisterClass::General);
                    inst(operation.Code == Opcode::ShiftRight ? x86::Inst::kIdMovzx : x86::Inst::kIdMovsx, { gpOf(from, 32), gpOf(*source, width) });
                }
                const std::uint32_t reg = hinted(value);
                if (m_BMI2)
                {
                    inst(form->Flagless, { gpOf(reg, size), gpOf(from, size), gpOf(*count, size) });
                }
                else
                {
                    copy(gpOf(reg, 64), gpOf(from, 64));
                    copy(x86::rcx, gpOf(*count, 64));
                    inst(form->ByCL, { gpOf(reg, size), x86::cl });
                    garble(AllFlags);
                }
                m_Value[value] = reg;
                return reg;
            }

            // A byte written into bits 8 to 15, as to AH: the rest kept, and with BMI2 the
            // flags too.
            std::optional<std::uint32_t> insertHighByte(std::uint32_t value)
            {
                const Operation& operation = opOf(value);
                const std::optional<std::uint32_t> whole = compute(operation.Operands[0]);
                const std::optional<std::uint32_t> part = whole ? compute(operation.Operands[1]) : std::nullopt;
                if (!part)
                {
                    return std::nullopt;
                }
                const std::uint32_t reg = hinted(value);
                if (m_BMI2)
                {
                    // Rotated into the low byte and back, by RORX, leaving the flags alone.
                    inst(x86::Inst::kIdRorx, { gpOf(reg, 32), gpOf(*whole, 32), Imm(8) });
                    inst(x86::Inst::kIdMov, { gpOf(reg, 8), gpOf(*part, 8) });
                    inst(x86::Inst::kIdRorx, { gpOf(reg, 32), gpOf(reg, 32), Imm(24) });
                    m_Value[value] = reg;
                    return reg;
                }
                const std::uint32_t byte = newRegister(RegisterClass::General);
                inst(x86::Inst::kIdMovzx, { gpOf(byte, 32), gpOf(*part, 8) });
                inst(x86::Inst::kIdShl, { gpOf(byte, 32), Imm(8) });
                copy(gpOf(reg, 64), gpOf(*whole, 64));
                inst(x86::Inst::kIdAnd, { gpOf(reg, 32), Imm(static_cast<std::int64_t>(static_cast<std::int32_t>(0xFFFF00FFu))) });
                inst(x86::Inst::kIdOr, { gpOf(reg, 32), gpOf(byte, 32) });
                garble(AllFlags);
                m_Value[value] = reg;
                return reg;
            }

            // Trailing zeros by BSF, leading zeros by BSR's index of the highest bit set, which
            // is width - 1 less them; for zero, which leaves ZF set, the width, by CMOVZ.
            std::optional<std::uint32_t> bitScan(std::uint32_t value)
            {
                const Operation& operation = opOf(value);
                const std::uint32_t width = widthOf(operation.DataType);
                const std::optional<Operand> source = width == 16 || width == 32 ? operandOf(operation.Operands[0], width, false, true) : std::nullopt;
                if (!source)
                {
                    return std::nullopt;
                }
                const bool trailing = operation.Code == Opcode::TrailingZeros;
                const std::uint32_t reg = hinted(value);
                const std::uint32_t zero = newRegister(RegisterClass::General);
                // For BSR, what the XOR after takes to the width.
                inst(x86::Inst::kIdMov, { gpOf(zero, 32), Imm(static_cast<std::int64_t>(trailing ? width : 2 * width - 1)) });
                inst(trailing ? x86::Inst::kIdBsf : x86::Inst::kIdBsr, { gpOf(reg, width), *source });
                inst(x86::Inst::kIdCmovz, { gpOf(reg, 32), gpOf(zero, 32) });
                if (!trailing)
                {
                    inst(x86::Inst::kIdXor, { gpOf(reg, 32), Imm(static_cast<std::int64_t>(width - 1)) });
                }
                garble(AllFlags);
                m_Value[value] = reg;
                return reg;
            }

            void lockedInst(InstId id, std::initializer_list<Operand> operands)
            {
                inst(id, operands);
                m_Code.Code.back().Options = InstOptions::kX86_Lock;
            }

            // A locked read-modify-write, as the guest's: XADD and XCHG give memory's old
            // value; AND, OR and XOR the locked forms where nothing reads it.
            bool atomic(std::uint32_t value)
            {
                using bil::AtomicOperation;
                const Operation& operation = opOf(value);
                const std::uint32_t width = widthOf(operation.DataType);
                constexpr std::pair<AtomicOperation, InstId> LockedTable[] = {
                    { AtomicOperation::Add, x86::Inst::kIdXadd },
                    { AtomicOperation::Exchange, x86::Inst::kIdXchg },
                    { AtomicOperation::And, x86::Inst::kIdAnd },
                    { AtomicOperation::Or, x86::Inst::kIdOr },
                    { AtomicOperation::Xor, x86::Inst::kIdXor },
                };
                const auto atomic = static_cast<AtomicOperation>(operation.Immediate);
                const auto form = std::ranges::find(LockedTable, atomic, &std::pair<AtomicOperation, InstId>::first);
                const bool returns = atomic == AtomicOperation::Add || atomic == AtomicOperation::Exchange;
                if (form == std::end(LockedTable) || width > 32)
                {
                    return false;
                }
                if (lockedBit(value))
                {
                    return true;
                }
                // AND, OR and XOR whose old value only the instruction's flags read: the locked
                // form is their group's host instruction, which sets them from the result.
                Group* flagged = nullptr;
                if (!returns)
                {
                    constexpr std::pair<AtomicOperation, Form> GroupTable[] = { { AtomicOperation::And, Form::And }, { AtomicOperation::Or, Form::Or }, { AtomicOperation::Xor, Form::Xor } };
                    const std::uint32_t at = m_GroupAt[value];
                    Group* group = at != Nothing ? &m_Groups[at] : nullptr;
                    const auto kind = std::ranges::find(GroupTable, atomic, &std::pair<AtomicOperation, Form>::first);
                    const bool only = group && !group->Emitted && group->Kind == kind->second && group->Left == value && group->Right == operation.Operands[1] && m_Users[value] == 1 && m_User[value] == group->Result && !m_Needed[group->Result];
                    if (!only && m_Needed[value])
                    {
                        return false;
                    }
                    flagged = only ? group : nullptr;
                }
                const std::optional<Operand> argument = operandOf(operation.Operands[1], width, !returns, false);
                AddressForm address;
                const std::optional<x86::Mem> memory = argument ? memoryOf(operation.Operands[0], width / 8, address) : std::nullopt;
                if (!memory)
                {
                    return false;
                }
                if (returns)
                {
                    const std::uint32_t reg = hinted(value);
                    copy(gpOf(reg, 64), argument->as<x86::Gp>().r64());
                    // XCHG with memory is locked without the prefix.
                    if (atomic == AtomicOperation::Exchange)
                    {
                        inst(form->second, { *memory, gpOf(reg, width) });
                    }
                    else
                    {
                        lockedInst(form->second, { *memory, gpOf(reg, width) });
                        garble(AllFlags);
                    }
                    m_Value[value] = reg;
                }
                else if (flagged)
                {
                    // As emitGroup does.
                    if (!keepUndefined(*flagged))
                    {
                        return false;
                    }
                    if (m_SetsFlags)
                    {
                        restoreFlags();
                    }
                    lockedInst(form->second, { *memory, *argument });
                    garble(AllFlags);
                    flagged->Emitted = true;
                    holdFlags(*flagged);
                    if (m_SetsFlags)
                    {
                        m_GuardFlags = true;
                        m_GuardFrom = m_At + 1;
                    }
                }
                else
                {
                    lockedInst(form->second, { *memory, *argument });
                    garble(AllFlags);
                }
                if (!address.Stack)
                {
                    pendMarks(address, width / 8);
                }
                return true;
            }

            // A bit of memory set, cleared or complemented, its old bit read: the lifter's
            // BTS, BTR and BTC with LOCK, as or, and(not) or xor of shl(1, k), and
            // extract(shr(old, k), 0). The host's, by an index known below the width, and
            // SETC.
            bool lockedBit(std::uint32_t value)
            {
                using bil::AtomicOperation;
                const Operation& operation = opOf(value);
                const std::uint32_t width = widthOf(operation.DataType);
                constexpr std::pair<AtomicOperation, InstId> BitTable[] = {
                    { AtomicOperation::Or, x86::Inst::kIdBts },
                    { AtomicOperation::And, x86::Inst::kIdBtr },
                    { AtomicOperation::Xor, x86::Inst::kIdBtc },
                };
                const auto atomic = static_cast<AtomicOperation>(operation.Immediate);
                const auto form = std::ranges::find(BitTable, atomic, &std::pair<AtomicOperation, InstId>::first);
                if (form == std::end(BitTable) || width < 16 || width > 32 || m_Users[value] != 1)
                {
                    return false;
                }
                const Operation& mask = opOf(operation.Operands[1]);
                const std::optional<std::uint32_t> count = atomic == AtomicOperation::And ? (mask.Code == Opcode::Not ? singleBitOf(mask.Operands[0]) : std::nullopt) : singleBitOf(operation.Operands[1]);
                const std::uint32_t shifted = m_User[value];
                const Operation& shift = opOf(shifted);
                if (!count || !below(*count, width) || shift.Code != Opcode::ShiftRight || shift.Operands[0] != value || shift.Operands[1] != *count || m_Users[shifted] != 1)
                {
                    return false;
                }
                const std::uint32_t old = m_User[shifted];
                const Operation& extract = opOf(old);
                if (extract.Code != Opcode::Extract || extract.DataType != Type::I1 || extract.Immediate != 0)
                {
                    return false;
                }
                const Operation& index = opOf(*count);
                std::optional<Operand> bit;
                if (index.Code == Opcode::Const)
                {
                    bit = Imm(static_cast<std::int64_t>(index.Immediate));
                }
                else if (const std::optional<std::uint32_t> reg = bitIndexOf(*count))
                {
                    bit = gpOf(*reg, width);
                }
                AddressForm address;
                const std::optional<x86::Mem> memory = bit ? memoryOf(operation.Operands[0], width / 8, address) : std::nullopt;
                if (!memory)
                {
                    return false;
                }
                lockedInst(form->second, { *memory, *bit });
                garble(AllFlags);
                const std::uint32_t reg = hinted(old);
                inst(x86::Inst::kIdSetc, { gpOf(reg, 8) });
                inst(x86::Inst::kIdMovzx, { gpOf(reg, 32), gpOf(reg, 8) });
                m_Value[old] = reg;
                if (!address.Stack)
                {
                    pendMarks(address, width / 8);
                }
                return true;
            }

            // CMPXCHG, locked, through the accumulator: memory's old value is in it after.
            bool compareExchange(std::uint32_t value)
            {
                const Operation& operation = opOf(value);
                const std::uint32_t width = widthOf(operation.DataType);
                if (width > 32)
                {
                    return false;
                }
                const std::optional<std::uint32_t> expected = compute(operation.Operands[1]);
                const std::optional<std::uint32_t> replacement = expected ? compute(operation.Operands[2]) : std::nullopt;
                AddressForm address;
                const std::optional<x86::Mem> memory = replacement ? memoryOf(operation.Operands[0], width / 8, address) : std::nullopt;
                if (!memory)
                {
                    return false;
                }
                constexpr std::pair<std::uint32_t, x86::Gp> AccumulatorTable[] = { { 8, x86::al }, { 16, x86::ax }, { 32, x86::eax } };
                const x86::Gp accumulator = std::ranges::find(AccumulatorTable, width, &std::pair<std::uint32_t, x86::Gp>::first)->second;
                copy(x86::rax, gpOf(*expected, 64));
                lockedInst(x86::Inst::kIdCmpxchg, { *memory, gpOf(*replacement, width), accumulator });
                // Which AsmJit has as read only: a mismatch loads it.
                m_Code.Code.back().Writes = maskOf(x86::rax);
                garble(AllFlags);
                const std::uint32_t reg = hinted(value);
                copy(gpOf(reg, 64), x86::rax);
                m_Value[value] = reg;
                if (!address.Stack)
                {
                    pendMarks(address, width / 8);
                }
                return true;
            }

            // 64-bit integers, in whole registers: FBLD's and FBSTP's BCD arithmetic.
            std::optional<std::uint32_t> compute64(std::uint32_t value)
            {
                const Operation& operation = opOf(value);
                // An operand: a constant that fits as a sign-extended immediate, or a register.
                const auto operandOf64 = [&](std::uint32_t operand) -> std::optional<Operand>
                {
                    const Operation& from = opOf(operand);
                    if (from.Code == Opcode::Const && static_cast<std::int64_t>(from.Immediate) == static_cast<std::int32_t>(from.Immediate))
                    {
                        return Imm(static_cast<std::int64_t>(from.Immediate));
                    }
                    const std::optional<std::uint32_t> reg = compute(operand);
                    if (!reg)
                    {
                        return std::nullopt;
                    }
                    return gpOf(*reg, 64);
                };
                constexpr std::pair<Opcode, InstId> BinaryTable[] = {
                    { Opcode::Add, x86::Inst::kIdAdd },
                    { Opcode::Sub, x86::Inst::kIdSub },
                    { Opcode::And, x86::Inst::kIdAnd },
                    { Opcode::Or, x86::Inst::kIdOr },
                    { Opcode::Xor, x86::Inst::kIdXor },
                    { Opcode::ShiftLeft, x86::Inst::kIdShl },
                    { Opcode::ShiftRight, x86::Inst::kIdShr },
                    { Opcode::ShiftRightArithmetic, x86::Inst::kIdSar },
                };
                const auto binary = std::ranges::find(BinaryTable, operation.Code, &std::pair<Opcode, InstId>::first);
                std::uint32_t reg = Nothing;
                if (binary != std::end(BinaryTable))
                {
                    // Shifts by constants only, below the width, as bIL's and the host's agree.
                    const bool shift = operation.Code == Opcode::ShiftLeft || operation.Code == Opcode::ShiftRight || operation.Code == Opcode::ShiftRightArithmetic;
                    if (shift && opOf(operation.Operands[1]).Code != Opcode::Const)
                    {
                        return variableShift(value);
                    }
                    if (shift && opOf(operation.Operands[1]).Immediate >= 64)
                    {
                        return std::nullopt;
                    }
                    const std::optional<std::uint32_t> left = compute(operation.Operands[0]);
                    const std::optional<Operand> right = left ? operandOf64(operation.Operands[1]) : std::nullopt;
                    if (!right)
                    {
                        return std::nullopt;
                    }
                    reg = hinted(value);
                    copy(gpOf(reg, 64), gpOf(*left, 64));
                    inst(binary->second, { gpOf(reg, 64), *right });
                    garble(AllFlags);
                    m_Value[value] = reg;
                    return reg;
                }
                switch (operation.Code)
                {
                case Opcode::Const:
                    reg = hinted(value);
                    inst(x86::Inst::kIdMov, { gpOf(reg, 64), Imm(static_cast<std::int64_t>(operation.Immediate)) });
                    break;
                case Opcode::Load: {
                    AddressForm form;
                    const std::optional<x86::Mem> memory = memoryOf(operation.Operands[0], 8, form);
                    if (!memory)
                    {
                        return std::nullopt;
                    }
                    reg = hinted(value);
                    inst(x86::Inst::kIdMov, { gpOf(reg, 64), *memory });
                    break;
                }
                case Opcode::ZeroExtend:
                case Opcode::SignExtend: {
                    const Operation& source = opOf(operation.Operands[0]);
                    const std::uint32_t from = widthOf(source.DataType);
                    const std::optional<std::uint32_t> inner = from <= 32 ? compute(operation.Operands[0]) : std::nullopt;
                    if (!inner)
                    {
                        return std::nullopt;
                    }
                    reg = hinted(value);
                    if (operation.Code == Opcode::SignExtend)
                    {
                        inst(from == 32 ? x86::Inst::kIdMovsxd : x86::Inst::kIdMovsx, { gpOf(reg, 64), gpOf(*inner, std::max(from, 8u)) });
                    }
                    else if (from == 32)
                    {
                        // A 32-bit move clears the rest.
                        inst(x86::Inst::kIdMov, { gpOf(reg, 32), gpOf(*inner, 32) });
                    }
                    else if (source.DataType == Type::I1)
                    {
                        copy(gpOf(reg, 64), gpOf(*inner, 64));
                    }
                    else
                    {
                        inst(x86::Inst::kIdMovzx, { gpOf(reg, 32), gpOf(*inner, from) });
                    }
                    break;
                }
                case Opcode::Mul: {
                    const std::optional<std::uint32_t> left = compute(operation.Operands[0]);
                    const std::optional<Operand> right = left ? operandOf64(operation.Operands[1]) : std::nullopt;
                    if (!right)
                    {
                        return std::nullopt;
                    }
                    reg = hinted(value);
                    if (right->is_imm())
                    {
                        inst(x86::Inst::kIdImul, { gpOf(reg, 64), gpOf(*left, 64), *right });
                    }
                    else
                    {
                        copy(gpOf(reg, 64), gpOf(*left, 64));
                        inst(x86::Inst::kIdImul, { gpOf(reg, 64), *right });
                    }
                    garble(AllFlags);
                    break;
                }
                case Opcode::DivUnsigned:
                case Opcode::RemUnsigned:
                    return constantDivision(m_Block, operation) ? divideByConstant(value) : std::nullopt;
                case Opcode::ExtractLane:
                    return laneOf(value);
                case Opcode::FloatToInt:
                    return opOf(operation.Operands[0]).DataType == Type::F80 ? integerOfX87(value) : std::nullopt;
                default:
                    return std::nullopt;
                }
                m_Value[value] = reg;
                return reg;
            }

            // An unsigned division by a constant, by DIV of RDX:RAX or EDX:EAX, which gives
            // the quotient and the remainder of every such operation on the same operands.
            std::optional<std::uint32_t> divideByConstant(std::uint32_t value)
            {
                const Operation& operation = opOf(value);
                const std::uint32_t width = widthOf(operation.DataType);
                const std::optional<std::uint32_t> dividend = compute(operation.Operands[0]);
                const std::optional<std::uint32_t> divisor = dividend ? compute(operation.Operands[1]) : std::nullopt;
                if (!divisor)
                {
                    return std::nullopt;
                }
                const std::uint32_t zero = newRegister(RegisterClass::General);
                inst(x86::Inst::kIdMov, { gpOf(zero, 32), Imm(0) });
                copy(x86::rax, gpOf(*dividend, 64));
                copy(x86::rdx, gpOf(zero, 64));
                inst(x86::Inst::kIdDiv, { width == 32 ? x86::edx : x86::rdx, width == 32 ? x86::eax : x86::rax, gpOf(*divisor, width) });
                garble(AllFlags);
                for (std::uint32_t i = 0; i < m_Ops.size(); i++)
                {
                    const Operation& other = m_Ops[i];
                    const bool quotient = other.Code == Opcode::DivUnsigned;
                    if ((!quotient && other.Code != Opcode::RemUnsigned) || other.DataType != operation.DataType || other.Operands[0] != operation.Operands[0] || other.Operands[1] != operation.Operands[1] || m_Value[i] != Nothing)
                    {
                        continue;
                    }
                    const std::uint32_t reg = newRegister(RegisterClass::General, quotient ? 0 : 2);
                    copy(gpOf(reg, 64), quotient ? x86::rax : x86::rdx);
                    m_Value[i] = reg;
                }
                return m_Value[value];
            }

            // A field of a register's bits, by SHR and AND: the x87 status word's TOP.
            std::optional<std::uint32_t> extractField(std::uint32_t value)
            {
                const Operation& operation = opOf(value);
                const std::uint32_t field = operation.Auxiliary;
                const std::uint32_t from = widthOf(opOf(operation.Operands[0]).DataType);
                if (from > 32 || field >= 32 || operation.Immediate + field > from)
                {
                    return std::nullopt;
                }
                const std::optional<std::uint32_t> source = compute(operation.Operands[0]);
                if (!source)
                {
                    return std::nullopt;
                }
                const std::uint32_t reg = hinted(value);
                copy(gpOf(reg, 64), gpOf(*source, 64));
                if (operation.Immediate != 0)
                {
                    inst(x86::Inst::kIdShr, { gpOf(reg, 32), Imm(static_cast<std::int64_t>(operation.Immediate)) });
                }
                inst(x86::Inst::kIdAnd, { gpOf(reg, 32), Imm(static_cast<std::int64_t>((1u << field) - 1)) });
                garble(AllFlags);
                m_Value[value] = reg;
                return reg;
            }

            // Whether part is whole's low width bits.
            bool isLowPartOf(std::uint32_t part, std::uint32_t whole, std::uint32_t width) const
            {
                const Operation& operation = opOf(part);
                if (operation.Operands[0] != whole || widthOf(operation.DataType) != width)
                {
                    return false;
                }
                return operation.Code == Opcode::Truncate || (operation.Code == Opcode::Extract && operation.Immediate == 0);
            }

            // Whether value can be computed later by one LEA, from values already in
            // registers and constants.
            bool deferrable(std::uint32_t value) const
            {
                if (m_Value[value] != Nothing)
                {
                    return true;
                }
                std::uint32_t registers = 0;
                std::uint32_t scaled = 0;
                return opOf(value).DataType == Type::I32 && !m_Covered[value] && (splittable(value) || scaleOf(value)) && fitsLEA(value, registers, scaled);
            }

            bool fitsLEA(std::uint32_t value, std::uint32_t& registers, std::uint32_t& scaled) const
            {
                const Operation& operation = opOf(value);
                if (operation.Code == Opcode::Const)
                {
                    return true;
                }
                if (m_Value[value] != Nothing)
                {
                    return ++registers <= 2;
                }
                if (scaleOf(value) && m_Value[operation.Operands[0]] != Nothing)
                {
                    // The index: one register, and the only one scaled.
                    scaled++;
                    return ++registers <= 2 && scaled <= 1;
                }
                if (operation.DataType != Type::I32 || m_Covered[value] || !splittable(value))
                {
                    return false;
                }
                const std::uint32_t groupAt = m_GroupAt[value];
                if (groupAt != Nothing && m_Groups[groupAt].Kind != Form::None && m_Groups[groupAt].Result == value)
                {
                    return false;
                }
                if (operation.Code == Opcode::Add)
                {
                    return fitsLEA(operation.Operands[0], registers, scaled) && fitsLEA(operation.Operands[1], registers, scaled);
                }
                return fitsLEA(operation.Operands[0], registers, scaled);
            }

            // Where value is an index scaled as an address scales it, a shift left by one to
            // three not computed yet: the shift.
            std::optional<std::uint32_t> scaleOf(std::uint32_t value) const
            {
                const Operation& operation = opOf(value);
                if (operation.Code != Opcode::ShiftLeft || operation.DataType != Type::I32 || m_Value[value] != Nothing || m_Covered[value] || opOf(operation.Operands[1]).Code != Opcode::Const)
                {
                    return std::nullopt;
                }
                const std::uint64_t shift = opOf(operation.Operands[1]).Immediate;
                if (shift < 1 || shift > 3)
                {
                    return std::nullopt;
                }
                return static_cast<std::uint32_t>(shift);
            }

            // Whether value is an address's arithmetic: an Add, or a Sub of a constant.
            bool splittable(std::uint32_t value) const
            {
                const Operation& operation = opOf(value);
                return operation.Code == Opcode::Add || (operation.Code == Opcode::Sub && opOf(operation.Operands[1]).Code == Opcode::Const);
            }

            // The registers an address needs for value, split as address splits it.
            std::uint32_t registersOf(std::uint32_t value) const
            {
                const Operation& operation = opOf(value);
                if (operation.Code == Opcode::Const)
                {
                    return 0;
                }
                if (operation.DataType != Type::I32 || m_Value[value] != Nothing || m_Covered[value] || !splittable(value))
                {
                    return 1;
                }
                return registersOf(operation.Operands[0]) + (operation.Code == Opcode::Add ? registersOf(operation.Operands[1]) : 0);
            }

            // value, which is splittable, as base, index and displacement from its operands,
            // with reserve registers left for what comes after it.
            bool split(std::uint32_t value, AddressForm& form, std::uint32_t reserve = 0)
            {
                const Operation& operation = opOf(value);
                if (operation.Code == Opcode::Add)
                {
                    const std::uint32_t right = std::min(registersOf(operation.Operands[1]), 1u);
                    return address(operation.Operands[0], form, reserve + right) && address(operation.Operands[1], form, reserve);
                }
                form.Displacement -= static_cast<std::uint32_t>(opOf(operation.Operands[1]).Immediate);
                return address(operation.Operands[0], form, reserve);
            }

            // value as base, index and displacement, with reserve registers left for what
            // comes after it: what is not an address's arithmetic is computed into registers.
            bool address(std::uint32_t value, AddressForm& form, std::uint32_t reserve = 0)
            {
                const Operation& operation = opOf(value);
                if (operation.DataType != Type::I32)
                {
                    return false;
                }
                if (operation.Code == Opcode::Const)
                {
                    form.Displacement += static_cast<std::uint32_t>(operation.Immediate);
                    return true;
                }
                // Split where its parts fit the registers the address has left; computed
                // whole otherwise, by its own LEA.
                const std::uint32_t used = (form.Base != Nothing ? 1 : 0) + (form.Index != Nothing ? 1 : 0);
                if (m_Value[value] == Nothing && !m_Covered[value] && splittable(value) && used + registersOf(value) + reserve <= 2)
                {
                    return split(value, form, reserve);
                }
                if (const std::optional<std::uint32_t> shift = scaleOf(value); shift && form.Index == Nothing)
                {
                    const std::optional<std::uint32_t> index = compute(operation.Operands[0]);
                    return index && place(form, *index, *shift);
                }
                const std::optional<std::uint32_t> reg = compute(value);
                if (!reg)
                {
                    return false;
                }
                if (isStackValue(value) && form.Base == Nothing)
                {
                    form.Stack = true;
                }
                return place(form, *reg, 0);
            }

            // As LEA computes it, from 64-bit registers: the low 32 bits are the guest's
            // address, wrapped as the guest's.
            x86::Mem wideAddress(const AddressForm& form) const
            {
                const auto displacement = static_cast<std::int32_t>(form.Displacement);
                if (form.Base != Nothing && form.Index != Nothing)
                {
                    return x86::ptr(gpOf(form.Base, 64), gpOf(form.Index, 64), form.Shift, displacement);
                }
                if (form.Base != Nothing)
                {
                    return x86::ptr(gpOf(form.Base, 64), displacement);
                }
                const auto absolute = static_cast<std::uint64_t>(static_cast<std::int64_t>(displacement));
                if (form.Index != Nothing)
                {
                    return x86::ptr_abs(absolute, gpOf(form.Index, 64), form.Shift);
                }
                return x86::ptr_abs(absolute);
            }

            x86::Mem guestAddress(const AddressForm& form) const
            {
                return wideAddress(form);
            }

            // The guest memory at address, of size bytes.
            std::optional<x86::Mem> memoryOf(std::uint32_t value, std::uint32_t size, AddressForm& form)
            {
                if (!address(value, form))
                {
                    return std::nullopt;
                }
                return memoryAt(form, size);
            }

            // The guest memory at form, whose registers are computed, of size bytes.
            x86::Mem memoryAt(AddressForm& form, std::uint32_t size)
            {
                form.Stack = form.Stack && form.Index == Nothing;
                const auto displacement = static_cast<std::int32_t>(form.Displacement);
                // The stack's addresses never wrap around 4 GB.
                if (form.Stack)
                {
                    if (m_Based)
                    {
                        return x86::ptr(x86::r12, gpOf(form.Base, 64), 0, displacement, size);
                    }
                    return x86::ptr(gpOf(form.Base, 64), displacement, size);
                }
                const bool registers = form.Base != Nothing || form.Index != Nothing;
                if (!m_Based)
                {
                    if (form.Base != Nothing && form.Index != Nothing)
                    {
                        return x86::ptr(gpOf(form.Base, 32), gpOf(form.Index, 32), form.Shift, displacement, size);
                    }
                    if (form.Base != Nothing)
                    {
                        return x86::ptr(gpOf(form.Base, 32), displacement, size);
                    }
                    if (form.Index != Nothing)
                    {
                        return x86::ptr_abs(form.Displacement, gpOf(form.Index, 32), form.Shift, size);
                    }
                    if (displacement >= 0)
                    {
                        return x86::ptr_abs(form.Displacement, size);
                    }
                }
                else
                {
                    const bool shortDisplacement = displacement > -0x10000 && displacement < 0x10000;
                    if (form.Base != Nothing && form.Index == Nothing && shortDisplacement)
                    {
                        return x86::ptr(x86::r12, gpOf(form.Base, 64), 0, displacement, size);
                    }
                    if (!registers && displacement >= 0)
                    {
                        return x86::ptr(x86::r12, displacement, size);
                    }
                }
                // The address computed into a register of its own.
                const std::uint32_t reg = newRegister(RegisterClass::General);
                inst(x86::Inst::kIdLea, { gpOf(reg, 32), wideAddress(form) });
                form = { .Base = reg, .Index = Nothing, .Shift = 0, .Displacement = 0, .Stack = false };
                if (m_Based)
                {
                    return x86::ptr(x86::r12, gpOf(reg, 64), 0, 0, size);
                }
                return x86::ptr(gpOf(reg, 32), 0, size);
            }

            const bil::Block& m_Block;
            const std::vector<Operation>& m_Ops;
            std::span<const BlockInstruction> m_Instructions;
            bool m_Based;
            bool m_BMI2;
            bool m_SSE3;
            MachineBlock& m_Code;

            std::uint32_t m_At = 0;
            Address m_Source = 0;
            std::uint32_t m_Instruction = 0;
            std::uint32_t m_Failed = 0;

            // Kept from block to block, so that selection stops allocating once they have
            // grown.
            static thread_local inline std::vector<std::uint32_t> s_Value;
            static thread_local inline std::vector<bool> s_Covered;
            static thread_local inline std::vector<bool> s_Needed;
            static thread_local inline std::vector<bool> s_Foldable;
            static thread_local inline std::vector<std::uint32_t> s_FinalSlot;
            static thread_local inline std::vector<std::uint32_t> s_FirstSlot;
            static thread_local inline std::vector<Group> s_Groups;
            static thread_local inline std::vector<PendingMarks> s_PendingMarks;
            static thread_local inline std::vector<std::uint32_t> s_GroupAt;
            static thread_local inline std::vector<std::uint32_t> s_InsertedInto;
            static thread_local inline std::vector<bool> s_HintOwn;
            static thread_local inline std::vector<std::uint32_t> s_Users;
            static thread_local inline std::vector<std::uint32_t> s_User;
            static thread_local inline std::vector<std::uint32_t> s_StoredInto;
            static thread_local inline std::vector<bool> s_StoreDone;

            std::vector<std::uint32_t>& m_Value = s_Value;
            std::vector<bool>& m_Covered = s_Covered;
            std::vector<bool>& m_Needed = s_Needed;
            std::vector<bool>& m_Foldable = s_Foldable;
            std::vector<std::uint32_t>& m_FinalSlot = s_FinalSlot;
            std::vector<std::uint32_t>& m_FirstSlot = s_FirstSlot;
            std::vector<Group>& m_Groups = s_Groups;
            std::vector<PendingMarks>& m_PendingMarks = s_PendingMarks;
            std::vector<std::uint32_t>& m_GroupAt = s_GroupAt;
            // The Insert that puts each value into a register's low byte or word, if any.
            std::vector<std::uint32_t>& m_InsertedInto = s_InsertedInto;
            // Whether each register's hint is its own, not one passed back from a copy.
            std::vector<bool>& m_HintOwn = s_HintOwn;
            // How many operations use each value, flag operations RFLAGS holds aside, and the last of them.
            std::vector<std::uint32_t>& m_Users = s_Users;
            std::vector<std::uint32_t>& m_User = s_User;
            // The store that puts each operation's result back where its operand came from,
            // which the operation does on memory.
            std::vector<std::uint32_t>& m_StoredInto = s_StoredInto;
            // The stores their operation did on memory.
            std::vector<bool>& m_StoreDone = s_StoreDone;
            static thread_local inline std::vector<std::uint32_t> s_Spill;
            // The FloatSpill cell each f80 value is kept in, once computed, if any.
            std::vector<std::uint32_t>& m_Spill = s_Spill;
            static thread_local inline std::vector<std::uint32_t> s_LastUse;
            // See lastUse.
            std::vector<std::uint32_t>& m_LastUse = s_LastUse;
            static thread_local inline std::vector<std::uint32_t> s_Reach;
            // The last operation whose code may push each value onto the host's x87.
            std::vector<std::uint32_t>& m_Reach = s_Reach;
            // The values pushed above the host's TOP by the code being selected.
            std::uint32_t m_X87Above = 0;
            // The host's x87 registers by position, and its TOP's position; the guest's TOP's.
            std::array<X87Slot, RegisterCount> m_X87{};
            std::int32_t m_X87Top = 0;
            std::int32_t m_GuestTop = 0;
            // The epoch: its first operation and the operation after its last, whether its TOP began as
            // zero, whether the next begins at its end by rebaseX87, and whether the next
            // begins at the next instruction.
            std::uint32_t m_EpochBegin = 0;
            std::uint32_t m_EpochEnd = 0;
            bool m_EpochAbsolute = false;
            bool m_EpochRebase = false;
            bool m_EpochPending = false;
            // Whether the epoch reads the tags it began with as a number, and the cells
            // FNSTENV stored them in where it began.
            bool m_TagsWanted = false;
            std::uint32_t m_TagsCell = Nothing;
            // The tags where it ends; the positions whose values where it began the guest
            // has where it ends.
            TagForm m_FinalTags{};
            std::uint8_t m_EntryFinal = 0;
            // By position: the value the guest has there where the epoch ends, of the writes
            // selected so far; the first read of what it began with, as found, and as
            // beginEpoch found it; the last operation that may push what it began with.
            std::array<std::uint32_t, RegisterCount> m_Target{};
            std::array<std::uint32_t, RegisterCount> m_EntryValue{};
            std::array<std::uint32_t, RegisterCount> m_FirstEntryRead{};
            std::array<std::uint32_t, RegisterCount> m_EntryReach{};
            static thread_local inline std::vector<std::uint32_t> s_X87Alias;
            static thread_local inline std::vector<bool> s_X87Placed;
            static thread_local inline std::vector<std::uint32_t> s_InstructionOf;
            // The value each read of an x87 register is: what an earlier write or read of its
            // position had, or Nothing for itself.
            std::vector<std::uint32_t>& m_X87Alias = s_X87Alias;
            // Whether each write of an x87 register is put there: the epoch reads it, or ends
            // with it.
            std::vector<bool>& m_X87Placed = s_X87Placed;
            std::vector<std::uint32_t>& m_InstructionOf = s_InstructionOf;
            // The MXCSR value the host's is switched to, around the operation computeVector selects.
            std::uint32_t m_SwitchedMXCSR = Nothing;
            std::uint32_t m_SpillCount = 0;
            std::uint32_t m_TemporaryCount = 0;
            // The FloatSpill cell RFLAGS is kept in across an x87 instruction's bookkeeping,
            // whether it is, and what it held.
            std::uint32_t m_FlagCell = Nothing;
            bool m_FlagsSaved = false;
            // Whether the instruction writes the guest's flags; whether RFLAGS is to be kept
            // from the next host instruction that writes it, for what is read from operation
            // m_GuardFrom on: see inst.
            bool m_SetsFlags = false;
            bool m_GuardFlags = false;
            std::uint32_t m_GuardFrom = 0;
            std::array<Held, FlagCount> m_SavedHeld{};

            std::array<std::uint32_t, RegisterCount> m_Entry{};
            std::array<std::uint32_t, RegisterCount> m_Slot{};
            // The XMM registers' values: AtEntry, its register taken from its home where it
            // has one, or what the block set.
            std::array<std::uint32_t, VectorCount> m_VectorEntry{};
            std::array<std::uint32_t, VectorCount> m_VectorSlot{};
            std::array<Held, FlagCount> m_Held{};
            std::array<std::uint32_t, FlagCount> m_FlagSlot{};
            // DF's value, which RFLAGS holds once it is set, or AtEntry.
            std::uint32_t m_Direction = AtEntry;
        };
    }

    bool selectable(const bil::Block& block, std::uint32_t first, std::uint32_t end) noexcept
    {
        const bool divides = divisionIn(block, first, end).has_value();
        for (std::uint32_t i = first; i < end; i++)
        {
            const Operation& operation = block.Operations[i];
            if (std::ranges::find(SelectableTable, operation.Code) == std::end(SelectableTable))
            {
                return false;
            }
            const bool dividing = operation.Code == Opcode::DivUnsigned || operation.Code == Opcode::DivSigned || operation.Code == Opcode::RemUnsigned || operation.Code == Opcode::RemSigned || operation.Code == Opcode::FaultIf;
            if (dividing && !divides && !constantDivision(block, operation))
            {
                return false;
            }
            const auto slot = static_cast<std::uint32_t>(operation.Immediate);
            // DF set to a constant, and read after, where the passes forward it.
            // DF, RFLAGS'.
            const bool direction = slot == slots::DF;
            // MXCSR and the x87's control word are the host's, which its instructions round in.
            const bool rounding = isControlSlot(slot);
            // The FS base, read from the context, and the service a stop requests, written there.
            const bool thread = (operation.Code == Opcode::GetState && slot == slots::KPCR) || (operation.Code == Opcode::SetState && slot == slots::Service);
            if ((operation.Code == Opcode::GetState || operation.Code == Opcode::SetState) && !isRegisterSlot(slot) && !isVectorSlot(slot) && !flagOfSlot(slot) && !direction && !rounding && !isContextSlot(slot) && !thread)
            {
                return false;
            }
            if ((operation.Code == Opcode::GetStateAt || operation.Code == Opcode::SetStateAt) && operation.Immediate != slots::FPR)
            {
                return false;
            }
            // f80s, on the host's x87, and doubles only loaded into them or stored from them.
            if (operation.DataType == Type::F80 && std::ranges::find(X87TypeTable, operation.Code) == std::end(X87TypeTable))
            {
                return false;
            }
            if (operation.DataType == Type::F64 && operation.Code != Opcode::Load && operation.Code != Opcode::FConvert && operation.Code != Opcode::Store)
            {
                return false;
            }
            // Conversions and comparisons of singles, as SSE's, and of f80s, as the x87's.
            const Type operand = bil::info(operation.Code).OperandCount != 0 ? block.Operations[operation.Operands[0]].DataType : Type::I32;
            const bool fromFloat = operation.Code == Opcode::FloatToInt || operation.Code == Opcode::FCmpEqual || operation.Code == Opcode::FCmpLess || operation.Code == Opcode::FCmpUnordered;
            const bool toFloat = operation.Code == Opcode::FRound || operation.Code == Opcode::IntToFloat;
            const bool fromX87 = operand == Type::F80;
            if ((fromFloat && operand != Type::F32 && !fromX87) || (toFloat && operation.DataType != Type::F32 && operation.DataType != Type::F80))
            {
                return false;
            }
            // Between f80 and singles or doubles.
            if (operation.Code == Opcode::FConvert && (operation.DataType == Type::F80) == (operand == Type::F80))
            {
                return false;
            }
        }
        return true;
    }

    std::optional<std::uint32_t> selectBlock(const bil::Block& block, std::span<const BlockInstruction> instructions, bool based, const HostFeatures& features, MachineBlock& code)
    {
        BlockSelector selector(block, instructions, based, features, code);
        return selector.select();
    }
}

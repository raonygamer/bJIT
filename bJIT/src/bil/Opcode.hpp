#pragma once

#include "bil/Type.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <string_view>

namespace bjit::bil
{
    // bIL's operations. Each one's bIL name, operands and types are in its OpcodeInfo; the
    // comments here give what it computes.
    enum class Opcode : std::uint8_t
    {
        // The Immediate, of the operation's type.
        Const,
        // Slot Immediate's value.
        GetState,
        // Slot Immediate becomes operand 0.
        SetState,
        // The slot at operand 0, an i32 taken modulo the array's length, of the slot array
        // whose first slot is Immediate.
        GetStateAt,
        // As GetStateAt, the slot at operand 0 becomes operand 1.
        SetStateAt,
        // Of the slot array whose first slot is Immediate, a stack: the entry Auxiliary
        // entries from its top, modulo its length.
        GetStateFromTop,
        // That entry becomes operand 0, and holds a value from here.
        SetStateFromTop,
        // The stack's top moves one entry down, modulo its length; that entry becomes
        // operand 0, and holds a value from here.
        PushState,
        // The Auxiliary entries from the top hold no value from here, and keep the ones
        // they had; the top moves up past them.
        //
        // Of a stack with a cached top (SlotArray::Cached): entry 0 is Cached. A push
        // stores Cached into the array's slot at the top first; a pop loads Cached from
        // the array's slot at the new top, and stores nothing: the top entry popped keeps
        // what the array's slot held, not Cached's value.
        PopState,
        // Exactly the Auxiliary entries from the top hold a value from here, and the
        // others none; every entry keeps what it had, and the top stays. The stack's
        // depth: what FNINIT and EMMS leave, and what a guest's convention has at a call.
        HoldState,
        // Auxiliary bits of operand 0 from bit Immediate, zero-extended to the operation's type.
        Extract,
        // Operand 0 with Auxiliary bits from bit Immediate replaced by operand 1's low bits.
        Insert,
        Add,
        Sub,
        // The low half of the product.
        Mul,
        // The high half of the product, of unsigned and of signed operands.
        MulHighUnsigned,
        MulHighSigned,
        // Division and remainder, rounding toward zero. A zero divisor, and for the signed
        // ones the most negative value divided by -1, fault as an i386's divide error.
        DivUnsigned,
        DivSigned,
        RemUnsigned,
        RemSigned,
        And,
        Or,
        Xor,
        // Shifts and rotates by operand 1 modulo the type's width.
        ShiftLeft,
        ShiftRight,
        ShiftRightArithmetic,
        RotateLeft,
        RotateRight,
        Neg,
        Not,
        PopCount,
        // The width of the type when the operand is zero.
        LeadingZeros,
        TrailingZeros,
        ByteSwap,
        // To the operation's type, from operand 0's.
        ZeroExtend,
        SignExtend,
        Truncate,
        // i1 comparisons of two operands of one type.
        Equal,
        NotEqual,
        LessUnsigned,
        LessEqualUnsigned,
        LessSigned,
        LessEqualSigned,
        // Operand 1 where the i1 operand 0 is set, operand 2 otherwise.
        Select,
        // Whether operand 0 + operand 1 + the i1 operand 2 carries out of the type, and
        // whether it overflows as signed values.
        AddCarry,
        AddOverflow,
        // Whether operand 0 - operand 1 - the i1 operand 2 borrows, and whether it
        // overflows as signed values.
        SubBorrow,
        SubOverflow,
        // The flags an operation leaves, as its kind defines them (bil/Flags.hpp): over its
        // data operands, of the integer type Auxiliary gives with the kind, and the flags
        // before it last where the kind takes them.
        FlagsOf,
        // Whether the i386 condition Immediate, as Jcc encodes it, holds of the flags.
        Condition,
        // The flag at bit Immediate of the flags, as EFLAGS numbers it.
        FlagBit,
        // The flags of the status bits of the i32 operand, at their EFLAGS bits.
        FlagsFrom,
        // The i32 of the flags' bits at their EFLAGS bits, the others clear.
        FlagsBits,
        // The value at the i32 guest address operand 0. Auxiliary is its Ordering.
        Load,
        // Operand 1 is stored at the guest address operand 0. Auxiliary is its Ordering.
        Store,
        // Applies AtomicOperation Immediate with operand 1 to the value at operand 0, as one
        // indivisible access, ordered as an i386's locked instruction. Its value is the one
        // memory held before.
        AtomicRMW,
        // Stores operand 2 at operand 0 if the value there is operand 1, indivisibly; its
        // value is the one memory held.
        CmpXchg,
        // Copies elements of the type from the guest address operand 1 to operand 0, as
        // many as the i64 operand 2 counts: upward from both where it is positive, element
        // by element at addresses that wrap at 4 GB, and downward where it is negative.
        // Each element is read after the elements before it were written, which shows
        // where the two overlap. Auxiliary is its Ordering, which orders the accesses
        // around it but not among themselves.
        CopyMemory,
        // Stores operand 1 at the guest address operand 0 and the elements after it, as
        // many as the i64 operand 2 counts, upward or downward as CopyMemory's count.
        // Auxiliary is its Ordering.
        FillMemory,
        // Floats held as their bits: f32 and f64 as IEEE's binary32 and binary64, f80 as the
        // x87's extended format. Where a result is rounded, an operand after the floats is
        // the environment it rounds in: for an f80, as operand or result, the x87's control
        // word, an i16, whose PC sets the significand's width, its exponent's range kept,
        // and whose RC the rounding; otherwise MXCSR, an i32, whose RC sets the rounding,
        // DAZ reads denormal operands as zero and FTZ gives zero for a result that
        // underflows. Results are rounded once.
        FAdd,
        FSub,
        FMul,
        FDiv,
        // Operand 0 where it is less (greater) than operand 1, operand 1 otherwise: operand
        // 1 where either is NaN, or both are zero.
        FMin,
        FMax,
        // Operand 0 scaled by 2 to the power of operand 1 truncated toward zero.
        FScale,
        // The remainder of operand 0 by operand 1, its quotient truncated toward zero, and
        // rounded to nearest.
        FRem,
        FRemNearest,
        // atan(operand 0 / operand 1), in the quadrant of their signs.
        FAtan2,
        FSqrt,
        FNeg,
        FAbs,
        // 1 / x and 1 / sqrt(x): of f32, the estimates SSE gives (bil/Estimate.hpp);
        // of other types, exact.
        FRecip,
        FRSqrt,
        FSin,
        FCos,
        FTan,
        FLog2,
        // 2 to the power of the operand.
        FExp2,
        // Operand 0 rounded to an integer, by the i32 operand 1: 0 to nearest, ties to even,
        // 1 down, 2 up, 3 toward zero.
        FRound,
        // The f64 operand 0 at the precision the i16 operand 1, an x87 control word, sets by
        // its PC, bits 8 and 9. Where they are 00, its significand rounded to nearest even at
        // 24 bits, its exponent keeping binary64's range: as an i64, plus 2^28 - 1 and its
        // bit 29, then bits 0 to 28 cleared. Otherwise operand 0 itself.
        FRoundPrecision,
        // i1 comparisons of two floats of one type; any comparison with NaN is unordered.
        FCmpEqual,
        FCmpLess,
        FCmpLessEqual,
        FCmpUnordered,
        // The float operand truncated toward zero to the signed integer type of the result;
        // NaN and values out of its range give its most negative value.
        FloatToInt,
        // The signed integer operand 0 as the float type of the result, rounded by the i32
        // operand 1, as FRound.
        IntToFloat,
        // Between two float types, rounded in operand 1's environment.
        FConvert,
        // The operand's bits as the result's type, of the same width.
        Bitcast,
        // The guest's 80-bit format in memory, of no f80 value (docs/x87.md): the f64 of
        // the f80 whose significand is the i64 operand 0 and whose sign and exponent are the
        // i16 operand 1, rounded as the i16 x87 control word operand 2's RC says; and the
        // significand and the sign and exponent of the f64 operand as an f80, exact.
        FromExtended,
        ToExtendedLow,
        ToExtendedHigh,
        // v128 operations, their lanes as Auxiliary's LaneFormat says.
        VAdd,
        VSub,
        // The low half of each lane's product.
        VMul,
        // As FAdd, FSub, FMul and FDiv of f32s, a lane at a time: each lane rounded in the
        // i32 operand 2's environment.
        VFAdd,
        VFSub,
        VFMul,
        VFDiv,
        // Signed, or as FMin and FMax for floats.
        VMin,
        VMax,
        VMinUnsigned,
        VMaxUnsigned,
        // Saturating: signed, and unsigned.
        VAddSaturate,
        VAddSaturateUnsigned,
        VSubSaturate,
        VSubSaturateUnsigned,
        // The high half of each lane's product: signed, and unsigned.
        VMulHigh,
        VMulHighUnsigned,
        // (a + b + 1) / 2, unsigned.
        VAverageUnsigned,
        // Each pair of adjacent i16 lanes multiplied and summed into an i32 lane.
        VMulAddPairs,
        // For each 64-bit half, the sum of the absolute differences of its unsigned bytes,
        // in its low 16 bits.
        VSumAbsoluteDifferences,
        VAnd,
        VOr,
        VXor,
        // Not operand 0, and operand 1.
        VAndNot,
        // All ones where the lanes are equal, or operand 0's greater, signed.
        VCmpEqual,
        VCmpGreater,
        // All ones where FloatPredicate Immediate holds of the float lanes.
        VFCmp,
        // Lanes narrowed to half their width, operand 0's then operand 1's, saturated as
        // signed, or from signed to unsigned.
        VPackSigned,
        VPackUnsigned,
        // The low (high) halves of the operands' lanes, interleaved: operand 0's first.
        VUnpackLow,
        VUnpackHigh,
        // Each result lane i from lane (Immediate >> 4 * i) & 15 of operand 0 then 1's
        // lanes; up to eight lanes.
        VShuffle,
        // As FSqrt of f32s, a lane at a time, in the i32 operand 1's environment.
        VFSqrt,
        // As FRecip and FRSqrt, a lane at a time.
        VRecip,
        VRSqrt,
        // i32 lanes as f32, and f32 lanes as i32, rounded by the i32 operand 1, as FRound;
        // NaN and values out of range the most negative i32.
        VIntToFloat,
        VFloatToInt,
        // Each lane shifted by the i64 operand 1; counts of the lane's width or more leave
        // zero, or for the arithmetic shift, the sign.
        VShiftLeft,
        VShiftRight,
        VShiftRightArithmetic,
        // Lane Immediate, as a scalar of the lane's type; and operand 0 with it replaced.
        ExtractLane,
        InsertLane,
        // The lanes' sign bits, lane i at bit i of an i32.
        SignMask,
        // A value of its type that no definition gives: of flags, every flag unspecified.
        // Stored to a slot, the slot may hold anything from there, as where the code the
        // block goes on at writes it before it reads it.
        Unspecified,
        // Guest state is at its homes here, and may be read or changed there, as a hook or a
        // watch does.
        Barrier,
        // Stops with FaultKind Immediate, at this operation's source instruction, when the i1
        // operand 0 is set.
        FaultIf,
        // Leaves the block for Immediate, as Jump does, when the i1 operand 0 is set; guest
        // state is at its homes there.
        ExitIf,
        // Orders every earlier access before every later one, as MFENCE does.
        Fence,
        // The operations below end a block, and only they do.
        // Goes on at Immediate, through a jump that may be linked.
        Jump,
        // Goes on at Immediate when the i1 operand 0 is set, at Auxiliary otherwise.
        Branch,
        // Goes on at Immediate through the dispatcher, without a link.
        Exit,
        // Goes on at the i32 operand 0.
        Indirect,
        // Calls Immediate, whose return goes on at Auxiliary. The return address is already
        // pushed, as guest state.
        Call,
        CallIndirect,
        // Returns to the i32 operand 0.
        Return,
        // Stops the thread with StopReason Immediate, at this operation's source instruction.
        Stop,
        Count
    };

    constexpr std::size_t OpcodeCount = static_cast<std::size_t>(Opcode::Count);

    // How a memory access is ordered against other threads' accesses.
    enum class Ordering : std::uint8_t
    {
        // The stack and frames, which other threads do not share: never ordered.
        Local,
        // Anything else: ordered as an i386 orders it, loads with loads and stores with
        // stores.
        Shared,
        // Reserved for device-like memory, should guests' ever need it.
        Device
    };

    // A load's or a store's Auxiliary: its Ordering in the low byte, and above it facts its
    // lifter knows of the address, which execution policies may rely on, as they state,
    // and semantics never do.
    inline constexpr std::uint32_t OrderingMask = 0xFF;
    // The address is the guest's stack pointer's, plus a displacement.
    inline constexpr std::uint32_t ThroughStackPointer = 1u << 8;
    inline constexpr std::uint32_t MemoryFactMask = ThroughStackPointer;

    constexpr Ordering orderingOf(std::uint32_t auxiliary) noexcept
    {
        return static_cast<Ordering>(auxiliary & OrderingMask);
    }

    // How a v128's 128 bits divide into lanes.
    enum class LaneFormat : std::uint8_t
    {
        I8x16,
        I16x8,
        I32x4,
        I64x2,
        F32x4,
        Count
    };

    constexpr std::size_t LaneFormatCount = static_cast<std::size_t>(LaneFormat::Count);

    constexpr std::string_view laneFormatName(LaneFormat lanes) noexcept
    {
        constexpr std::string_view NameTable[] = { "i8x16", "i16x8", "i32x4", "i64x2", "f32x4" };
        return NameTable[static_cast<std::size_t>(lanes)];
    }

    // The type of one lane.
    constexpr Type laneType(LaneFormat lanes) noexcept
    {
        constexpr Type TypeTable[] = { Type::I8, Type::I16, Type::I32, Type::I64, Type::F32 };
        return TypeTable[static_cast<std::size_t>(lanes)];
    }

    constexpr std::uint32_t laneCount(LaneFormat lanes) noexcept
    {
        return 128 / bitWidth(laneType(lanes));
    }

    // What VFCmp tests.
    enum class FloatPredicate : std::uint8_t
    {
        Equal,
        Less,
        LessEqual,
        Unordered,
        NotEqual,
        NotLess,
        NotLessEqual,
        Ordered,
        Count
    };

    enum class AtomicOperation : std::uint8_t
    {
        Add,
        And,
        Or,
        Xor,
        Exchange,
        Count
    };

    // What an opcode's operands and result are, which the verifier checks and the printer
    // follows.
    enum class Shape : std::uint8_t
    {
        Constant,
        GetState,
        SetState,
        GetStateAt,
        SetStateAt,
        GetStateFromTop,
        SetStateFromTop,
        PushState,
        PopState,
        HoldState,
        Extract,
        Insert,
        // Operands and result of one type.
        Unary,
        Binary,
        // Operand 0 is converted to the result's type.
        Extend,
        Truncate,
        // Two operands of one type, an i1 result.
        Compare,
        // Two operands of one type and an i1, an i1 result.
        Flag,
        // A kind's data operands and, where it takes them, flags; a flags result.
        FlagsOf,
        // Flags, an i1 result.
        Condition,
        // An i32, a flags result.
        FlagsFrom,
        // Flags, an i32 result.
        FlagsBits,
        Select,
        Load,
        Store,
        AtomicRMW,
        CmpXchg,
        // Two addresses or an address and a value, and an i64 count; no result.
        CopyMemory,
        FillMemory,
        // No operands; no result but unspecified's.
        Plain,
        // An i1 operand, no result.
        Conditional,
        // An i32 operand, no result.
        Target,
        // Floats of one type.
        FloatUnary,
        FloatBinary,
        // Floats of one type and their rounding environment.
        RoundedUnary,
        RoundedBinary,
        // A float and an i32 rounding mode.
        FloatRound,
        // A float and an i16 x87 control word.
        FloatPrecision,
        // Two floats of one type, an i1 result.
        FloatCompare,
        FloatToInt,
        IntToFloat,
        FloatConvert,
        Bitcast,
        // An f80's i64 significand, its i16 sign and exponent, and an i16 control word.
        FromExtended,
        // An f64.
        ToExtended,
        // v128s, lanes in Auxiliary.
        VectorUnary,
        VectorBinary,
        // v128s of f32 lanes and their rounding environment.
        RoundedVectorUnary,
        RoundedVectorBinary,
        // A v128 and an i32 rounding mode.
        VectorRound,
        // A v128 and an i64 count.
        VectorShift,
        ExtractLane,
        InsertLane,
        SignMask
    };

    // The type of the environment a float operation rounds in, of the operand and result types:
    // the x87's control word where either is f80, MXCSR otherwise.
    constexpr Type environmentType(Type operand, Type result) noexcept
    {
        return operand == Type::F80 || result == Type::F80 ? Type::I16 : Type::I32;
    }

    struct OpcodeInfo
    {
        Opcode Code;
        // bIL's name for it.
        std::string_view Name;
        bil::Shape Shape;
        std::uint8_t OperandCount;
        bool HasResult;
        // Whether it ends a block.
        bool Terminator;
        // The types it computes in.
        TypeMask Types;
    };

    // In Opcode's order, which the static_assert below keeps.
    inline constexpr std::array<OpcodeInfo, OpcodeCount> OpcodeTable = { {
        { Opcode::Const, "const", Shape::Constant, 0, true, false, AllTypeMask },
        { Opcode::GetState, "getstate", Shape::GetState, 0, true, false, AllTypeMask },
        { Opcode::SetState, "setstate", Shape::SetState, 1, false, false, AllTypeMask },
        { Opcode::GetStateAt, "getstateat", Shape::GetStateAt, 1, true, false, AllTypeMask & ~maskOf(Type::I1) },
        { Opcode::SetStateAt, "setstateat", Shape::SetStateAt, 2, false, false, AllTypeMask & ~maskOf(Type::I1) },
        { Opcode::GetStateFromTop, "getstatefromtop", Shape::GetStateFromTop, 0, true, false, AllTypeMask & ~maskOf(Type::I1) },
        { Opcode::SetStateFromTop, "setstatefromtop", Shape::SetStateFromTop, 1, false, false, AllTypeMask & ~maskOf(Type::I1) },
        { Opcode::PushState, "pushstate", Shape::PushState, 1, false, false, AllTypeMask & ~maskOf(Type::I1) },
        { Opcode::PopState, "popstate", Shape::PopState, 0, false, false, 0 },
        { Opcode::HoldState, "holdstate", Shape::HoldState, 0, false, false, 0 },
        { Opcode::Extract, "extract", Shape::Extract, 1, true, false, BitTypeMask },
        { Opcode::Insert, "insert", Shape::Insert, 2, true, false, IntegerTypeMask },
        { Opcode::Add, "add", Shape::Binary, 2, true, false, IntegerTypeMask },
        { Opcode::Sub, "sub", Shape::Binary, 2, true, false, IntegerTypeMask },
        { Opcode::Mul, "mul", Shape::Binary, 2, true, false, IntegerTypeMask },
        { Opcode::MulHighUnsigned, "mulhu", Shape::Binary, 2, true, false, IntegerTypeMask },
        { Opcode::MulHighSigned, "mulhs", Shape::Binary, 2, true, false, IntegerTypeMask },
        { Opcode::DivUnsigned, "divu", Shape::Binary, 2, true, false, IntegerTypeMask },
        { Opcode::DivSigned, "divs", Shape::Binary, 2, true, false, IntegerTypeMask },
        { Opcode::RemUnsigned, "remu", Shape::Binary, 2, true, false, IntegerTypeMask },
        { Opcode::RemSigned, "rems", Shape::Binary, 2, true, false, IntegerTypeMask },
        { Opcode::And, "and", Shape::Binary, 2, true, false, BitTypeMask },
        { Opcode::Or, "or", Shape::Binary, 2, true, false, BitTypeMask },
        { Opcode::Xor, "xor", Shape::Binary, 2, true, false, BitTypeMask },
        { Opcode::ShiftLeft, "shl", Shape::Binary, 2, true, false, IntegerTypeMask },
        { Opcode::ShiftRight, "shr", Shape::Binary, 2, true, false, IntegerTypeMask },
        { Opcode::ShiftRightArithmetic, "sar", Shape::Binary, 2, true, false, IntegerTypeMask },
        { Opcode::RotateLeft, "rotl", Shape::Binary, 2, true, false, IntegerTypeMask },
        { Opcode::RotateRight, "rotr", Shape::Binary, 2, true, false, IntegerTypeMask },
        { Opcode::Neg, "neg", Shape::Unary, 1, true, false, IntegerTypeMask },
        { Opcode::Not, "not", Shape::Unary, 1, true, false, BitTypeMask },
        { Opcode::PopCount, "popcount", Shape::Unary, 1, true, false, IntegerTypeMask },
        { Opcode::LeadingZeros, "clz", Shape::Unary, 1, true, false, IntegerTypeMask },
        { Opcode::TrailingZeros, "ctz", Shape::Unary, 1, true, false, IntegerTypeMask },
        { Opcode::ByteSwap, "bswap", Shape::Unary, 1, true, false, IntegerTypeMask & ~maskOf(Type::I8) },
        { Opcode::ZeroExtend, "zext", Shape::Extend, 1, true, false, IntegerTypeMask },
        { Opcode::SignExtend, "sext", Shape::Extend, 1, true, false, IntegerTypeMask },
        { Opcode::Truncate, "trunc", Shape::Truncate, 1, true, false, BitTypeMask },
        { Opcode::Equal, "eq", Shape::Compare, 2, true, false, BitTypeMask },
        { Opcode::NotEqual, "ne", Shape::Compare, 2, true, false, BitTypeMask },
        { Opcode::LessUnsigned, "ltu", Shape::Compare, 2, true, false, IntegerTypeMask },
        { Opcode::LessEqualUnsigned, "leu", Shape::Compare, 2, true, false, IntegerTypeMask },
        { Opcode::LessSigned, "lts", Shape::Compare, 2, true, false, IntegerTypeMask },
        { Opcode::LessEqualSigned, "les", Shape::Compare, 2, true, false, IntegerTypeMask },
        { Opcode::Select, "select", Shape::Select, 3, true, false, AllTypeMask },
        { Opcode::AddCarry, "addcarry", Shape::Flag, 3, true, false, IntegerTypeMask },
        { Opcode::AddOverflow, "addoverflow", Shape::Flag, 3, true, false, IntegerTypeMask },
        { Opcode::SubBorrow, "subborrow", Shape::Flag, 3, true, false, IntegerTypeMask },
        { Opcode::SubOverflow, "suboverflow", Shape::Flag, 3, true, false, IntegerTypeMask },
        { Opcode::FlagsOf, "flagsof", Shape::FlagsOf, 0, true, false, maskOf(Type::Flags) },
        { Opcode::Condition, "cond", Shape::Condition, 1, true, false, maskOf(Type::I1) },
        { Opcode::FlagBit, "flagbit", Shape::Condition, 1, true, false, maskOf(Type::I1) },
        { Opcode::FlagsFrom, "flagsfrom", Shape::FlagsFrom, 1, true, false, maskOf(Type::Flags) },
        { Opcode::FlagsBits, "flagsbits", Shape::FlagsBits, 1, true, false, maskOf(Type::I32) },
        { Opcode::Load, "load", Shape::Load, 1, true, false, MemoryTypeMask },
        { Opcode::Store, "store", Shape::Store, 2, false, false, MemoryTypeMask },
        { Opcode::AtomicRMW, "atomicrmw", Shape::AtomicRMW, 2, true, false, IntegerTypeMask },
        { Opcode::CmpXchg, "cmpxchg", Shape::CmpXchg, 3, true, false, IntegerTypeMask },
        { Opcode::CopyMemory, "copymemory", Shape::CopyMemory, 3, false, false, IntegerTypeMask },
        { Opcode::FillMemory, "fillmemory", Shape::FillMemory, 3, false, false, IntegerTypeMask },
        { Opcode::FAdd, "fadd", Shape::RoundedBinary, 3, true, false, FloatTypeMask },
        { Opcode::FSub, "fsub", Shape::RoundedBinary, 3, true, false, FloatTypeMask },
        { Opcode::FMul, "fmul", Shape::RoundedBinary, 3, true, false, FloatTypeMask },
        { Opcode::FDiv, "fdiv", Shape::RoundedBinary, 3, true, false, FloatTypeMask },
        { Opcode::FMin, "fmin", Shape::FloatBinary, 2, true, false, FloatTypeMask },
        { Opcode::FMax, "fmax", Shape::FloatBinary, 2, true, false, FloatTypeMask },
        { Opcode::FScale, "fscale", Shape::FloatBinary, 2, true, false, FloatTypeMask },
        { Opcode::FRem, "frem", Shape::FloatBinary, 2, true, false, FloatTypeMask },
        { Opcode::FRemNearest, "fremnearest", Shape::FloatBinary, 2, true, false, FloatTypeMask },
        { Opcode::FAtan2, "fatan2", Shape::FloatBinary, 2, true, false, FloatTypeMask },
        { Opcode::FSqrt, "fsqrt", Shape::RoundedUnary, 2, true, false, FloatTypeMask },
        { Opcode::FNeg, "fneg", Shape::FloatUnary, 1, true, false, FloatTypeMask },
        { Opcode::FAbs, "fabs", Shape::FloatUnary, 1, true, false, FloatTypeMask },
        { Opcode::FRecip, "frecip", Shape::FloatUnary, 1, true, false, FloatTypeMask },
        { Opcode::FRSqrt, "frsqrt", Shape::FloatUnary, 1, true, false, FloatTypeMask },
        { Opcode::FSin, "fsin", Shape::FloatUnary, 1, true, false, FloatTypeMask },
        { Opcode::FCos, "fcos", Shape::FloatUnary, 1, true, false, FloatTypeMask },
        { Opcode::FTan, "ftan", Shape::FloatUnary, 1, true, false, FloatTypeMask },
        { Opcode::FLog2, "flog2", Shape::FloatUnary, 1, true, false, FloatTypeMask },
        { Opcode::FExp2, "fexp2", Shape::FloatUnary, 1, true, false, FloatTypeMask },
        { Opcode::FRound, "fround", Shape::FloatRound, 2, true, false, FloatTypeMask },
        { Opcode::FRoundPrecision, "froundprecision", Shape::FloatPrecision, 2, true, false, maskOf(Type::F64) },
        { Opcode::FCmpEqual, "fcmpeq", Shape::FloatCompare, 2, true, false, FloatTypeMask },
        { Opcode::FCmpLess, "fcmplt", Shape::FloatCompare, 2, true, false, FloatTypeMask },
        { Opcode::FCmpLessEqual, "fcmple", Shape::FloatCompare, 2, true, false, FloatTypeMask },
        { Opcode::FCmpUnordered, "fcmpuno", Shape::FloatCompare, 2, true, false, FloatTypeMask },
        { Opcode::FloatToInt, "ftoi", Shape::FloatToInt, 1, true, false, IntegerTypeMask & ~maskOf(Type::I8) },
        { Opcode::IntToFloat, "itof", Shape::IntToFloat, 2, true, false, FloatTypeMask },
        { Opcode::FConvert, "fconvert", Shape::FloatConvert, 2, true, false, FloatTypeMask },
        { Opcode::Bitcast, "bitcast", Shape::Bitcast, 1, true, false, maskOf(Type::I32) | maskOf(Type::I64) | FloatTypeMask },
        { Opcode::FromExtended, "fromextended", Shape::FromExtended, 3, true, false, maskOf(Type::F64) },
        { Opcode::ToExtendedLow, "toextendedlo", Shape::ToExtended, 1, true, false, maskOf(Type::I64) },
        { Opcode::ToExtendedHigh, "toextendedhi", Shape::ToExtended, 1, true, false, maskOf(Type::I16) },
        { Opcode::VAdd, "vadd", Shape::VectorBinary, 2, true, false, maskOf(Type::V128) },
        { Opcode::VSub, "vsub", Shape::VectorBinary, 2, true, false, maskOf(Type::V128) },
        { Opcode::VMul, "vmul", Shape::VectorBinary, 2, true, false, maskOf(Type::V128) },
        { Opcode::VFAdd, "vfadd", Shape::RoundedVectorBinary, 3, true, false, maskOf(Type::V128) },
        { Opcode::VFSub, "vfsub", Shape::RoundedVectorBinary, 3, true, false, maskOf(Type::V128) },
        { Opcode::VFMul, "vfmul", Shape::RoundedVectorBinary, 3, true, false, maskOf(Type::V128) },
        { Opcode::VFDiv, "vfdiv", Shape::RoundedVectorBinary, 3, true, false, maskOf(Type::V128) },
        { Opcode::VMin, "vmin", Shape::VectorBinary, 2, true, false, maskOf(Type::V128) },
        { Opcode::VMax, "vmax", Shape::VectorBinary, 2, true, false, maskOf(Type::V128) },
        { Opcode::VMinUnsigned, "vminu", Shape::VectorBinary, 2, true, false, maskOf(Type::V128) },
        { Opcode::VMaxUnsigned, "vmaxu", Shape::VectorBinary, 2, true, false, maskOf(Type::V128) },
        { Opcode::VAddSaturate, "vaddsat", Shape::VectorBinary, 2, true, false, maskOf(Type::V128) },
        { Opcode::VAddSaturateUnsigned, "vaddsatu", Shape::VectorBinary, 2, true, false, maskOf(Type::V128) },
        { Opcode::VSubSaturate, "vsubsat", Shape::VectorBinary, 2, true, false, maskOf(Type::V128) },
        { Opcode::VSubSaturateUnsigned, "vsubsatu", Shape::VectorBinary, 2, true, false, maskOf(Type::V128) },
        { Opcode::VMulHigh, "vmulhi", Shape::VectorBinary, 2, true, false, maskOf(Type::V128) },
        { Opcode::VMulHighUnsigned, "vmulhiu", Shape::VectorBinary, 2, true, false, maskOf(Type::V128) },
        { Opcode::VAverageUnsigned, "vavgu", Shape::VectorBinary, 2, true, false, maskOf(Type::V128) },
        { Opcode::VMulAddPairs, "vmaddpairs", Shape::VectorBinary, 2, true, false, maskOf(Type::V128) },
        { Opcode::VSumAbsoluteDifferences, "vsad", Shape::VectorBinary, 2, true, false, maskOf(Type::V128) },
        { Opcode::VAnd, "vand", Shape::VectorBinary, 2, true, false, maskOf(Type::V128) },
        { Opcode::VOr, "vor", Shape::VectorBinary, 2, true, false, maskOf(Type::V128) },
        { Opcode::VXor, "vxor", Shape::VectorBinary, 2, true, false, maskOf(Type::V128) },
        { Opcode::VAndNot, "vandn", Shape::VectorBinary, 2, true, false, maskOf(Type::V128) },
        { Opcode::VCmpEqual, "vcmpeq", Shape::VectorBinary, 2, true, false, maskOf(Type::V128) },
        { Opcode::VCmpGreater, "vcmpgt", Shape::VectorBinary, 2, true, false, maskOf(Type::V128) },
        { Opcode::VFCmp, "vfcmp", Shape::VectorBinary, 2, true, false, maskOf(Type::V128) },
        { Opcode::VPackSigned, "vpacks", Shape::VectorBinary, 2, true, false, maskOf(Type::V128) },
        { Opcode::VPackUnsigned, "vpacku", Shape::VectorBinary, 2, true, false, maskOf(Type::V128) },
        { Opcode::VUnpackLow, "vunpacklo", Shape::VectorBinary, 2, true, false, maskOf(Type::V128) },
        { Opcode::VUnpackHigh, "vunpackhi", Shape::VectorBinary, 2, true, false, maskOf(Type::V128) },
        { Opcode::VShuffle, "vshuffle", Shape::VectorBinary, 2, true, false, maskOf(Type::V128) },
        { Opcode::VFSqrt, "vfsqrt", Shape::RoundedVectorUnary, 2, true, false, maskOf(Type::V128) },
        { Opcode::VRecip, "vrecip", Shape::VectorUnary, 1, true, false, maskOf(Type::V128) },
        { Opcode::VRSqrt, "vrsqrt", Shape::VectorUnary, 1, true, false, maskOf(Type::V128) },
        { Opcode::VIntToFloat, "vitof", Shape::VectorRound, 2, true, false, maskOf(Type::V128) },
        { Opcode::VFloatToInt, "vftoi", Shape::VectorRound, 2, true, false, maskOf(Type::V128) },
        { Opcode::VShiftLeft, "vshl", Shape::VectorShift, 2, true, false, maskOf(Type::V128) },
        { Opcode::VShiftRight, "vshr", Shape::VectorShift, 2, true, false, maskOf(Type::V128) },
        { Opcode::VShiftRightArithmetic, "vsar", Shape::VectorShift, 2, true, false, maskOf(Type::V128) },
        { Opcode::ExtractLane, "extractlane", Shape::ExtractLane, 1, true, false, IntegerTypeMask | maskOf(Type::F32) | maskOf(Type::F64) },
        { Opcode::InsertLane, "insertlane", Shape::InsertLane, 2, true, false, maskOf(Type::V128) },
        { Opcode::SignMask, "signmask", Shape::SignMask, 1, true, false, maskOf(Type::I32) },
        { Opcode::Unspecified, "unspecified", Shape::Plain, 0, true, false, maskOf(Type::Flags) },
        { Opcode::Barrier, "barrier", Shape::Plain, 0, false, false, 0 },
        { Opcode::FaultIf, "faultif", Shape::Conditional, 1, false, false, 0 },
        { Opcode::ExitIf, "exitif", Shape::Conditional, 1, false, false, 0 },
        { Opcode::Fence, "fence", Shape::Plain, 0, false, false, 0 },
        { Opcode::Jump, "jump", Shape::Plain, 0, false, true, 0 },
        { Opcode::Branch, "branch", Shape::Conditional, 1, false, true, 0 },
        { Opcode::Exit, "exit", Shape::Plain, 0, false, true, 0 },
        { Opcode::Indirect, "indirect", Shape::Target, 1, false, true, 0 },
        { Opcode::Call, "call", Shape::Plain, 0, false, true, 0 },
        { Opcode::CallIndirect, "callindirect", Shape::Target, 1, false, true, 0 },
        { Opcode::Return, "return", Shape::Target, 1, false, true, 0 },
        { Opcode::Stop, "stop", Shape::Plain, 0, false, true, 0 },
    } };

    static_assert(
        []
    {
        for (std::size_t i = 0; i < OpcodeCount; i++)
        {
            if (static_cast<std::size_t>(OpcodeTable[i].Code) != i)
            {
                return false;
            }
        }
        return true;
    }(),
        "OpcodeTable must list every opcode in Opcode's order"
    );

    constexpr const OpcodeInfo& info(Opcode code) noexcept
    {
        return OpcodeTable[static_cast<std::size_t>(code)];
    }

    // What an operation does beyond computing its result from its operands, each a bit of
    // an Effects mask: what whoever runs it must have in place around it.
    enum class Effect : std::uint8_t
    {
        // It reads guest state where the layout has it.
        ReadsState = 1u << 0,
        // It writes guest state there.
        WritesState = 1u << 1,
        // It may end the block: by its exit, or by stopping the thread at a fault of its
        // own.
        Leaves = 1u << 2,
        // It accesses the guest's memory, which may fault and stop the thread there.
        AccessesMemory = 1u << 3
    };

    using Effects = std::uint8_t;

    constexpr Effects effectsOf(std::initializer_list<Effect> effects) noexcept
    {
        Effects mask = 0;
        for (const Effect effect : effects)
        {
            mask = static_cast<Effects>(mask | static_cast<Effects>(effect));
        }
        return mask;
    }

    constexpr bool has(Effects effects, Effect effect) noexcept
    {
        return (effects & static_cast<Effects>(effect)) != 0;
    }

    constexpr std::size_t ShapeCount = static_cast<std::size_t>(Shape::SignMask) + 1;

    // By shape: every other shape's operations only compute. A conditional operation is
    // a branch, an exitif or a faultif, which all may leave.
    inline constexpr std::array<Effects, ShapeCount> ShapeEffectTable = []
    {
        std::array<Effects, ShapeCount> table{};
        const auto at = [&table](Shape shape) -> Effects&
        {
            return table[static_cast<std::size_t>(shape)];
        };
        at(Shape::GetState) = effectsOf({ Effect::ReadsState });
        at(Shape::GetStateAt) = effectsOf({ Effect::ReadsState });
        at(Shape::SetState) = effectsOf({ Effect::WritesState });
        at(Shape::SetStateAt) = effectsOf({ Effect::WritesState });
        // A stack's entries are found from its top, which the operations that change it
        // read too, as they do the bits that say which entries hold a value.
        at(Shape::GetStateFromTop) = effectsOf({ Effect::ReadsState });
        at(Shape::SetStateFromTop) = effectsOf({ Effect::ReadsState, Effect::WritesState });
        at(Shape::PushState) = effectsOf({ Effect::ReadsState, Effect::WritesState });
        at(Shape::PopState) = effectsOf({ Effect::ReadsState, Effect::WritesState });
        at(Shape::HoldState) = effectsOf({ Effect::ReadsState, Effect::WritesState });
        at(Shape::Load) = effectsOf({ Effect::AccessesMemory });
        at(Shape::Store) = effectsOf({ Effect::AccessesMemory });
        at(Shape::AtomicRMW) = effectsOf({ Effect::AccessesMemory });
        at(Shape::CmpXchg) = effectsOf({ Effect::AccessesMemory });
        at(Shape::CopyMemory) = effectsOf({ Effect::AccessesMemory });
        at(Shape::FillMemory) = effectsOf({ Effect::AccessesMemory });
        at(Shape::Conditional) = effectsOf({ Effect::Leaves });
        return table;
    }();

    // The operations that are no terminators and of no shape that leaves, and may stop
    // the thread: the divisions, at a divide error.
    inline constexpr std::array<Opcode, 4> FaultingOpcodeTable = { Opcode::DivUnsigned, Opcode::DivSigned, Opcode::RemUnsigned, Opcode::RemSigned };

    // An operation's effects: its shape's, and that it leaves where it is a terminator or
    // may fault.
    constexpr Effects effects(Opcode code) noexcept
    {
        const OpcodeInfo& known = info(code);
        Effects found = ShapeEffectTable[static_cast<std::size_t>(known.Shape)];
        bool leaves = known.Terminator;
        for (const Opcode faulting : FaultingOpcodeTable)
        {
            leaves = leaves || faulting == code;
        }
        return leaves ? static_cast<Effects>(found | static_cast<Effects>(Effect::Leaves)) : found;
    }

    constexpr std::string_view orderingName(Ordering ordering) noexcept
    {
        constexpr std::string_view NameTable[] = { "local", "shared", "device" };
        return NameTable[static_cast<std::size_t>(ordering)];
    }

    constexpr std::string_view atomicOperationName(AtomicOperation operation) noexcept
    {
        constexpr std::string_view NameTable[] = { "add", "and", "or", "xor", "exchange" };
        return NameTable[static_cast<std::size_t>(operation)];
    }
}

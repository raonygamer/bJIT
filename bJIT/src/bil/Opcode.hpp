#pragma once

#include "bil/Type.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace bjit::bil
{
    // bIL's operations. Each one's bIL name, operands and types are in its OpcodeInfo; the
    // comments here give what it computes.
    enum class Opcode : std::uint8_t
    {
        // The Immediate, of the op's type.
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
        // Auxiliary bits of operand 0 from bit Immediate, zero-extended to the op's type.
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
        // To the op's type, from operand 0's.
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
        // The value at the i32 title address operand 0. Auxiliary is its Ordering.
        Load,
        // Operand 1 is stored at the title address operand 0. Auxiliary is its Ordering.
        Store,
        // Applies AtomicOperation Immediate with operand 1 to the value at operand 0, as one
        // indivisible access, ordered as an i386's locked instruction. Its value is the one
        // memory held before.
        AtomicRMW,
        // Stores operand 2 at operand 0 if the value there is operand 1, indivisibly; its
        // value is the one memory held.
        CmpXchg,
        // Title state is at its homes here: a hook or watch may read or change it.
        Barrier,
        // Stops with FaultKind Immediate, at this op's source instruction, when the i1
        // operand 0 is set.
        FaultIf,
        // Leaves the block for Immediate, as Jump does, when the i1 operand 0 is set; title
        // state is at its homes there.
        ExitIf,
        // Orders every earlier access before every later one, as MFENCE does.
        Fence,
        // The ops below end a block, and only they do.
        // Goes on at Immediate, through a jump that may be linked.
        Jump,
        // Goes on at Immediate when the i1 operand 0 is set, at Auxiliary otherwise.
        Branch,
        // Goes on at Immediate through the dispatcher, without a link.
        Exit,
        // Goes on at the i32 operand 0.
        Indirect,
        // Calls Immediate, whose return goes on at Auxiliary. The return address is already
        // pushed, as title state.
        Call,
        CallIndirect,
        // Returns to the i32 operand 0.
        Return,
        // Stops the thread with StopReason Immediate, at this op's source instruction.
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
        // Reserved for device-like memory, should titles' ever need it.
        Device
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
        Select,
        Load,
        Store,
        AtomicRMW,
        CmpXchg,
        // No operands, no result.
        Plain,
        // An i1 operand, no result.
        Conditional,
        // An i32 operand, no result.
        Target
    };

    struct OpcodeInfo
    {
        Opcode Code;
        // bIL's name for it.
        std::string_view Name;
        bil::Shape Shape;
        std::uint8_t Operands;
        bool HasResult;
        // Whether it ends a block.
        bool Terminator;
        // The types it computes in.
        TypeMask Types;
    };

    // In Opcode's order, which the static_assert below keeps.
    inline constexpr std::array<OpcodeInfo, OpcodeCount> Opcodes = { {
        { Opcode::Const, "const", Shape::Constant, 0, true, false, BitTypes },
        { Opcode::GetState, "getstate", Shape::GetState, 0, true, false, 0xFF },
        { Opcode::SetState, "setstate", Shape::SetState, 1, false, false, 0xFF },
        { Opcode::GetStateAt, "getstateat", Shape::GetStateAt, 1, true, false, 0xFF & ~maskOf(Type::I1) },
        { Opcode::SetStateAt, "setstateat", Shape::SetStateAt, 2, false, false, 0xFF & ~maskOf(Type::I1) },
        { Opcode::Extract, "extract", Shape::Extract, 1, true, false, BitTypes },
        { Opcode::Insert, "insert", Shape::Insert, 2, true, false, IntegerTypes },
        { Opcode::Add, "add", Shape::Binary, 2, true, false, IntegerTypes },
        { Opcode::Sub, "sub", Shape::Binary, 2, true, false, IntegerTypes },
        { Opcode::Mul, "mul", Shape::Binary, 2, true, false, IntegerTypes },
        { Opcode::MulHighUnsigned, "mulhu", Shape::Binary, 2, true, false, IntegerTypes },
        { Opcode::MulHighSigned, "mulhs", Shape::Binary, 2, true, false, IntegerTypes },
        { Opcode::DivUnsigned, "divu", Shape::Binary, 2, true, false, IntegerTypes },
        { Opcode::DivSigned, "divs", Shape::Binary, 2, true, false, IntegerTypes },
        { Opcode::RemUnsigned, "remu", Shape::Binary, 2, true, false, IntegerTypes },
        { Opcode::RemSigned, "rems", Shape::Binary, 2, true, false, IntegerTypes },
        { Opcode::And, "and", Shape::Binary, 2, true, false, BitTypes },
        { Opcode::Or, "or", Shape::Binary, 2, true, false, BitTypes },
        { Opcode::Xor, "xor", Shape::Binary, 2, true, false, BitTypes },
        { Opcode::ShiftLeft, "shl", Shape::Binary, 2, true, false, IntegerTypes },
        { Opcode::ShiftRight, "shr", Shape::Binary, 2, true, false, IntegerTypes },
        { Opcode::ShiftRightArithmetic, "sar", Shape::Binary, 2, true, false, IntegerTypes },
        { Opcode::RotateLeft, "rotl", Shape::Binary, 2, true, false, IntegerTypes },
        { Opcode::RotateRight, "rotr", Shape::Binary, 2, true, false, IntegerTypes },
        { Opcode::Neg, "neg", Shape::Unary, 1, true, false, IntegerTypes },
        { Opcode::Not, "not", Shape::Unary, 1, true, false, BitTypes },
        { Opcode::PopCount, "popcount", Shape::Unary, 1, true, false, IntegerTypes },
        { Opcode::LeadingZeros, "clz", Shape::Unary, 1, true, false, IntegerTypes },
        { Opcode::TrailingZeros, "ctz", Shape::Unary, 1, true, false, IntegerTypes },
        { Opcode::ByteSwap, "bswap", Shape::Unary, 1, true, false, IntegerTypes & ~maskOf(Type::I8) },
        { Opcode::ZeroExtend, "zext", Shape::Extend, 1, true, false, IntegerTypes },
        { Opcode::SignExtend, "sext", Shape::Extend, 1, true, false, IntegerTypes },
        { Opcode::Truncate, "trunc", Shape::Truncate, 1, true, false, BitTypes },
        { Opcode::Equal, "eq", Shape::Compare, 2, true, false, BitTypes },
        { Opcode::NotEqual, "ne", Shape::Compare, 2, true, false, BitTypes },
        { Opcode::LessUnsigned, "ltu", Shape::Compare, 2, true, false, IntegerTypes },
        { Opcode::LessEqualUnsigned, "leu", Shape::Compare, 2, true, false, IntegerTypes },
        { Opcode::LessSigned, "lts", Shape::Compare, 2, true, false, IntegerTypes },
        { Opcode::LessEqualSigned, "les", Shape::Compare, 2, true, false, IntegerTypes },
        { Opcode::Select, "select", Shape::Select, 3, true, false, BitTypes },
        { Opcode::AddCarry, "addcarry", Shape::Flag, 3, true, false, IntegerTypes },
        { Opcode::AddOverflow, "addoverflow", Shape::Flag, 3, true, false, IntegerTypes },
        { Opcode::SubBorrow, "subborrow", Shape::Flag, 3, true, false, IntegerTypes },
        { Opcode::SubOverflow, "suboverflow", Shape::Flag, 3, true, false, IntegerTypes },
        { Opcode::Load, "load", Shape::Load, 1, true, false, IntegerTypes },
        { Opcode::Store, "store", Shape::Store, 2, false, false, IntegerTypes },
        { Opcode::AtomicRMW, "atomicrmw", Shape::AtomicRMW, 2, true, false, IntegerTypes },
        { Opcode::CmpXchg, "cmpxchg", Shape::CmpXchg, 3, true, false, IntegerTypes },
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
            if (static_cast<std::size_t>(Opcodes[i].Code) != i)
            {
                return false;
            }
        }
        return true;
    }(),
        "Opcodes must list every opcode in Opcode's order"
    );

    constexpr const OpcodeInfo& info(Opcode code) noexcept
    {
        return Opcodes[static_cast<std::size_t>(code)];
    }

    constexpr std::string_view orderingName(Ordering ordering) noexcept
    {
        constexpr std::string_view Names[] = { "local", "shared", "device" };
        return Names[static_cast<std::size_t>(ordering)];
    }

    constexpr std::string_view atomicOperationName(AtomicOperation operation) noexcept
    {
        constexpr std::string_view Names[] = { "add", "and", "or", "xor", "exchange" };
        return Names[static_cast<std::size_t>(operation)];
    }
}

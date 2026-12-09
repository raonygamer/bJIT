#pragma once

#include <cstddef>
#include <cstdint>

namespace bjit::lower::amd64
{
    // amd64's instructions as the lowering has them, each the code of a lower::Instruction
    // of the host's. An instruction's Width is the bits its operands are, but where one
    // says otherwise. What each does with its operands and the flags is in the host
    // description (Host.cpp), and how it is encoded in Encoder.cpp.
    enum class Code : std::uint16_t
    {
        // Operand 0 becomes operand 1.
        Mov,
        // Operand 0, as 32 bits, becomes operand 1's Width bits, 8 or 16, zero-extended.
        MovZeroExtend,
        // Operand 0 becomes itself and operand 1, added and so on.
        Add,
        Sub,
        And,
        Or,
        Xor,
        // Operand 0 becomes its complement, and its negation.
        Not,
        Neg,
        // The flags become those of operand 0 less operand 1, and of the two anded.
        Compare,
        Test,
        // Operand 0's low 8 bits become 1 where the flags say the instruction's condition,
        // 0 otherwise.
        Set,
        // Operand 0 becomes operand 1 where the flags say the instruction's condition. A
        // 32-bit one clears the register's high half either way.
        MoveIf,
        // Operand 0 shifted by the immediate operand 1, left and right.
        ShiftLeft,
        ShiftRight,
        // And right with its sign kept, and rotated left and right.
        ShiftRightArithmetic,
        RotateLeft,
        RotateRight,
        // The carry flag becomes bit operand 1, an immediate, of operand 0.
        BitTest,
        // Operand 0 becomes itself, operand 1 and the carry flag added, and itself less
        // the two.
        AddCarry,
        SubBorrow,
        // Operand 0 becomes operand 1's Width bits sign-extended: 8 or 16 to 32, 8 or 16
        // to 64, and 32 to 64.
        MovSignExtend,
        MovSignExtendFull,
        MovSignExtendHalf,
        // Operand 0 becomes the low half of its product with operand 1: of 16 bits or
        // more.
        Multiply,
        // Operand 0 becomes how many of operand 1's bits are set: of 32 bits or 64. Only
        // where the processor has it, HostFeatures::POPCNT.
        CountSet,
        // Operand 0 becomes operand 1 shifted by the register operand 2's count modulo
        // the Width, left, right, and right with its sign kept, the flags left as they
        // were: of 32 bits or 64. Only where the processor has them, HostFeatures::BMI2.
        ShiftLeftBy,
        ShiftRightBy,
        ShiftRightArithmeticBy,
        // Of vector registers, their Width 128. Operand 0's low 32 bits become operand
        // 1's, the rest of it staying.
        MoveLowSingle,
        // And its low 64.
        MoveLowDouble,
        // Operand 0's four 32-bit lanes become those of operand 1 that the immediate
        // operand 2 picks, two bits a lane from the lowest.
        ShuffleDoublewords,
        // Operand 0's low 32 bits, an f32, become it and operand 1's added and so on, and
        // operand 1's square root, rounded as MXCSR says; the rest of operand 0 stays.
        AddSingle,
        SubtractSingle,
        MultiplySingle,
        DivideSingle,
        SquareRootSingle,
        // Operand 0's low 32 bits become the lesser and the greater of them and operand
        // 1's, as f32s: operand 1's where either is a NaN, and where the two are equal.
        MinimumSingle,
        MaximumSingle,
        // The flags become those of operand 0's f32 against operand 1's, as an unsigned
        // comparison's; zero, parity and carry all set where either is a NaN.
        CompareSingles,
        // Operand 0's low 32 bits become the general register operand 1's Width bits, a
        // signed integer of 32 or 64, as an f32, rounded as MXCSR says.
        ConvertToSingle,
        // The general register operand 0's Width bits, 32 or 64, become operand 1's f32
        // truncated toward zero: the most negative value for a NaN or one out of range.
        TruncateSingle,
        // The vector register operand 0 becomes the 4 bytes of memory operand 1, the
        // rest of it zero; and the memory operand 0 becomes operand 1's low 32 bits.
        LoadSingle,
        StoreSingle,
        // The same of all 16 bytes, at any address.
        LoadVector,
        StoreVector,
        // The vector register operand 0 becomes the general register operand 1's 32 bits,
        // and its 64, the rest of it zero; and the general register operand 0 becomes the
        // vector register operand 1's low 32 bits, and its low 64.
        MoveFromGeneral,
        MoveFromGeneralFull,
        MoveToGeneral,
        MoveToGeneralFull,
        // Operand 0's low 64 bits stay, and its high 64 become operand 1's low 64.
        UnpackLowQuadwords,
        // Operand 0 becomes zero.
        ZeroVector,
        // Each of operand 0's four f32 lanes becomes it and operand 1's added and so on,
        // and operand 1's square root, rounded as MXCSR says.
        AddSingleLanes,
        SubtractSingleLanes,
        MultiplySingleLanes,
        DivideSingleLanes,
        SquareRootSingleLanes,
        // The lesser and the greater of each lane, as MinimumSingle and MaximumSingle.
        MinimumSingleLanes,
        MaximumSingleLanes,
        // Operand 0's 128 bits become them and operand 1's, or them or operand 1's, and
        // one or the other; and operand 1's without operand 0's.
        AndVector,
        OrVector,
        XorVector,
        AndNotVector,
        // Each of operand 0's f32 lanes becomes all ones where the immediate operand 2's
        // predicate holds of it and operand 1's, zero where it does not: equal, less, less
        // or equal, unordered, then the four's opposites, from 0.
        CompareSingleLanes,
        // Operand 0's two low f32 lanes become those of its own the immediate operand 2
        // picks, two bits a lane from the lowest, and its two high lanes those of operand
        // 1 the next four bits pick.
        ShuffleSingleLanes,
        // Operand 0's f32 lanes become its two low (high) lanes and operand 1's,
        // interleaved, its own first.
        UnpackLowSingleLanes,
        UnpackHighSingleLanes,
        // The general register operand 0 becomes the sign bits of operand 1's four f32
        // lanes, the lowest lane's lowest.
        SignMaskSingleLanes,
        // Goes on at the label operand 0 where the flags say the instruction's condition.
        JumpIf,
        Count
    };

    constexpr std::size_t CodeCount = static_cast<std::size_t>(Code::Count);

    constexpr std::uint16_t codeOf(Code code) noexcept
    {
        return static_cast<std::uint16_t>(code);
    }

    // What a conditional instruction reads the flags by, an Instruction's FlagCondition:
    // numbered as amd64 encodes them, so that one and the next are each other's opposite.
    enum class Condition : std::uint8_t
    {
        Overflow,
        NotOverflow,
        Below,
        NotBelow,
        Equal,
        NotEqual,
        BelowEqual,
        Above,
        Sign,
        NotSign,
        Parity,
        NotParity,
        Less,
        NotLess,
        LessEqual,
        Greater,
        Count
    };

    constexpr std::size_t ConditionCount = static_cast<std::size_t>(Condition::Count);

    constexpr std::uint8_t conditionOf(Condition condition) noexcept
    {
        return static_cast<std::uint8_t>(condition);
    }

    // The condition the flags say exactly where they do not say condition: its number's
    // low bit flipped.
    constexpr Condition oppositeOf(Condition condition) noexcept
    {
        return static_cast<Condition>(conditionOf(condition) ^ 1);
    }
}

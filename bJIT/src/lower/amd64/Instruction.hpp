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
        // Operand 0's low Width bits, 8 or 16, become operand 1's; its other bits stay.
        MovMerge,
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
        // The flags become those of bits 8 to 15 of operand 0, a host register that has
        // them as one, RAX to RBX, anded with the immediate operand 1: of 8 bits.
        TestHigh,
        // Bits 8 to 15 of operand 0, RAX, become the status flags as LAHF has them: SF,
        // ZF, AF, PF and CF where PUSHFQ has them, bit 1 set and the others clear.
        StatusIntoHigh,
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
        // Operand 0 becomes the low half of operand 1's product with the immediate
        // operand 2: of 16 bits or more.
        MultiplyImmediate,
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
        // Operand 0's low 32 bits become the host's estimates of operand 1's reciprocal and
        // reciprocal square root, its vendor's in their last bits; the rest stays.
        ReciprocalSingle,
        ReciprocalSquareRootSingle,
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
        // The same of the low 64 bits, an f64: addsd, subsd, mulsd, divsd and sqrtsd;
        // ucomisd; cvtsi2sd and cvttsd2si.
        AddDouble,
        SubtractDouble,
        MultiplyDouble,
        DivideDouble,
        SquareRootDouble,
        // Operand 0's low 64 bits become operand 1's f64 rounded to an integer as the
        // immediate operand 2 says: roundsd, where the processor has it,
        // HostFeatures::SSE41. What the rest of operand 0 held is no value's.
        RoundDouble,
        CompareDoubles,
        ConvertToDouble,
        TruncateDouble,
        // Operand 0's low 64 bits become operand 1's f32 as an f64, exactly, a NaN made
        // quiet; and operand 0's low 32 bits become operand 1's f64 as an f32, rounded as
        // MXCSR says. The rest of operand 0 stays.
        WidenSingle,
        NarrowDouble,
        // The vector register operand 0 becomes the 4 bytes of memory operand 1, the
        // rest of it zero; and the memory operand 0 becomes operand 1's low 32 bits.
        LoadSingle,
        StoreSingle,
        // The same of 8 bytes and the register's low 64 bits, an f64.
        LoadDouble,
        StoreDouble,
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
        // The general register operand 0 becomes zero, and the flags those of a xor of
        // it with itself.
        Zero,
        // Each of operand 0's four f32 lanes becomes it and operand 1's added and so on,
        // and operand 1's square root, rounded as MXCSR says.
        AddSingleLanes,
        SubtractSingleLanes,
        MultiplySingleLanes,
        DivideSingleLanes,
        SquareRootSingleLanes,
        // Each lane's, as ReciprocalSingle and ReciprocalSquareRootSingle.
        ReciprocalSingleLanes,
        ReciprocalSquareRootSingleLanes,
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
        // Integer lanes of operand 0's 128 bits and operand 1's, the result in operand 0:
        // bytes of 8 bits, words of 16, doublewords of 32 and quadwords of 64. Sums and
        // differences that wrap.
        AddBytes,
        AddWords,
        AddDoublewords,
        AddQuadwords,
        SubtractBytes,
        SubtractWords,
        SubtractDoublewords,
        SubtractQuadwords,
        // The low and the high word of each pair of words' product, signed, and the high
        // word of it unsigned; and each two adjacent words' signed products summed into a
        // doubleword.
        MultiplyWordsLow,
        MultiplyWordsHigh,
        MultiplyWordsHighUnsigned,
        MultiplyAddWords,
        // Sums and differences held to the lane's range: signed, and unsigned.
        AddBytesSaturated,
        AddWordsSaturated,
        AddBytesSaturatedUnsigned,
        AddWordsSaturatedUnsigned,
        SubtractBytesSaturated,
        SubtractWordsSaturated,
        SubtractBytesSaturatedUnsigned,
        SubtractWordsSaturatedUnsigned,
        // (a + b + 1) / 2, unsigned.
        AverageBytes,
        AverageWords,
        // For each 64-bit half, the sum of the absolute differences of its unsigned bytes,
        // in its low 16 bits, the rest of the half zero.
        SumAbsoluteDifferences,
        // All ones in a lane where operand 0's equals operand 1's, and where it is the
        // greater, signed; zero elsewhere.
        CompareEqualBytes,
        CompareEqualWords,
        CompareEqualDoublewords,
        CompareGreaterBytes,
        CompareGreaterWords,
        CompareGreaterDoublewords,
        // Operand 0's lanes then operand 1's, each narrowed to half its width, held to
        // the signed range, and words to the unsigned range of a byte.
        PackWordsSigned,
        PackDoublewordsSigned,
        PackWordsUnsigned,
        // The lanes of operand 0's low (high) half and operand 1's, interleaved, operand
        // 0's first.
        UnpackLowBytes,
        UnpackLowWords,
        UnpackLowDoublewords,
        UnpackHighBytes,
        UnpackHighWords,
        UnpackHighDoublewords,
        UnpackHighQuadwords,
        // The lesser and the greater of each pair of signed words, and of unsigned bytes.
        MinimumWords,
        MaximumWords,
        MinimumBytesUnsigned,
        MaximumBytesUnsigned,
        // Each of operand 0's lanes shifted by the count in operand 1's low 64 bits: zero
        // for a count of the lane's width or more, or the lane's sign for an arithmetic
        // shift right.
        ShiftWordsLeft,
        ShiftDoublewordsLeft,
        ShiftQuadwordsLeft,
        ShiftWordsRight,
        ShiftDoublewordsRight,
        ShiftQuadwordsRight,
        ShiftWordsRightArithmetic,
        ShiftDoublewordsRightArithmetic,
        // Operand 0's four low words become those of operand 1's four the immediate
        // operand 2 picks, two bits a word from the lowest; its four high words operand
        // 1's.
        ShuffleLowWords,
        // The general register operand 0 becomes the word of operand 1 the immediate
        // operand 2 numbers, zero above it; and that word of operand 0 becomes the general
        // register operand 1's low 16 bits.
        ExtractWord,
        InsertWord,
        // Operand 0's four f32 lanes become operand 1's four signed doublewords, rounded
        // as MXCSR says; and its four doublewords operand 1's f32 lanes, rounded as MXCSR
        // says and truncated toward zero, the most negative value for a NaN or one out
        // of range.
        ConvertDoublewordsToSingles,
        ConvertSinglesToDoublewords,
        TruncateSinglesToDoublewords,
        // Of x87 values, f80s, each a register of that class until Stacking has it on the
        // host's x87 stack; their Width 80. Operand 0 becomes operand 1 and operand 2
        // added and so on, and operand 1's square root, rounded as the control word's
        // precision and rounding say.
        AddFloat,
        SubtractFloat,
        MultiplyFloat,
        DivideFloat,
        SquareRootFloat,
        // Operand 0 becomes operand 1 with its sign changed, and cleared; and operand 1
        // rounded to an integer as the control word's rounding says.
        NegateFloat,
        AbsoluteFloat,
        RoundFloat,
        // Operand 0 becomes the general register operand 1's Width bits, a signed integer
        // of 16, 32 or 64, which every f80 holds exactly.
        ConvertIntegerToFloat,
        // The general register operand 0's Width bits, 32 or 64, become operand 1
        // truncated toward zero: the most negative value for a NaN or one out of range.
        // Only where the processor has FISTTP, HostFeatures::SSE3.
        TruncateFloat,
        // The flags become those of operand 0 against operand 1, as CompareSingles'.
        CompareFloats,
        // Operand 0 becomes the 10 bytes of memory operand 1; and the 10 bytes of memory
        // operand 0 become operand 1.
        LoadFloat,
        StoreFloat,
        // Operand 0 becomes the vector register operand 1's low Width bits, an f32 or an
        // f64, which every f80 holds exactly, a NaN made quiet; and the vector register
        // operand 0 becomes operand 1 as an f32 or an f64 of Width bits, rounded as the
        // control word's rounding says, the rest of the register zero.
        WidenToFloat,
        NarrowFloat,
        // Operand 0 becomes the f80 whose 80 bits the vector register operand 1's low
        // ones are.
        FloatOfBits,
        // Of the x87 stack, which Stacking makes those of. Memory operand 0's Width bits
        // are pushed, an f80 or an f32 or f64 made one; and the top is popped into them,
        // rounded to an f32 or f64 as the control word's rounding says.
        PushFloat,
        PopFloat,
        // The top is popped, and the new top becomes itself and the old one added and so
        // on, rounded as the control word says: the new top is the first operand.
        AddStack,
        SubtractStack,
        MultiplyStack,
        DivideStack,
        // The top becomes its square root, rounded so; itself with its sign changed, and
        // cleared; and itself rounded to an integer.
        SquareRootStack,
        NegateStack,
        AbsoluteStack,
        RoundStack,
        // Memory operand 0's Width bits, a signed integer, are pushed; and the top is
        // popped into them, truncated toward zero.
        PushInteger,
        PopTruncated,
        // The flags become those of the top against the one below it, and the top is
        // popped; and the top is popped, and is nothing's.
        CompareStack,
        DropStack,
        // The register the immediate operand 0 numbers from the top, 0 the top itself,
        // is pushed, a copy of it; and that register becomes the top, which is popped.
        CopyStack,
        ReplaceStack,
        // Of the guest's entries, where its stack is in the host's: operand 0 is the
        // host's stack as one, FloatStack, which holds none of the block's own values
        // there, and an immediate numbers an entry from the top. A copy of the entry
        // operand 1 numbers is pushed; the entry operand 1 numbers becomes the top's
        // value, and holds one; and the top is popped.
        CopyEntry,
        StoreEntry,
        DropEntry,
        // The entry operand 1 numbers holds no value; the top stays.
        FreeEntry,
        // And those that exchange with the entries what is not one, operand 1: memory,
        // or a register until Stacking has it exchanged through its slot. A vector
        // register's low Width bits or memory's are pushed, an f80, or an f32 or an f64
        // made one, a NaN made quiet; a general register's Width bits or memory's, a
        // signed integer of 16, 32 or 64, are pushed as the f80 they are; and the vector
        // register operand 1 becomes the top as an f32 or an f64 of Width bits, rounded
        // as the control word's rounding says, the rest of it zero, which Stacking makes
        // StoreEntryFloatToMemory and a load: it has no encoding of its own.
        PushEntryFloat,
        PushEntryInteger,
        StoreEntryFloat,
        // The top and the entry the immediate operand 1 numbers exchange values.
        ExchangeEntry,
        // The entry the immediate operand 1 numbers becomes itself and the one operand 2
        // numbers added and so on, one of the two the top, rounded as the control word
        // says; reversed, the second and itself.
        AddEntry,
        SubtractEntry,
        SubtractEntryReversed,
        MultiplyEntry,
        DivideEntry,
        DivideEntryReversed,
        // The top becomes itself and operand 1 added and so on, rounded so: an f32 or
        // an f64 of Width bits, an f80 exactly, or a signed integer of 16 or 32; until
        // Stacking has it in memory, a vector or a general register. Reversed, operand
        // 1 and itself.
        AddEntryOfFloat,
        SubtractEntryOfFloat,
        SubtractEntryOfFloatReversed,
        MultiplyEntryOfFloat,
        DivideEntryOfFloat,
        DivideEntryOfFloatReversed,
        AddEntryOfInteger,
        SubtractEntryOfInteger,
        SubtractEntryOfIntegerReversed,
        MultiplyEntryOfInteger,
        DivideEntryOfInteger,
        DivideEntryOfIntegerReversed,
        // The top becomes itself with its sign changed, and cleared; its square root,
        // rounded as the control word says; and itself rounded to an integer so.
        NegateEntry,
        AbsoluteEntry,
        SquareRootEntry,
        RoundEntry,
        // The top becomes itself scaled by entry 1 truncated to an integer, fscale's;
        // its sine, its cosine, and its 2 to the power less one, rounded as the control
        // word says, the vendor's in their last bits; its tangent, with 1 pushed after
        // it, and its sine, with its cosine pushed after it, the same. And entry 1
        // becomes itself times the base 2 logarithm of the top, or of the top plus one,
        // or its arctangent over the top, and the top is popped, the same: fyl2x,
        // fyl2xp1 and fpatan.
        ScaleEntry,
        SineEntry,
        CosineEntry,
        ExponentEntry,
        TangentEntry,
        SineCosineEntry,
        LogarithmEntry,
        LogarithmPlusOneEntry,
        ArctangentEntry,
        // The flags become those of the top against the entry the immediate operand 1
        // numbers, as CompareFloats' are.
        CompareEntry,
        // The status word's C3, C2 and C0 become those of the top against operand 1, an
        // f32 or an f64 of Width bits, or a signed integer of 16 or 32, as the stack's
        // comparisons leave them, C1 clear; until Stacking has it in memory, a vector or
        // a general register.
        CompareEntryOfFloat,
        CompareEntryOfInteger,
        // The general register operand 1 becomes the status word, whose bits 11 to 13
        // are the top, zero-extended to 32 bits. Stacking makes it
        // StoreEntryStatusToMemory and a load: it has no encoding of its own.
        StoreEntryStatus,
        // The general register operand 1, all 64 bits, becomes the top as a signed
        // integer of Width bits, 16, 32 or 64, zero-extended: rounded as the
        // control word's rounding says, of 16 or 32 bits only; so, and the top popped;
        // and truncated, and the top popped. An f80 out of the integer's range, or a
        // NaN, is its least, the integer indefinite. Stacking makes each its
        // ToMemory's and a load: none has an encoding of its own.
        StoreEntryInteger,
        StoreEntryIntegerPopped,
        StoreEntryTruncatedPopped,
        // StoreEntryFloat's, StoreEntryInteger's and the others' own: the Width bits of
        // memory operand 1 become the top as an f32 or an f64, as an integer so, and
        // the status word, and nothing else does.
        StoreEntryFloatToMemory,
        StoreEntryIntegerToMemory,
        StoreEntryIntegerPoppedToMemory,
        StoreEntryTruncatedPoppedToMemory,
        StoreEntryStatusToMemory,
        // Goes on at the label operand 0 where the flags say the instruction's condition.
        JumpIf,
        // Operand 0 becomes itself plus one, and less one: the carry flag stays as the
        // flags register the instruction reads has it.
        Increment,
        Decrement,
        // Operand 0 becomes operand 1 plus operand 2, a register or an immediate, the
        // flags left as they were: LEA, of 32 bits or 64.
        AddAddress,
        AddAddressImmediate,
        // Operand 0 becomes operand 1 shifted left by the immediate operand 2, 1 to 3
        // bits, the flags left as they were: LEA of a scaled index.
        ScaleAddress,
        // Operand 0 becomes operand 1 plus operand 2 shifted left by 0 to 3 bits, plus
        // a displacement, the flags left as they were: LEA of a base and an index. The
        // immediate operand 3 has the displacement in its low 32 bits, the shift above.
        IndexAddress,
        // As ShiftLeft, ShiftRight, ShiftRightArithmetic, RotateLeft, RotateRight and
        // BitTest, reading the flags before: what the instruction leaves of
        // them, or leaves unspecified as the processor chooses, is of those. A flagsof's,
        // which the interpreter computes so, on the flags before.
        ShiftLeftPassing,
        ShiftRightPassing,
        ShiftRightArithmeticPassing,
        RotateLeftPassing,
        RotateRightPassing,
        BitTestPassing,
        // BitTestPassing of the bit a register numbers, modulo 32.
        BitTestPassingBy,
        // RDX, operand 0, and RAX, operand 1, become the quotient's remainder and the
        // quotient of the two by operand 2, unsigned and signed; the flags unspecified.
        // Operand 2 is not zero, and a signed quotient fits.
        DivideUnsigned,
        DivideSigned,
        // RDX, operand 0, becomes RAX's, operand 1's, sign in each of its Width bits: cdq,
        // and cqo.
        SignIntoHigh,
        // The passing shifts and rotates by CL, operand 1, as the interpreter computes
        // their flags: on the flags before.
        ShiftLeftPassingBy,
        ShiftRightPassingBy,
        ShiftRightArithmeticPassingBy,
        RotateLeftPassingBy,
        RotateRightPassingBy,
        // imul, whose flags the interpreter computes on the flags before too: SF, ZF,
        // AF and PF are unspecified, and some hosts keep them.
        MultiplyPassing,
        // Operand 0 shifted by CL, operand 1, the host's register, modulo 32: SHL, SHR
        // and SAR by CL; the flags written.
        ShiftLeftByCount,
        ShiftRightByCount,
        ShiftRightArithmeticByCount,
        // The general register operand 0 becomes all ones where the carry flag is set and
        // zero where it is clear: SBB of it from itself, which the encoder names twice.
        BorrowMask,
        // The bit of the general register operand 0 that operand 1, a register, numbers,
        // modulo its Width, becomes clear, set or its complement: BTR, BTS and BTC; the
        // flags written.
        BitReset,
        BitSet,
        BitComplement,
        // RDI, operand 0, and RCX, operand 1, as EDI and ECX: as many elements of Width
        // bits as RCX's 64 bits count stored at EDI on, of RAX, operand 2, by REP STOS;
        // or copied there from ESI, operand 2, by REP MOVS. Upward where the count is
        // positive, downward where it is negative, the direction flag set for it alone.
        // With 32-bit addressing, which wraps at 4 GB as the i386's does. Operand 3 is
        // the guest's memory at RDI, which it writes, and a fault there goes on at its
        // landing. The flags written.
        StoreString,
        MoveString,
        // As those, of as many elements as RCX's 64 bits count, a count that is not
        // negative: downward where the flags hold by the instruction's condition, which
        // it reads, and upward where they do not. The flags kept.
        StoreStringDownWhere,
        MoveStringDownWhere,
        // The bytes of the write marks' map, memory operand 3, at the pages from operand
        // 0's to operand 1's, both general registers, become GuestWrites::Written, where
        // operand 2, a general register or an immediate, is not zero: a loop of the encoder's, which leaves operand 0 past
        // operand 1. The flags written.
        MarkPages,
        // The general register operand 0, all 64 bits, becomes the host's flags whole,
        // their status bits where PUSHFQ has them; and the status flags become its. Of
        // LAHF and SAHF, EncoderEnvironment::StatusBytes, or of PUSHFQ and POPFQ,
        // through the host's stack, below the frame.
        ReadFlags,
        WriteFlags,
        // No code: where the block is entered, the flags become those it is entered with;
        // and where it leaves to a block linked to it, they are those it leaves with.
        EnterFlags,
        LeaveFlags,
        // The general register operand 0's bits 8 to 15 become the host's flags' low byte,
        // as LAHF has them, its other bits anything: read, never made the flags again, and
        // the flags left. LAHF where it is RAX; else RAX kept on the host's stack below the
        // frame, and EAX moved to it.
        ImageFlags,
        Count
    };

    constexpr std::size_t CodeCount = static_cast<std::size_t>(Code::Count);

    // The general registers whose bits 8 to 15 an instruction names as one, AH to BH:
    // RAX to RBX, numbered below this.
    constexpr std::uint8_t HighByteRegisters = 4;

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

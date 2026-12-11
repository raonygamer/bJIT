#pragma once

#include "bil/Builder.hpp"
#include "lift/i386/X87Constant.hpp"
#include "translate/DecodedInstruction.hpp"

#include <bjit/Memory.hpp>
#include <bjit/TranslationRule.hpp>

#include <Zydis/Zydis.h>

#include <cstdint>
#include <optional>
#include <span>

// The i386 lifter: guest instructions into bIL, over the slots of GuestLayout. Every read
// of guest state is a getstate and every write a setstate, as the instruction does them;
// keeping values in between is for bIL's passes, not the lifter.
//
// An instruction that leaves the status flags leaves them as one flagsof of its kind, over
// the operands its result is computed of: the flags' semantics are the kind's definition
// (bil/Flags.hpp), unspecified flags included, never computed flag by flag here.
namespace bjit::lift
{
    // The bIL type of an integer of width bits: 1, 8, 16, 32 or 64.
    bil::Type typeOfWidth(std::uint32_t width);

    enum class Outcome
    {
        Continue,
        EndBlock
    };

    // Instructions a translation rule translates: Count of them from Index, Context what the
    // rule was asked about them.
    struct RuleRun
    {
        std::uint32_t Index = 0;
        std::uint32_t Count = 0;
        const TranslationRule* Rule = nullptr;
        const TranslationContext* Context = nullptr;
    };

    // Lifts the instructions of one bIL block.
    class Lifter
    {
    public:
        // block's Layout must be guestLayout().
        explicit Lifter(bil::Block& block) noexcept :
            m_Block(block),
            m_Builder(block)
        {
        }

        // Lifts instructions, from the first, up to the first that ends the bIL block: a
        // control transfer, a call too, a repeated string instruction, or one the lifter
        // does not lift, which stops the thread there. Where they run out first, the block
        // jumps on to the address after the last. Returns how many it lifted. The runs of
        // rules, in order, are lifted as their rules' bIL, where they have it.
        std::uint32_t lift(std::span<const DecodedInstruction> instructions, std::span<const RuleRun> rules = {});

        // A block of one instruction at address that does not decode, which stops the
        // thread there.
        void undecodable(Address address);

    private:
        friend class RuleLifting;

        // The run's instructions, from instructions[run.Index], as its rule's bIL: what it
        // did, or nothing, having lifted nothing, where the rule has no bIL form or its bIL
        // is not one TranslationRule::translateIR allows.
        std::optional<Outcome> liftRule(std::span<const DecodedInstruction> instructions, const RuleRun& run);

        // Where an operand is: its memory address, computed once, for an operand that reads
        // and writes it.
        struct Place
        {
            const ZydisDecodedOperand* Operand;
            std::optional<bil::Value> Address;
        };

        Outcome liftInstruction(const DecodedInstruction& decoded);
        Outcome unsupported();

        bil::Builder& b() noexcept
        {
            return m_Builder;
        }

        const ZydisDecodedOperand& operand(std::uint32_t index) const noexcept
        {
            return m_Decoded->Operands[index];
        }

        const ZydisDecodedInstruction& instruction() const noexcept
        {
            return m_Decoded->Instruction;
        }

        Address address() const noexcept
        {
            return m_Decoded->Address;
        }

        Address next() const noexcept
        {
            return m_Decoded->next();
        }

        bool locked() const noexcept
        {
            return (instruction().attributes & ZYDIS_ATTRIB_HAS_LOCK) != 0;
        }

        // Whether the visible operands are the guest's general registers, immediates and
        // memory through them, flat or FS-relative.
        bool operandsSupported() const;

        // Values.
        bil::Value constant(std::uint32_t width, std::uint64_t value);
        bil::Value zeroExtend(bil::Value value, std::uint32_t width);
        bil::Value signExtend(bil::Value value, std::uint32_t width);
        bil::Value truncate(bil::Value value, std::uint32_t width);
        // The bit at index of value, as an i1.
        bil::Value bit(bil::Value value, std::uint32_t index);
        // An i1 as value's width, 0 or 1.
        bil::Value fromBit(bil::Value bit, std::uint32_t width);
        std::uint32_t widthOf(bil::Value value) const;

        // Registers: a general register of any width, as a value of that width.
        bil::Value readRegister(ZydisRegister reg);
        void writeRegister(ZydisRegister reg, bil::Value value);
        // The low width bits of general register slot.
        bil::Value readPart(std::uint32_t slot, std::uint32_t width);
        void writePart(std::uint32_t slot, bil::Value value);
        // The status flags, and new ones.
        bil::Value flags();
        void setFlags(bil::Value flags);
        // The flags an operation of kind leaves, of data, after the flags it takes where its
        // kind takes them.
        void setFlagsOf(bil::FlagsKind kind, std::initializer_list<bil::Value> data);
        bil::Value flagOf(bil::Flag flag);
        // An i1 slot of the x87 status word's conditions.
        void setStatusBit(std::uint32_t slot, bil::Value value);
        void setStatusBit(std::uint32_t slot, bool value);
        // Flags with some of them replaced, for the instructions whose flags no kind
        // defines (CLC, RCL, SHLD): each i1 at its flag.
        bil::Value withFlags(bil::Value base, std::initializer_list<std::pair<bil::Flag, bil::Value>> replaced);
        void replaceFlags(std::initializer_list<std::pair<bil::Flag, bil::Value>> replaced);
        // The flags become flags where the masked count is not zero, and stay where it is.
        void setFlagsUnlessZero(bil::Value count, bil::Value flags);

        // Operands.
        // A memory operand's guest address: flat, or past the KPCR where FS-relative.
        bil::Value address(const ZydisDecodedOperand& operand);
        static bil::Ordering ordering(const ZydisDecodedOperand& operand);
        // What a store knows of the memory operand's address: bil::ThroughStackPointer
        // where its base is ESP, not FS-relative, as the direct translator's marks take it.
        static std::uint32_t facts(const ZydisDecodedOperand& operand);
        Place place(const ZydisDecodedOperand& operand);
        // A register, memory or immediate operand's value in width bits, its own where
        // width is zero; an immediate is sign-extended or cut to it.
        bil::Value read(const Place& place, std::uint32_t width = 0);
        void write(const Place& place, bil::Value value);
        bil::Value readOperand(std::uint32_t index, std::uint32_t width = 0);

        // Whether the i386 condition code holds, as Jcc, SETcc and CMOVcc encode it.
        bil::Value condition(std::uint32_t code);

        // Stack.
        void push(bil::Value value);
        bil::Value pop(std::uint32_t width);

        // Arithmetic.cpp
        Outcome move();
        Outcome extend();
        Outcome loadAddress();
        Outcome exchange();
        Outcome binary();
        Outcome increment();
        Outcome negate();
        Outcome complement();
        Outcome multiply();
        Outcome widen(bool signedness);
        Outcome divide(bool signedness);
        Outcome exchangeAdd();
        Outcome compareExchange();
        Outcome bitTest();
        Outcome bitScan();
        Outcome byteSwap();
        Outcome convertAccumulator();
        Outcome setCondition();
        Outcome conditionalMove();
        Outcome translateByte();
        Outcome loadFlags();
        Outcome storeFlags();
        Outcome carryFlag();
        Outcome directionFlag();

        // Shift.cpp
        // The count of a shift or rotate, masked to 5 bits as the i386 masks it.
        bil::Value shiftCount(std::uint32_t index);
        // Whether count is a constant zero: the shift or rotate then writes nothing.
        bool isZeroCount(bil::Value count) const;
        Outcome shift();
        Outcome rotate();
        Outcome rotateThroughCarry();
        Outcome doubleShift();

        // String.cpp
        Outcome string();

        // Control.cpp
        std::optional<Address> branchTarget() const;
        Outcome conditionalBranch();
        Outcome jump();
        Outcome call();
        Outcome ret();
        Outcome pushOperand();
        Outcome popOperand();
        Outcome pushFlags();
        Outcome popFlags();
        Outcome pushAll();
        Outcome popAll();
        Outcome leave();
        Outcome readTimeStampCounter();

        // X87.cpp
        bil::Value floatConstant(double value);
        bil::Value stackTop();
        // ST(index), as the stack's top is where the operation runs: its value, and its
        // value written, which tags it valid. A value pushed, tagged valid, and count
        // registers popped, tagged empty.
        bil::Value readStack(std::uint32_t index);
        void writeStack(std::uint32_t index, bil::Value value);
        void popStack(std::uint32_t count);
        void pushStack(bil::Value value);
        // For what the stack's operations do not say: ST(index)'s number of the stack
        // whose top is top, modulo 8 where it is used; its value written with the tags
        // left; a physical register's tag set valid, or cleared empty; and the top moved
        // by, modulo 8, which returns the new one.
        bil::Value stackPosition(bil::Value top, std::uint32_t index);
        void storeStack(bil::Value top, std::uint32_t index, bil::Value value);
        void setTag(bil::Value position, bool valid);
        bil::Value moveTop(bil::Value top, std::int32_t by);
        // Around what reaches the registers by their physical numbers, or moves the top:
        // ST(0), the cached top, stored to its register, and loaded from the top's.
        void syncTop();
        void fillTop();
        // A float in memory, of 32, 64 or 80 bits, as an f64; and an f64 stored as one,
        // rounded in MXCSR. An f80 at memory, rounded to nearest.
        bil::Value loadReal(const ZydisDecodedOperand& operand);
        bil::Value loadExtended(bil::Value at, bil::Ordering order);
        void storeReal(bil::Value at, bil::Value value, std::uint32_t width, bil::Ordering order, std::uint32_t facts);
        bil::Value loadInteger(const ZydisDecodedOperand& operand);
        // An f64 operation, in MXCSR, at the precision the control word's PC sets; and
        // one at f64's, as the transcendentals compute.
        bil::Value rounded(bil::Opcode code, bil::Value left, bil::Value right);
        bil::Value unrounded(bil::Opcode code, bil::Value left, bil::Value right);
        bil::Value squareRoot(bil::Value value);
        // value at the precision the control word's PC sets.
        bil::Value atPrecision(bil::Value value);
        // An f64's sign bit.
        bil::Value signOf(bil::Value value);
        // The control word's rounding control, as FRound takes it.
        bil::Value roundingMode();
        void setConditions(bool c0, bool c1, bool c2, bool c3);
        // A comparison into C0 to C3, as FCOM does, and into EFLAGS, as FCOMI does.
        void compareStatus(bil::Value left, bil::Value right);
        void compareFlags(bil::Value left, bil::Value right);
        bil::Value statusWord();
        void setStatusWord(bil::Value status);
        void storeEnvironment(bil::Value at, bil::Ordering order, std::uint32_t facts);
        // A control word as FLDCW leaves it: bit 6 set, bits 13 to 15 clear, as the x87
        // reads them back.
        bil::Value controlWord(bil::Value loaded);
        void loadEnvironment(bil::Value at, bil::Ordering order);
        void initializeFPU();
        // The tag word's two bits for an x87 register holding value: valid, zero or special.
        bil::Value classTag(bil::Value value);
        void loadDecimal(const ZydisDecodedOperand& operand);
        void storeDecimal(const ZydisDecodedOperand& operand);
        void partialRemainder(bool nearest);
        void examine();
        Outcome x87();

        // Vector.cpp
        bil::Value readXMM(ZydisRegister reg);
        void writeXMM(ZydisRegister reg, bil::Value value);
        bil::Value readMM(ZydisRegister reg);
        void writeMM(ZydisRegister reg, bil::Value value);
        // What every MMX instruction does to the x87: TOP 0, and every register valid.
        void enterMMX();
        // An i64 as the low half of a v128 whose high half is zero, and a v128's low half.
        bil::Value toVector(bil::Value quadword);
        bil::Value lowHalf(bil::Value vector);
        // An MMX register, an XMM register's low half, or 64 bits of memory, as an i64.
        bil::Value quadwordOperand(const ZydisDecodedOperand& operand);
        // An XMM register, an MMX register in the low half, or bytes of memory from the
        // low lane up, the rest zero, as a v128.
        bil::Value vectorOperand(const ZydisDecodedOperand& operand, std::uint32_t bytes);
        // An XMM register's low lane, or a float in memory, as an f32.
        bil::Value floatOperand(const ZydisDecodedOperand& operand);
        // MXCSR's rounding control, as FRound takes it.
        bil::Value vectorRoundingMode();
        // SSE and MMX, and the instructions no other group lifts, which stop the thread.
        Outcome vector();

        bil::Block& m_Block;
        bil::Builder m_Builder;
        const DecodedInstruction* m_Decoded = nullptr;
    };
}

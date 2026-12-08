#pragma once

#include "execute/ThreadContext.hpp"
#include "translate/BlockLinker.hpp"
#include "translate/DecodedInstruction.hpp"
#include "translate/RegistersA64.hpp"
#include "translate/Translator.hpp"

#include <bjit/Memory.hpp>

#include <asmjit/a64.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <format>
#include <optional>
#include <span>
#include <vector>

// The A64 translation, one title instruction at a time, with the title's state where
// RegistersA64.hpp keeps it. Every title access is [X28, Wn, UXTW], Wn the title's 32-bit
// address, so identity and based addressing translate alike.
//
// NZCV holds the title's CF as C, or, right after a subtraction, as its inverse, which is
// what A64's subtractions leave: the translation tracks which, and puts CF back as C before
// anything outside the instruction's own code may read it. Flags that no later instruction
// of the block reads before writing are not computed; at the block's end they all may be.
// AF is not kept, so the instructions that read it are not translated.
//
// x86 orders every load and store but a store before a later load, A64 does not: accesses
// through other bases than ESP and EBP, which hold the title's own frames, are ordered with
// barriers, as load-acquire and store-release would need aligned addresses, and locked
// instructions are A64 atomics, which do too. Stores through other bases than ESP mark the
// pages they write in TitleWrites' map, after the store and with a release, as on x86-64.
namespace bjit::a64translation
{
    namespace a64 = asmjit::a64;
    using a64::CondCode;
    using a64::Gp;
    using asmjit::Imm;
    using asmjit::Label;
    using namespace a64regs;

    constexpr std::uint32_t StackIndex = ESP;
    constexpr std::uint32_t FrameIndex = 5;
    // A64's NOP, which a hook's branch replaces whole.
    constexpr std::uint32_t Nop = 0xD503201F;
    // B to the instruction after it, until BlockLinker links it.
    constexpr std::uint32_t UnlinkedJump = 0x14000001;
    // No title code lies at the address a retired return check accepts.
    constexpr std::uint32_t Nowhere = 0xFFFFFFFF;

    constexpr ZydisAccessedFlagsMask CarryFlag = ZYDIS_CPUFLAG_CF;
    constexpr ZydisAccessedFlagsMask ParityFlag = ZYDIS_CPUFLAG_PF;
    // The flags NZCV holds.
    constexpr ZydisAccessedFlagsMask ConditionFlags = ZYDIS_CPUFLAG_CF | ZYDIS_CPUFLAG_ZF | ZYDIS_CPUFLAG_SF | ZYDIS_CPUFLAG_OF;

    a64::Mem contextField(std::size_t offset);

    Imm condition(CondCode code);

    // A title general register as a ZydisRegister names it: its index in encoding order,
    // and the bits of it the name covers.
    struct TitleRegister
    {
        std::uint32_t Index;
        std::uint32_t Shift;
        std::uint32_t Width;
    };

    std::optional<TitleRegister> titleRegister(ZydisRegister reg);

    bool isTitleGPR32(ZydisRegister reg);

    Gp titleGPR32(ZydisRegister reg);

    std::uint32_t widthMask(std::uint32_t width);

    // The flags an instruction leaves written whatever its operands: a shift or rotate
    // by a count that may be zero leaves them as they were.
    ZydisAccessedFlagsMask writtenFlags(const DecodedInstruction& decoded);

    // For each of block's instructions, the flags the code after it may read before
    // writing them; all where it leaves the block.
    std::vector<ZydisAccessedFlagsMask> flagsLiveAfter(std::span<const DecodedInstruction> block);

    enum class Outcome
    {
        Continue,
        EndBlock
    };

    // The binary operations of the ALU, as the i386 sets the flags for them.
    enum class Operation
    {
        Add,
        Or,
        AddWithCarry,
        SubtractWithBorrow,
        And,
        Subtract,
        Xor,
        Compare,
        Test
    };

    enum class Atomic
    {
        Add,
        Subtract,
        And,
        Or,
        Xor,
        Exchange
    };

    // Emits the translation of one block.
    class BlockBuilder
    {
    public:
        BlockBuilder(a64::Assembler& assembler, void* exitStub, const HostFeatures& features, std::vector<CodeSpan>* spans) :
            m_Assembler(assembler),
            m_ExitStub(exitStub),
            m_Features(features),
            m_Spans(spans)
        {
        }

        // liveAfter is the flags the code after the instruction may read.
        Outcome translate(const DecodedInstruction& decoded, ZydisAccessedFlagsMask liveAfter);

        // Leaves the block for the dispatcher, which goes on at address.
        void exitTo(Address address);

        // Goes on to the block at address: through the dispatcher until it links the jump
        // to that block. See BlockLinker.
        void linkableExit(Address address);

        void stop(StopReason reason, Address address);

        // Puts the title's CF in C: what host code expects, and code where the
        // translation cannot know how it is kept.
        void canonicalize();

        // Emits the code the block runs only on its uncommon paths, after all the rest,
        // so that the common ones fall through, and the values its code loads after them.
        void finish();

        // The return checks' values, by their labels, once the code is placed.
        std::vector<Label> returnChecks() const;

    private:
        enum class ColdKind : std::uint8_t
        {
            // A direct call's: pushes the return frame and goes on to the callee.
            Call,
            // An indirect call's: pushes the return frame and goes on to the host code
            // in X16, which the call looked up. One for the block.
            IndirectCall,
            // A return to another address than the one after the call: looks it up.
            ReturnMiss,
            // DIV or IDIV by zero, or to a quotient too large: the #DE fault.
            DivideError,
        };

        struct ColdPath
        {
            Label Entry;
            ColdKind Kind;
            Address Target;
            bool CarryInverted;
        };

        struct Literal
        {
            Label At;
            std::uint32_t Value;
            bool ReturnCheck;
        };

        Label cold(ColdKind kind, Address target = 0);

        Label indirectCall();

        // After a linkable jump, which leads here until linked: leaves for the dispatcher,
        // which goes on at address and links the jump.
        void leaveUnlinked(Address address, Label jump);

        // X16 = what the table has for the title address in W15: the indirect entry that
        // checks that it is the target's, or the table's miss code, which leaves for the
        // dispatcher. See BlockLinker.
        void lookUp();

        // Goes on to the title address in W15.
        void indirectExit();

        Outcome unsupported();

        // The dispatcher keeps the counter at the Xbox CPU's rate, and goes on past it.
        Outcome readTimeStampCounter();

        // Whether the visible operands are what this translation handles: the title's
        // general registers, immediates, and memory through them, flat or FS-relative.
        bool operandsSupported() const;

        // The flags the code after the instruction may read.
        bool conditionsLive() const;

        bool parityLive() const;

        bool carryLive() const;

        // Makes C the title's CF, or its inverse.
        void setCarry(bool inverted);

        // The A64 condition for the i386 condition code in an instruction's low opcode
        // bits, but for the parity ones, which have none.
        CondCode conditionOf(std::uint32_t code);

        static bool isParityCondition(std::uint32_t code);

        // out's bit 0 = whether the parity register's low byte has an odd number of ones,
        // which is PF's inverse.
        void oddParity(const Gp& out);

        // W17 = the title's 32-bit address of a memory operand, wrapping as the title's
        // does, with FS's base where the operand is FS-relative and segment says to add it.
        void address(const ZydisDecodedOperand& operand, bool segment = true);

        // out = in + value, in 32 bits, without the flags.
        void addImmediate(const Gp& out, const Gp& in, std::int64_t value);

        // Whether an access may go unordered: one to the title's stack or frames, which
        // other threads do not share.
        static bool relaxed(const ZydisDecodedOperand& operand);

        static a64::Mem titleMemory(const Gp& address);

        // Loads width bits at the title address in W17 into out, zero-extended. An
        // ordered load is followed by a barrier that keeps later loads and stores after
        // it. Load-acquire would need the address aligned, which the i386 does not.
        void load(const Gp& out, std::uint32_t width, bool unordered);

        // Stores value's low width bits at the title address in W17. An ordered store
        // comes after a barrier that keeps earlier stores before it; earlier loads are
        // kept before it by their own.
        void store(const Gp& value, std::uint32_t width, bool unordered);

        // Marks the pages of a store of size bytes at the title address in address: the
        // one of its first byte, and of its last, the same one unless it crossed into the
        // next. After the store, and released, so that whoever sees a mark sees what was
        // written. See TitleWrites.
        void markWritten(const Gp& address, std::uint32_t size);

        // An operand's value, its low width bits zero-extended: in scratch, or where a
        // 32-bit title register is, that register. A memory operand's address is in W17.
        Gp value(const ZydisDecodedOperand& operand, const Gp& scratch, std::uint32_t width);

        // Where to compute an operand's new value: the 32-bit title register it is, or
        // scratch.
        static Gp destination(const ZydisDecodedOperand& operand, const Gp& scratch);

        // Writes value's low width bits to a register or memory operand, whose address is
        // in W17, and marks the pages a store wrote.
        void write(const ZydisDecodedOperand& operand, const Gp& value, std::uint32_t width);

        // Writes the low width bits of value to the title register index.
        void writeRegister(std::uint32_t index, const Gp& value, std::uint32_t width, std::uint32_t shift = 0);

        // EAX in width bits, AL, AX or EAX, zero-extended.
        Gp accumulator(const Gp& scratch, std::uint32_t width);

        bool locked() const;

        // out = lhs operation rhs in width's low bits, lhs and rhs zero-extended, with the
        // flags as the i386 sets them where the code after reads them. Uses W9 to W11 and
        // W16.
        void arithmetic(Operation operation, std::uint32_t width, const Gp& out, const Gp& lhs, const Gp& rhs);

        // ADC or SBB in 8 or 16 bits, with the flags, which come from the full 32-bit
        // result: its bit width is the carry or borrow out.
        void narrowCarry(Operation operation, std::uint32_t width, const Gp& out, const Gp& lhs, const Gp& rhs);

        // NZCV from a result in width's low bits, the carry in carry's bit 0 and the
        // overflow in overflow's. Uses W10 and X10.
        void setConditions(const Gp& result, std::uint32_t width, const Gp& carry, const Gp& overflow);

        // Replaces C and V, keeping N and Z, with the bit 0 of carry and of overflow.
        void setCarryOverflow(const Gp& carry, const Gp& overflow);

        // Replaces C with bit 0 of carry, keeping the rest.
        void setCarryFrom(const Gp& carry);

        void setCarryFlag(bool set);

        // An atomic operation on the title memory at W17, as a locked instruction does:
        // old = what was there, value the operand. Uses W8, W11 and X16.
        void atomic(Atomic kind, std::uint32_t width, const Gp& old, const Gp& operand);

        // Compares the title memory at W17 with expected, zero-extended, and stores
        // desired there where they match, atomically: old = what was there. Uses W8, W11
        // and X16.
        void atomicCompareExchange(std::uint32_t width, const Gp& old, const Gp& expected, const Gp& desired);

        static std::optional<Atomic> atomicOf(Operation operation);

        Outcome binary(Operation operation);

        // INC and DEC, which keep CF.
        Outcome increment(Operation operation);

        Outcome negate();

        Outcome complement();

        Outcome move();

        // MOVZX and MOVSX.
        Outcome extend();

        Outcome loadAddress();

        Outcome exchange();

        Outcome exchangeAdd();

        Outcome compareExchange();

        // The count of a shift or rotate: its immediate, masked as the i386 masks it, or
        // none where it is CL, which is then in W3, masked.
        std::optional<std::uint32_t> shiftCount(const ZydisDecodedOperand& count);

        // SHL, SHR and SAR, in 64 bits, so that the last bit out is kept.
        Outcome shift();

        // ROL and ROR, on the value repeated across 32 bits, so that a 32-bit rotate
        // rotates it in its width. They write CF and OF only.
        Outcome rotate();

        // SHLD and SHRD in 32 bits, through the two operands joined in 64.
        Outcome doubleShift();

        // CF and OF from W5, set where the product did not fit; the rest are undefined.
        void setProductFlags();

        // IMUL with two or three operands: the product's low half.
        Outcome multiply();

        // MUL and IMUL with one operand: the accumulator times it, into the accumulator
        // and, past 8 bits, EDX's part.
        Outcome widen(bool signedness);

        // DIV and IDIV: the accumulator and, past 8 bits, EDX's part, by the operand. A
        // zero divisor or a quotient past the width is the #DE fault, before anything
        // changes. The flags are undefined, and kept.
        Outcome divide(bool signedness);

        // BT, BTS, BTR and BTC: CF is the bit; the rest are undefined, but ZF, which is
        // kept.
        Outcome bitTest();

        // BSF and BSR: ZF is whether the operand is zero, which leaves the target as it
        // was; the rest are undefined.
        Outcome bitScan();

        Outcome setCondition();

        Outcome conditionalMove();

        // XLAT: AL = the byte at EBX + AL.
        Outcome translateByte();

        // LAHF: AH = SF, ZF, AF, PF and CF, in EFLAGS' places.
        Outcome loadFlags();

        // SAHF: SF, ZF, PF and CF from AH; OF is kept.
        Outcome storeFlags();

        Outcome setDirection(bool set);

        // MOVS, STOS, LODS, CMPS and SCAS, repeated or not. The elements go unordered
        // among themselves, as the i386's fast strings do, between barriers.
        Outcome string();

        void loadElement(const Gp& out, const a64::Mem& memory, std::uint32_t width);

        void storeElement(const Gp& value, const a64::Mem& memory, std::uint32_t width);

        // Stack operations: ESP is W23, and the stack is the title's memory.
        static a64::Mem stackSlot();

        void pushValue(const Gp& value);

        Outcome push();

        Outcome pop();

        Outcome pushFlags();

        Outcome popFlags();

        // EAX, ECX, EDX, EBX, the original ESP, EBP, ESI, EDI, from the top down.
        Outcome pushAll();

        Outcome popAll();

        std::optional<Address> branchTarget() const;

        Outcome conditionalBranch();

        Outcome jump();

        // W15 = the first operand's value, the target of an indirect branch.
        void loadTarget();

        // A host call too, so that the title's return is a host return, which the
        // processor predicts: BL to code that pushes the return frame and goes on to the
        // callee, through a linkable jump or the table. The block goes on after it,
        // where the return lands: see returnCheck.
        Outcome call();

        // Where a call returns, with the title address the return came back to in W15: on
        // in the block where it is the one after the call, else to what the table has
        // for it. The value it is checked against is a literal, which retiring the block
        // replaces. The flags are the callee's, and stay.
        void returnCheck();

        // Returns as the host does, to the return check of the call that made the return
        // frame, or to the sentinel, with the return address in W15.
        Outcome ret();

        // Records the code emitted while it lives as a span of part.
        class SpanScope
        {
        public:
            SpanScope(BlockBuilder& builder, CodePart part) noexcept :
                m_Builder(builder),
                m_Start(builder.m_Assembler.offset()),
                m_Part(part)
            {
            }

            ~SpanScope()
            {
                const std::size_t end = m_Builder.m_Assembler.offset();
                if (m_Builder.m_Spans && end > m_Start)
                {
                    m_Builder.m_Spans->push_back({ static_cast<std::uint32_t>(m_Start - IndirectEntrySize), static_cast<std::uint32_t>(end - IndirectEntrySize), m_Part });
                }
            }

            SpanScope(const SpanScope&) = delete;
            SpanScope& operator=(const SpanScope&) = delete;

        private:
            BlockBuilder& m_Builder;
            std::size_t m_Start;
            CodePart m_Part;
        };

        a64::Assembler& m_Assembler;
        void* m_ExitStub;
        const HostFeatures& m_Features;
        std::vector<CodeSpan>* m_Spans;
        std::vector<ColdPath> m_Cold;
        std::vector<Literal> m_Literals;
        Label m_IndirectCall;
        // Whether C holds the title's CF inverted, as subtractions leave it.
        bool m_CarryInverted = false;
        ZydisAccessedFlagsMask m_Live = ArithmeticFlags;
        const ZydisDecodedInstruction* m_Instruction = nullptr;
        const ZydisDecodedOperand* m_Operands = nullptr;
        Address m_Address = 0;
        Address m_Next = 0;
    };

    // The code before the block's own, IndirectEntrySize bytes long: the indirect entry,
    // which falls through to the block's code where W15 is entry, after the code that
    // leaves through the context's IndirectMiss where it is not. Neither touches the
    // flags. Returns the entry's offset. Bytes not run are BRK.
    std::size_t emitIndirectEntry(a64::Assembler& assembler, Address entry);
}

#pragma once

#include "execute/ThreadContext.hpp"
#include "translate/BlockLinker.hpp"
#include "translate/DecodedInstruction.hpp"
#include "translate/Translator.hpp"
#include "translate/X87Helper.hpp"
#include "translate/aarch64/Registers.hpp"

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

// The aarch64 translation, one guest instruction at a time, with the guest's state where
// aarch64/Registers.hpp keeps it. Every guest access is [X28, Wn, UXTW], Wn the guest's 32-bit
// address, so identity and based addressing translate alike.
//
// NZCV holds the guest's CF as C, or, right after a subtraction, as its inverse, which is
// what aarch64's subtractions leave: the translation tracks which, and puts CF back as C before
// anything outside the instruction's own code may read it. Flags that no later instruction
// of the block reads before writing are not computed; at the block's end they all may be.
// AF is not kept, so the instructions that read it are not translated.
//
// x86 orders every load and store but a store before a later load, aarch64 does not: accesses
// through other bases than ESP and EBP, which hold the guest's own frames, are ordered with
// barriers, as load-acquire and store-release would need aligned addresses, and locked
// instructions are aarch64 atomics, which do too. Stores through other bases than ESP mark the
// pages they write in GuestWrites' map, after the store and with a release, as on amd64.
namespace bjit::aarch64translation
{
    namespace a64 = asmjit::a64;
    using a64::CondCode;
    using a64::Gp;
    using asmjit::Imm;
    using asmjit::Label;
    using namespace aarch64regs;

    constexpr std::uint32_t StackIndex = ESP;
    constexpr std::uint32_t FrameIndex = 5;
    // aarch64's NOP, which a hook's branch replaces whole.
    constexpr std::uint32_t Nop = 0xD503201F;
    // No guest code lies at the address a retired return check accepts.
    constexpr std::uint32_t Nowhere = 0xFFFFFFFF;

    constexpr ZydisAccessedFlagsMask CarryFlag = ZYDIS_CPUFLAG_CF;
    constexpr ZydisAccessedFlagsMask ParityFlag = ZYDIS_CPUFLAG_PF;
    // The flags NZCV holds.
    constexpr ZydisAccessedFlagsMask ConditionFlags = ZYDIS_CPUFLAG_CF | ZYDIS_CPUFLAG_ZF | ZYDIS_CPUFLAG_SF | ZYDIS_CPUFLAG_OF;

    a64::Mem contextField(std::size_t offset);

    // Branches to the execution stub whose address the context holds at offset: ExitStub,
    // HookStub or CallStub. Through X17, since the stub may be out of B's reach.
    void branchToStub(a64::Assembler& assembler, std::size_t offset);

    Imm condition(CondCode code);

    // A guest general register as a ZydisRegister names it: its index in encoding order,
    // and the bits of it the name covers.
    struct GuestRegister
    {
        std::uint32_t Index;
        std::uint32_t Shift;
        std::uint32_t Width;
    };

    std::optional<GuestRegister> guestRegister(ZydisRegister reg);

    bool isGuestGPR32(ZydisRegister reg);

    Gp guestGPR32(ZydisRegister reg);

    std::uint32_t widthMask(std::uint32_t width);

    // XMM, MMX and x87 registers.
    bool isVectorRegister(ZydisRegister reg);

    // The host register an XMM or MMX register is in.
    a64::Vec vectorRegister(ZydisRegister reg);

    // v as a scalar of bytes: B, H, S, D or Q.
    a64::Vec sized(const a64::Vec& v, std::uint32_t bytes);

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
        BlockBuilder(a64::Assembler& assembler, const HostFeatures& features, std::vector<CodeSpan>* spans) :
            m_Assembler(assembler),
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

        // Puts the guest's CF in C: what host code expects, and code where the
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

        // A linkable jump to the guest's address, as BlockLinker expects it: a B that leads
        // to code leaving for the dispatcher until it is linked, which goes on at address
        // and links the jump, followed by its far form, for a target out of the B's reach:
        // an LDR of the 8-aligned literal after it and a BR.
        void linkableJump(Address address);

        // X16 = what the table has for the guest address in W15: the indirect entry that
        // checks that it is the target's, or the table's miss code, which leaves for the
        // dispatcher. See BlockLinker.
        void lookUp();

        // Goes on to the guest address in W15.
        void indirectExit();

        Outcome unsupported();

        // The dispatcher keeps the counter at the Xbox CPU's rate, and goes on past it.
        Outcome readTimeStampCounter();

        // Whether the visible operands are what this translation handles: the guest's
        // general, XMM, MMX and x87 registers, immediates, and memory through general
        // registers, flat or FS-relative.
        bool operandsSupported() const;

        // Whether a visible operand is an XMM or MMX register.
        bool usesVectorRegisters() const;

        // The flags the code after the instruction may read.
        bool conditionsLive() const;

        bool parityLive() const;

        bool carryLive() const;

        // Makes C the guest's CF, or its inverse.
        void setCarry(bool inverted);

        // The aarch64 condition for the i386 condition code in an instruction's low opcode
        // bits, but for the parity ones, which have none.
        CondCode conditionOf(std::uint32_t code);

        static bool isParityCondition(std::uint32_t code);

        // out's bit 0 = whether the parity register's low byte has an odd number of ones,
        // which is PF's inverse.
        void oddParity(const Gp& out);

        // W17 = the guest's 32-bit address of a memory operand, wrapping as the guest's
        // does, with FS's base where the operand is FS-relative and segment says to add it.
        void address(const ZydisDecodedOperand& operand, bool segment = true);

        // out = in + value, in 32 bits, without the flags.
        void addImmediate(const Gp& out, const Gp& in, std::int64_t value);

        // Whether an access may go unordered: one to the guest's stack or frames, which
        // other threads do not share.
        static bool relaxed(const ZydisDecodedOperand& operand);

        static a64::Mem guestMemory(const Gp& address);

        // Loads width bits at the guest address in W17 into out, zero-extended. An
        // ordered load is followed by a barrier that keeps later loads and stores after
        // it. Load-acquire would need the address aligned, which the i386 does not.
        void load(const Gp& out, std::uint32_t width, bool unordered);

        // Stores value's low width bits at the guest address in W17. An ordered store
        // comes after a barrier that keeps earlier stores before it; earlier loads are
        // kept before it by their own.
        void store(const Gp& value, std::uint32_t width, bool unordered);

        // Marks the pages of a store of size bytes at the guest address in address: the
        // one of its first byte, and of its last, the same one unless it crossed into the
        // next. After the store, and released, so that whoever sees a mark sees what was
        // written. See GuestWrites.
        void markWritten(const Gp& address, std::uint32_t size);

        // An operand's value, its low width bits zero-extended: in scratch, or where a
        // 32-bit guest register is, that register. A memory operand's address is in W17.
        Gp value(const ZydisDecodedOperand& operand, const Gp& scratch, std::uint32_t width);

        // Where to compute an operand's new value: the 32-bit guest register it is, or
        // scratch.
        static Gp destination(const ZydisDecodedOperand& operand, const Gp& scratch);

        // Writes value's low width bits to a register or memory operand, whose address is
        // in W17, and marks the pages a store wrote.
        void write(const ZydisDecodedOperand& operand, const Gp& value, std::uint32_t width);

        // Writes the low width bits of value to the guest register index.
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

        // An atomic operation on the guest memory at W17, as a locked instruction does:
        // old = what was there, value the operand. Uses W8, W11 and X16.
        void atomic(Atomic kind, std::uint32_t width, const Gp& old, const Gp& operand);

        // Compares the guest memory at W17 with expected, zero-extended, and stores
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

        // RCL and RCR: the operand and CF rotated together. They write CF and OF only.
        Outcome rotateThroughCarry();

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

        // Stack operations: ESP is W23, and the stack is the guest's memory.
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

        // A host call too, so that the guest's return is a host return, which the
        // processor predicts: BL to code that pushes the return frame and goes on to the
        // callee, through a linkable jump or the table. The block goes on after it,
        // where the return lands: see returnCheck.
        Outcome call();

        // Where a call returns, with the guest address the return came back to in W15: on
        // in the block where it is the one after the call, else to what the table has
        // for it. The value it is checked against is a literal, which retiring the block
        // replaces. The flags are the callee's, and stay.
        void returnCheck();

        // Returns as the host does, to the return check of the call that made the return
        // frame, or to the sentinel, with the return address in W15.
        Outcome ret();

        // SSE and MMX: see aarch64/BlockBuilderVector.cpp.
        Outcome vector();

        // Loads bytes at the guest address in W17 into out, zeroing the rest of it, ordered
        // as load orders.
        void loadVector(const a64::Vec& out, std::uint32_t bytes, bool unordered);

        // Stores value's low bytes at the guest address in W17, which operand addresses, as
        // store orders, and marks the pages written.
        void storeVector(const a64::Vec& value, std::uint32_t bytes, const ZydisDecodedOperand& operand);

        // A register operand's host register, or a memory operand's bytes loaded into scratch.
        a64::Vec vectorSource(const ZydisDecodedOperand& operand, const a64::Vec& scratch, std::uint32_t bytes);

        // ZF, PF and CF from comparing two scalars, as COMISS sets them, OF and SF clear, where
        // the code after reads them. Uses W0 to W2.
        void compareFlags(const a64::Vec& lhs, const a64::Vec& rhs);

        // result, value converted to a width-bit integer by FCVTZS into 64 bits, becomes the
        // integer indefinite where value is NaN or the integer does not fit, as the i386
        // converts. Uses X16 and V7, and leaves NZCV as it is.
        void integerIndefinite(const Gp& result, const a64::Vec& value, std::uint32_t width);

        // x87: see aarch64/BlockBuilderX87.cpp.
        Outcome x87();

        // W9 = TOP.
        void loadTop();

        // ST(index), at TOP in W9, through scratch's 64 bits: ST(0) is the context's ST0, the
        // stack's cached top.
        a64::Mem stackRegister(std::uint32_t index, const Gp& scratch);

        // TOP += by, in W9 and the context, as pushes (by < 0) or pops (by > 0) move it: the
        // registers pushed to hold a value, and those popped are empty. Uses W13 and W16.
        void moveTop(std::int32_t by);
        // ST0 to the register TOP in W9 numbers, and from it. Use X13 and X16.
        void syncTop();
        void fillTop();

        // TOP += by, the tags left as they are, as FINCSTP and FDECSTP move it.
        void shiftTop(std::int32_t by);

        // The tags of count registers from ST(from), at TOP in W9: valid or empty. Uses W13
        // and W16.
        void markTags(std::uint32_t from, std::uint32_t count, bool valid);

        // A memory operand's single or double, as a double in out. Uses W16 and W17.
        void loadReal(const ZydisDecodedOperand& operand, const a64::Vec& out);

        // A memory operand's 16, 32 or 64-bit integer, as a double in out. Uses X0, W16 and
        // W17.
        void loadInteger(const ZydisDecodedOperand& operand, const a64::Vec& out);

        // out = in rounded to an integer as the control word's rounding control says, without
        // touching NZCV. Uses W16.
        void roundAsControl(const a64::Vec& out, const a64::Vec& in);

        // An arithmetic result in value rounded to the control word's precision, without
        // touching NZCV. Uses X16 and X17.
        void roundAsPrecision(const a64::Vec& value);

        // C0, C2 and C3 from comparing two doubles, as FCOM sets them; C1 clear. Uses W1 to W5
        // and V2 to V5.
        void statusCompare(const a64::Vec& lhs, const a64::Vec& rhs);

        // Calls helper, with the guest memory at W17 where memory says, keeping the guest's
        // state that a host call does not.
        void callHelper(x87helpers::Helper helper, bool memory);

        // An instruction helper does, on its memory operand if it has one, which marks the
        // pages of the writes bytes it writes there.
        Outcome helperOn(x87helpers::Helper helper, std::uint32_t writes);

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
        const HostFeatures& m_Features;
        std::vector<CodeSpan>* m_Spans;
        std::vector<ColdPath> m_Cold;
        std::vector<Literal> m_Literals;
        Label m_IndirectCall;
        // Whether C holds the guest's CF inverted, as subtractions leave it.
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

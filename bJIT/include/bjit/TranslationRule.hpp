#pragma once

#include <bjit/Memory.hpp>

#include <Zydis/Zydis.h>
#include <asmjit/x86.h>

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

namespace bjit
{
    // Identifies a translation rule, to remove it with Recompiler::removeTranslationRule.
    // Never zero, and not reused.
    enum class TranslationRuleID : std::uint64_t
    {
    };

    // One guest instruction of a block, as the translator decoded it.
    struct DecodedInstruction
    {
        bjit::Address Address = 0;
        ZydisDecodedInstruction Instruction{};
        std::array<ZydisDecodedOperand, ZYDIS_MAX_OPERAND_COUNT> Operands{};
        // Its translation starts with a patch point, where a hook may change anything.
        bool Watched = false;
        // Its translation starts by running its instruction hooks, which may change anything.
        bool Hooked = false;
        // A translation rule translates it, alone or with others around it.
        bool Ruled = false;

        // Whether host code may see and change the guest's state before it runs: nothing
        // the translation keeps outside the guest's registers and memory lives across it.
        bool barrier() const noexcept
        {
            return Watched || Hooked;
        }

        // The address of the instruction after it.
        bjit::Address next() const noexcept
        {
            return Address + Instruction.length;
        }
    };

    // What a translation rule sees of the block being translated, at one of its
    // instructions: the block decoded whole, from its entry up to the instruction that ends
    // it, and how the translator translates it. It lives for one call of the rule.
    class TranslationContext
    {
    public:
        // The block's instructions, and the index of the one the rule is asked about.
        virtual std::span<const DecodedInstruction> block() const noexcept = 0;
        virtual std::uint32_t index() const noexcept = 0;

        const DecodedInstruction& instruction() const noexcept
        {
            return block()[index()];
        }

        // The instruction count instructions on from this one, if the block has it.
        const DecodedInstruction* at(std::uint32_t offset) const noexcept
        {
            const std::span<const DecodedInstruction> instructions = block();
            const std::size_t position = std::size_t{ index() } + offset;
            return position < instructions.size() ? &instructions[position] : nullptr;
        }

        // Whether the guest's memory is based: see GuestAddressing. Memory operands then
        // add R12, the base, to the guest's 32-bit address.
        virtual bool based() const noexcept = 0;

        // Whether the code after the count instructions from this one may read the
        // arithmetic flags before writing them, as they are left after the last; where it
        // may not, a translation may leave them as anything.
        virtual bool flagsLiveAfter(std::uint32_t count) const = 0;

    protected:
        ~TranslationContext() = default;
    };

    // What a translation rule emits a translation with, at the instructions it took.
    //
    // The code runs as translated code does: the guest's EAX to EDI in the host's 32-bit
    // registers, zero-extended, but for ESP, which is in R9 (with based memory, ESP plus
    // the base); R15 holds the thread's context, and R12 the base where memory is based.
    // XMM8 holds the guest's ST(0), its other x87 registers being in the context, see
    // docs/x87.md: popX87 pops them. The code may use R11, R13 and R14 and XMM9 to XMM15 as
    // it likes, and R12 where memory is not based; it changes the guest's registers,
    // memory and flags as the instructions it translates would, and no other register.
    // The host's stack is RSP, which holds return frames: the code may push and pop on it,
    // leaving it as it found it. MXCSR is the guest's. The host's x87 is the host's: the
    // code may compute with it, leaving it empty, as it found it.
    class TranslationEmitter : public TranslationContext
    {
    public:
        virtual asmjit::x86::Assembler& assembler() noexcept = 0;

        // The host register a guest general register is in, in the size given, from 8 to
        // 32 bits: ESP's is R9's low half.
        virtual asmjit::x86::Gp hostRegister(ZydisRegister reg) const = 0;

        // A memory operand of one of the instructions, as the host reaches it, in its
        // size; none where it cannot be, as through a segment other than the flat ones. It
        // may emit code that computes the address into R13 first, so it is asked for right
        // before the access, where the registers it uses hold the values they would.
        virtual std::optional<asmjit::x86::Mem> memory(const ZydisDecodedOperand& operand) = 0;

        // Marks the pages a store through memory, a memory operand of one of the
        // instructions, wrote: after the store, where the registers it uses hold the values
        // they had for it. Stores through ESP need none, as the stack is not tracked. Uses
        // R10, R8 and R11, and leaves the flags as they are. False where it cannot.
        virtual bool markWritten(const ZydisDecodedOperand& memory) = 0;

        // bytes, placed with the block's code at alignment, as the code reads them.
        virtual asmjit::x86::Mem constant(std::span<const std::byte> bytes, std::uint32_t alignment) = 0;

        // Pops count registers off the guest's x87 stack, as FSTP ST(0) does, tagging them
        // empty: XMM8 then holds the new ST(0). Uses R11 and R14 and changes the flags.
        virtual void popX87(std::uint32_t count) = 0;

        // Ends the block: goes on at the guest's address, as a jump there would.
        virtual void jumpTo(Address address) = 0;
        // Ends the block: returns from the guest's function, as RET release would.
        virtual void returnFromFunction(std::uint16_t release) = 0;

    protected:
        ~TranslationEmitter() = default;
    };

    // The types of the values a rule's bIL computes with: integers of 1 to 64 bits, and
    // floats, held as their bits.
    enum class IRType : std::uint8_t
    {
        I1,
        I8,
        I16,
        I32,
        I64,
        F32,
        F64,
        // The x87's 80-bit extended float.
        F80
    };

    // A value of a rule's bIL, as its emitter numbers it.
    struct IRValue
    {
        std::uint32_t Index = 0;
    };

    // What a rule's bIL computes from values.
    enum class IROperation : std::uint8_t
    {
        // Of two integers of one type, shifts by the right one modulo its width.
        Add,
        Sub,
        Mul,
        And,
        Or,
        Xor,
        ShiftLeft,
        ShiftRight,
        ShiftRightArithmetic,
        // Of one integer.
        Neg,
        Not,
        // I1 comparisons of two integers of one type.
        Equal,
        NotEqual,
        LessUnsigned,
        LessEqualUnsigned,
        LessSigned,
        LessEqualSigned,
        // Of two floats of one type, rounded to nearest, ties to even.
        FAdd,
        FSub,
        FMul,
        FDiv,
        // Of one float.
        FNeg,
        FAbs,
        FSqrt,
        FSin,
        FCos,
        // I1 comparisons of two floats of one type, false where either is NaN but for
        // FCmpUnordered, which is whether one is.
        FCmpEqual,
        FCmpLess,
        FCmpLessEqual,
        FCmpUnordered
    };

    // A value to another type.
    enum class IRConversion : std::uint8_t
    {
        // Integers to wider and narrower ones.
        ZeroExtend,
        SignExtend,
        Truncate,
        // A float truncated toward zero to a signed integer, its most negative value where
        // it is NaN or out of range; a signed integer to a float, rounded to nearest; a
        // float to the other float type, rounded to nearest.
        FloatToInteger,
        IntegerToFloat,
        FloatToFloat,
        // The bits as a type of the same width.
        Bitcast
    };

    // How a float is rounded to an integer, as a float.
    enum class IRRounding : std::uint8_t
    {
        Nearest,
        Down,
        Up,
        TowardZero
    };

    // What a translation rule emits bIL with, at the instructions it took: the same on
    // every host, and wherever the translator lifts guest code, interpreted or lowered.
    //
    // The values are of one block, computed in order; the guest's state changes only where
    // the rule writes it, and the block ends where the rule ends it or goes on after the
    // instructions. Values given to an operation must be of the types it takes: a rule
    // whose bIL is not, or that ends nowhere though its last instruction ends the block, is
    // not used, and its instructions are translated as they are.
    class IREmitter : public TranslationContext
    {
    public:
        virtual IRValue constant(IRType type, std::uint64_t bits) = 0;

        IRValue constant(double value)
        {
            return constant(IRType::F64, std::bit_cast<std::uint64_t>(value));
        }

        IRValue constant(float value)
        {
            return constant(IRType::F32, std::bit_cast<std::uint32_t>(value));
        }

        virtual IRValue unary(IROperation operation, IRValue value) = 0;
        virtual IRValue binary(IROperation operation, IRValue left, IRValue right) = 0;
        // ifSet where the I1 condition is set, otherwise otherwise.
        virtual IRValue select(IRValue condition, IRValue ifSet, IRValue otherwise) = 0;
        virtual IRValue convert(IRConversion conversion, IRType type, IRValue value) = 0;
        // A float rounded to an integer, of its type.
        virtual IRValue round(IRValue value, IRRounding rounding) = 0;

        // A guest general register, EAX to EDI or a part of one, as an integer of its width,
        // and a new value for it.
        virtual IRValue readRegister(ZydisRegister reg) = 0;
        virtual void writeRegister(ZydisRegister reg, IRValue value) = 0;

        // The x87 stack: ST(index) as an F64, a new value for it, which tags it valid, and
        // pushing and popping, which tags the registers popped empty.
        virtual IRValue readX87(std::uint32_t index) = 0;
        virtual void writeX87(std::uint32_t index, IRValue value) = 0;
        virtual void pushX87(IRValue value) = 0;
        virtual void popX87(std::uint32_t count) = 0;

        // A memory operand of one of the instructions, of type, and a store to it, whose
        // pages are marked written.
        virtual IRValue load(IRType type, const ZydisDecodedOperand& memory) = 0;
        virtual void store(const ZydisDecodedOperand& memory, IRValue value) = 0;

        // Ends the block: goes on at the guest's address, as a jump there would; returns
        // from the guest's function, as RET release would.
        virtual void jumpTo(Address address) = 0;
        virtual void returnFromFunction(std::uint16_t release) = 0;

    protected:
        ~IREmitter() = default;
    };

    // Translates guest instructions in its own way, in place of the translator's: for
    // instructions that run faster another way, or patterns of them. The translator asks
    // the rules, in the order they were added, about each instruction of each block it
    // translates; the first to take it translates it, and those it takes with it.
    //
    // match and translate run on the thread that translates the block, possibly several
    // at once; they must not call into the Recompiler. They see the block as it is, so they
    // decide by what they see: the same block always gets the same answer.
    class TranslationRule
    {
    public:
        virtual ~TranslationRule() = default;

        // A name for logs and code maps.
        virtual std::string_view name() const noexcept = 0;

        // How many instructions, from the context's on, the rule translates, at least one;
        // zero where it does not translate the context's. Only the first may be hooked or
        // watched, as their hooks run before the rule's code. None may be a call; only the
        // last may end the block, and translate ends it then. A count the block does not
        // have, or that breaks these, is taken as zero.
        virtual std::uint32_t match(const TranslationContext& context) const = 0;

        // Emits the translation of the count instructions match took, from the emitter's,
        // as amd64 code. Where the last ends the block, the translation ends it, through
        // jumpTo or returnFromFunction; elsewhere the block goes on after them, unless it
        // ends it. Returns false, having emitted nothing, where it has no such translation
        // here, for translateIR's to be used; the default.
        virtual bool translate(TranslationEmitter& emitter, std::uint32_t count) const
        {
            static_cast<void>(emitter);
            static_cast<void>(count);
            return false;
        }

        // The same translation as bIL, which runs on every host and wherever the translator
        // lifts guest code: lowered (ExecutionMode::Lowered) or interpreted. Code translated
        // directly takes only translate's, and leaves the instructions of a rule that has
        // only this one as they are. Returns false, having emitted nothing, where it has
        // none; the default. A rule has at least one of the two.
        virtual bool translateIR(IREmitter& emitter, std::uint32_t count) const
        {
            static_cast<void>(emitter);
            static_cast<void>(count);
            return false;
        }
    };
}

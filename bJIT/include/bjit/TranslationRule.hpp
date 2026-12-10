#pragma once

#include <bjit/Backend.hpp>
#include <bjit/Memory.hpp>

#include <Zydis/Zydis.h>
#include <asmjit/x86.h>

#include <array>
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

    // What a translation rule emits a translation with, at the instructions it took: the
    // backend's assembler, which emits the backend's code. A rule emits for the backends
    // it knows, and declines the others.
    //
    // On amd64, the code runs as translated code does: the guest's EAX to EDI in the host's
    // 32-bit registers, zero-extended, but for ESP, which is in R9 (with based memory, ESP
    // plus the base); R15 holds the thread's context, and R12 the base where memory is
    // based. The code may use R11, R13 and R14 and XMM8 to XMM15 as it likes, and R12
    // where memory is not based; it changes the guest's registers, memory and flags as the
    // instructions it translates would, and no other register. The host's stack is RSP,
    // which holds return frames: the code may push and pop on it, leaving it as it found
    // it. MXCSR and the x87 control word are the guest's.
    class TranslationEmitter : public TranslationContext
    {
    public:
        // What the translation's code is, and the assembler it is emitted with, which holds
        // the backend's alternative.
        virtual Backend backend() const noexcept = 0;
        virtual BackendAssembler assembler() noexcept = 0;

        // The assembler, of type Emitter: asmjit's x86 one where the backend is amd64, its
        // a64 one where it is aarch64; null where it is the other's.
        template <typename Emitter>
        Emitter* assemblerOf() noexcept
        {
            return bjit::assemblerOf<Emitter>(assembler());
        }

        // amd64's, as the code above has the guest's state there; aarch64 has none yet.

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

        // Ends the block: goes on at the guest's address, as a jump there would.
        virtual void jumpTo(Address address) = 0;
        // Ends the block: returns from the guest's function, as RET release would.
        virtual void returnFromFunction(std::uint16_t release) = 0;

    protected:
        ~TranslationEmitter() = default;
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
        // as code of the emitter's backend. Where the last ends the block, the translation ends it, through
        // jumpTo or returnFromFunction; elsewhere the block goes on after them, unless it
        // ends it. Returns false, having emitted nothing, where it has no translation of
        // them, for the instructions to be translated as they are, as for a backend it has
        // no translation for.
        virtual bool translate(TranslationEmitter& emitter, std::uint32_t count) const = 0;
    };
}

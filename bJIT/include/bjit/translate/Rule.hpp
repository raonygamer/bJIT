#pragma once

#include <bjit/guest/Memory.hpp>

#include <Zydis/Zydis.h>
#if defined(__aarch64__)
#include <asmjit/a64.h>
#else
#include <asmjit/x86.h>
#endif

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

namespace bjit::translate
{
#if defined(__aarch64__)
    /// Native assembler and operands available to a rule.
    namespace host = asmjit::a64;
#else
    /// Native assembler and operands available to a rule.
    namespace host = asmjit::x86;
#endif

    /// Identifies a translation rule, to remove it with guest::Machine::RemoveTranslationRule.
    /// Never zero, and not reused.
    enum class RuleID : std::uint64_t
    {
    };

    /// One guest instruction of a block, as the translator decoded it.
    struct DecodedInstruction
    {
        /// Its guest address.
        bjit::guest::Address Address = 0;
        /// The instruction, as Zydis decoded it.
        ZydisDecodedInstruction Instruction{};
        /// Its operands, as Zydis decoded them.
        std::array<ZydisDecodedOperand, ZYDIS_MAX_OPERAND_COUNT> Operands{};
        /// Its translation starts with a patch point, where a hook may change anything.
        bool Watched = false;
        /// Its translation starts by running its instruction hooks, which may change anything.
        bool Hooked = false;
        /// A translation rule translates it, alone or with others around it.
        bool Ruled = false;
        /// Magnum T1 made it in place of the guest's own: its bytes are not those at Address,
        /// and its length is that of the guest instructions it stands for, so that
        /// GetNextAddress stays the guest's.
        bool Rewritten = false;

        /// @return Whether host code may see and change the guest's state before it runs:
        ///         nothing the translation keeps outside the guest's registers and memory
        ///         lives across it.
        bool IsBarrier() const noexcept
        {
            return Watched || Hooked;
        }

        /// @return The guest address of the instruction after it.
        bjit::guest::Address GetNextAddress() const noexcept
        {
            return Address + Instruction.length;
        }
    };

    /// What a translation rule sees of the block being translated, at one of its
    /// instructions: the block decoded whole, from its entry up to the instruction that ends
    /// it, and how the translator translates it. It lives for one call of the rule.
    class RuleContext
    {
    public:
        /// @return The block's instructions, from its entry up to the one that ends it.
        virtual std::span<const DecodedInstruction> GetBlock() const noexcept = 0;
        /// @return The index in GetBlock of the instruction the rule is asked about.
        virtual std::uint32_t GetIndex() const noexcept = 0;

        /// @return The instruction the rule is asked about.
        const DecodedInstruction& GetInstruction() const noexcept
        {
            return GetBlock()[GetIndex()];
        }

        /// Looks ahead in the block.
        ///
        /// @param offset How many instructions on from the one the rule is asked about: 0
        ///        is that one.
        /// @return The instruction @p offset instructions on, or null where the block ends
        ///         before it.
        const DecodedInstruction* GetAt(std::uint32_t offset) const noexcept
        {
            const std::span<const DecodedInstruction> instructions = GetBlock();
            const std::size_t position = std::size_t{ GetIndex() } + offset;
            return position < instructions.size() ? &instructions[position] : nullptr;
        }

        /// @return Whether the guest's memory is based: see guest::Addressing. Memory
        ///         operands then add the arena base to the guest's 32-bit address.
        virtual bool IsBased() const noexcept = 0;

        /// Tells whether a translation must leave the arithmetic flags as the guest's
        /// instructions would.
        ///
        /// @param count How many instructions, from the one the rule is asked about, the
        ///        translation covers.
        /// @return Whether the code after those instructions may read the arithmetic flags
        ///         before writing them, as they are left after the last; where it may not,
        ///         a translation may leave them as anything.
        virtual bool AreFlagsLiveAfter(std::uint32_t count) const = 0;

    protected:
        /// Not destroyed through this interface.
        ~RuleContext() = default;
    };

    /// What a translation rule emits a translation with, at the instructions it took.
    ///
    /// On amd64, EAX to EDI live in the host's 32-bit
    /// registers, zero-extended, but for ESP, which is in R9 (with based memory, ESP plus
    /// the base); R15 holds the thread's context, and R12 the base where memory is based.
    /// The code may use R11, R13 and R14 and XMM8 to XMM15 as it likes, and R12 where
    /// memory is not based; it changes the guest's registers, memory and flags as the
    /// instructions it translates would, and no other register. The host's stack is RSP,
    /// which holds return frames: the code may push and pop on it, leaving it as it found
    /// it. MXCSR and the x87 control word are the guest's.
    ///
    /// On AArch64, W0 through W7 hold EAX through EDI in encoding order, including
    /// ESP as an offset. Q0 through Q7 hold XMM, D16 through D23 hold MMX. X20 is
    /// the arena base, W21 holds EFLAGS. Rules may use X8 through X17, V24 through
    /// V31 and NZCV as scratch. SP belongs to the host. Floating returns go through
    /// the translator's register allocation.
    class RuleEmitter : public RuleContext
    {
    public:
        /// @return The assembler the translation is emitted with, at the block's code.
        virtual host::Assembler& GetAssembler() noexcept = 0;

#if defined(__aarch64__)
        /// Consumes the current floating return value like a 64-bit FISTTP.
        /// @return Signed result in X8. Clobbers X9, X10, D29 and D31.
        virtual host::Gp TruncateFloat() = 0;

        /// Emits the same paired reduction and series as FSINCOS, without changing
        /// the live floating operands. Uses W8 and D28 through D31 as scratch.
        /// @param radians FP64 input, consumed by the reduction.
        /// @param sine FP64 sine destination.
        /// @param cosine FP64 cosine destination.
        virtual void SineCosine(host::Vec radians, host::Vec sine, host::Vec cosine) = 0;
#endif

        /// Finds where a guest general register lives in the host.
        ///
        /// @param reg The guest register, in the size wanted, from 8 to 32 bits.
        /// @return The corresponding register on amd64 or the containing W register on AArch64.
        virtual host::Gp GetHostRegister(ZydisRegister reg) const = 0;

        /// Makes a memory operand of one of the instructions into one the host reaches.
        ///
        /// It may emit code that computes the address into R13 on amd64 or X13 on AArch64, so it is asked for
        /// right before the access, where the registers it uses hold the values they would.
        ///
        /// @param operand A memory operand of one of the instructions taken.
        /// @return The operand as the host reaches it, in its size; nothing where it cannot
        ///         be reached, as through a segment other than the flat ones.
        virtual std::optional<host::Mem> GetMemory(const ZydisDecodedOperand& operand) = 0;

        /// Emits code that marks the pages a store wrote. It is emitted after the store,
        /// where the registers the operand uses hold the values they had for it. Stores
        /// through ESP need none, as the stack is not tracked. The code uses R10, R8 and
        /// R11 on amd64 or X13 and X14 on AArch64. Guest flags are preserved.
        ///
        /// @param memory The memory operand of one of the instructions that the store went
        ///        through.
        /// @return False where it cannot mark them.
        virtual bool MarkWritten(const ZydisDecodedOperand& memory) = 0;

        /// Places constant data with the block's code.
        ///
        /// @param bytes The data.
        /// @param alignment The alignment it is placed at, in bytes.
        /// @return The data as the code reads it.
        virtual host::Mem AddConstant(std::span<const std::byte> bytes, std::uint32_t alignment) = 0;

        /// Ends the block: goes on at a guest address, as a jump there would.
        ///
        /// @param address The guest address.
        virtual void JumpTo(guest::Address address) = 0;
        /// Ends the block: returns from the guest's function, as `RET release` would.
        ///
        /// @param release How many bytes of arguments the return removes from the stack.
        virtual void ReturnFromFunction(std::uint16_t release) = 0;

    protected:
        /// Not destroyed through this interface.
        ~RuleEmitter() = default;
    };

    /// Translates guest instructions in its own way, in place of the translator's: for
    /// instructions that run faster another way, or patterns of them.
    ///
    /// The translator asks the rules, in the order they were added, about each instruction
    /// of each block it translates; the first to take it translates it, and those it takes
    /// with it.
    ///
    /// @note Match and Translate run on the thread that translates the block, possibly
    ///       several at once; they must not call into the guest::Machine. They see the block
    ///       as it is, so they decide by what they see: the same block always gets the same
    ///       answer.
    class Rule
    {
    public:
        /// Destroys the rule, once nothing calls it any more.
        virtual ~Rule() = default;

        /// @return A name for logs and code maps.
        virtual std::string_view GetName() const noexcept = 0;

#if defined(__aarch64__)
        /// Match may return this instead of a count at a direct near CALL. T2
        /// must also match this same rule at the unobserved target. Translate
        /// then receives the CALL alone, with the caller's registers and ESP.
        /// Emit the complete effect of calling and returning, falling through
        /// with flags intact. W21 is unavailable here. Decline to keep the call.
        static constexpr std::uint32_t InlineCall = 0x80000000u;
#endif

        /// Decides whether the rule translates the instruction it is asked about, and how
        /// many after it.
        ///
        /// Only the first of those may be hooked or watched, as their hooks run before the
        /// rule's code. None may be a call; only the last may end the block, and Translate
        /// ends it then. A count the block does not have, or that breaks these, is taken as
        /// zero.
        ///
        /// @param context The block, at the instruction the rule is asked about.
        /// @return How many instructions, from the context's on, the rule translates, at
        ///         least one; zero where it does not translate the context's.
        virtual std::uint32_t Match(const RuleContext& context) const = 0;

        /// Emits the translation of the instructions Match took, as native code.
        ///
        /// Where the last ends the block, the translation ends it, through
        /// RuleEmitter::JumpTo or RuleEmitter::ReturnFromFunction; elsewhere the block goes
        /// on after them, unless it ends it.
        ///
        /// @param emitter What the translation is emitted with, at the first instruction
        ///        Match took.
        /// @param count How many instructions Match took.
        /// @return False, having emitted nothing, where the rule has no translation of them,
        ///         for the instructions to be translated as they are.
        virtual bool Translate(RuleEmitter& emitter, std::uint32_t count) const = 0;
    };
}

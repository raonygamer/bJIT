#pragma once

#include "magnum/StackForwarding.hpp"
#include "translate/BlockLinker.hpp"
#include "translate/CodeCache.hpp"
#include "translate/HostFeatures.hpp"
#include "translate/MarkPlan.hpp"
#include "translate/amd64/Registers.hpp"

#include <bjit/Execution.hpp>
#include <bjit/Memory.hpp>
#include <bjit/TranslationRule.hpp>

#include <Zydis/Zydis.h>
#include <asmjit/x86.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

// The amd64 translation of a block, one guest instruction at a time, with the guest's state
// where amd64/Registers.hpp keeps it. Most instructions are the guest's own, re-encoded for
// the host (Reencoding.cpp); the stack's (Stack.cpp) and control flow's (ControlFlow.cpp)
// are translated as translated code keeps the stack and goes from block to block; stores
// mark the pages they write (WriteMarks.cpp); and Magnum's rewrites forward the stack's
// stores to its loads (StackForwarding.cpp).
namespace bjit::amd64translation
{
    using asmjit::AlignMode;
    using asmjit::imm;
    using asmjit::Label;
    using magnum::StackForwarding;

    enum class Outcome
    {
        Continue,
        EndBlock
    };

    // Emits the translation of one block.
    class BlockBuilder
    {
    public:
        // features are the host's: with BMI2, SHRX marks writes without the flags. spans,
        // where not null, gets the spans of what the translation adds; returnChecks gets
        // the calls' checks where they return.
        BlockBuilder(x86::Assembler& assembler, void* exitStub, bool based, const HostFeatures& features, std::vector<CodeSpan>* spans, std::vector<ReturnCheck>& returnChecks) :
            m_Assembler(assembler),
            m_ExitStub(exitStub),
            m_Based(based),
            m_Features(features),
            m_Spans(spans),
            m_ReturnChecks(returnChecks)
        {
        }

        // rewrite is what Magnum planned for the instruction, the block's index'th, or
        // null; marks, how its store marks the pages it writes. flagsLiveAfter is, for a
        // call, whether the flags a return comes back with may be read.
        Outcome translate(const ZydisDecodedInstruction& instruction, const ZydisDecodedOperand* operands, Address address, std::uint32_t index, const StackForwarding::Action* rewrite, const MarkPlan& marks, bool flagsLiveAfter);

        // Translates count instructions of block from index with rule. Ends the block
        // where the rule did, or where the last instruction does and the rule did not.
        // The rule's amd64 translation of count instructions of block from index; none,
        // having emitted nothing, where it has none.
        std::optional<Outcome> ruled(const TranslationRule& rule, const TranslationContext& context, std::span<const DecodedInstruction> block, std::uint32_t index, std::uint32_t count);

        // Emits the code the block runs only on its uncommon paths, after all the rest, so
        // that the common ones fall through.
        void finish();

        std::uint32_t stashedStores() const noexcept
        {
            return m_StashedStores;
        }

        std::uint32_t rebuiltLoads() const noexcept
        {
            return m_RebuiltLoads;
        }

        // For translation rules: see TranslationEmitter.

        x86::Assembler& assembler() noexcept
        {
            return m_Assembler;
        }

        bool based() const noexcept
        {
            return m_Based;
        }

        std::optional<x86::Mem> memoryOf(const ZydisDecodedOperand& operand);

        bool markWritten(const ZydisDecodedOperand& operand);

        x86::Mem constant(std::span<const std::byte> bytes, std::uint32_t alignment);

        // ControlFlow.cpp.

        // Returns as RET release does.
        void returnFrom(std::uint16_t release);

        // Leaves the block for the dispatcher, which goes on at address.
        void exitTo(Address address);

        // Goes on to the block at address: through the dispatcher until it links the jump
        // to that block. See BlockLinker.
        void linkableExit(Address address);

        void stop(StopReason reason, Address address);

    private:
        enum class ColdKind : std::uint8_t
        {
            // A direct call not linked yet: leaves for the dispatcher, which links it.
            UnlinkedCall,
            // A return to another address than the one after the call: looks it up.
            ReturnMiss,
            // The same, with RCX saved in R13 to restore first.
            ReturnMissKeepingFlags,
        };

        struct ColdPath
        {
            Label Entry;
            ColdKind Kind;
            Address Target = 0;
            Label Site;
        };

        // What the instruction writes of guest memory, other than its stack: a memory
        // operand, by its index, or the base register of an implicit one such as a
        // string instruction's; repeated, the range from where the base started, by
        // elements of Size bytes.
        struct Writes
        {
            std::int32_t Operand = -1;
            ZydisRegister Implicit = ZYDIS_REGISTER_NONE;
            bool Repeated = false;
            std::int32_t Size = 0;

            bool any() const noexcept
            {
                return Operand >= 0 || Implicit != ZYDIS_REGISTER_NONE;
            }
        };

        // Data a rule's code reads, placed after the block's code.
        struct Constant
        {
            Label At;
            std::vector<std::byte> Bytes;
            std::uint32_t Alignment;
        };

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

        template <typename Emit>
        bool span(CodePart part, const Emit& emit)
        {
            const SpanScope scope(*this, part);
            return emit();
        }

        // BlockBuilder.cpp.

        Label cold(ColdKind kind, Address target = 0, Label site = {});

        // Pads so that the displacement of a linkable jump emitted next, after its opcode,
        // is aligned, so that one store replaces it.
        void alignLinkable();

        // The dispatcher keeps the counter at the Xbox CPU's rate, and goes on past it.
        Outcome readTimeStampCounter();

        Outcome unsupported();

        // ControlFlow.cpp.

        // Goes on to the guest address in R14D: to the indirect entry the table has for it,
        // which checks that it is the target's, or to the table's miss code, which leaves
        // for the dispatcher. See BlockLinker.
        void indirectExit();

        std::optional<Address> branchTarget() const;

        Outcome conditionalBranch();

        Outcome jump();

        // A host call too, so that the guest's return is a host return, which the
        // processor predicts. The block goes on after it, where the return lands: see
        // returnCheck. A direct call is linkable, as a jump is, though its unlinked path
        // is cold; an indirect one calls what the table has for its target.
        Outcome call();

        // The rest of a call, once its return address is pushed: to target, or to the
        // guest address in R14D where there is none. Its return goes on at next, where
        // flagsLiveAfter says whether the flags may be read.
        void callPushed(std::optional<Address> target, Address next, bool flagsLiveAfter);

        // Where a call returns, with the guest address the return came back to in R14D:
        // on in the block where it is the one after the call, else to what the table has
        // for it. Where the flags may be read after the call, the check leaves them as
        // they are, borrowing RCX, at the cost of a taken branch.
        void returnCheck();

        // Returns as the host does, to the return check of the call that made the return
        // frame, or to the sentinel, with the return address in R14D.
        Outcome ret();

        // Stack.cpp.

        // The stack pointer as translated code addresses the guest's stack with it: ESP,
        // zero-extended, or with based addressing, ESP plus the base. Stack addresses
        // never wrap around 4 GB.
        static x86::Gp stackPointer()
        {
            return x86::r9;
        }

        x86::Mem stackSlot(std::int32_t displacement) const;

        // Moves ESP; LEA keeps the guest's flags intact.
        void moveStack(std::int32_t delta);

        // Sets ESP to the guest address in value.
        void setStack(x86::Gp value);

        Outcome pushValue(x86::Gp value);

        Outcome push();

        Outcome pop();

        Outcome pushFlags();

        Outcome popFlags();

        // EAX, ECX, EDX, EBX, the original ESP, EBP, ESI, EDI, from the top down.
        Outcome pushAll();

        Outcome popAll();

        Outcome leave();

        // Reencoding.cpp.

        // The instruction with what Magnum planned for it.
        Outcome rewritten();

        Outcome reencode();

        // With based addressing: memory operands are rebased; an ESP the instruction
        // writes is computed in R14D and set from there; and the registers that implicit
        // memory operands such as string instructions' use get the base added for the
        // instruction, which then uses 64-bit addressing, and taken off again.
        Outcome reencodeBased(ZydisEncoderRequest& encoderRequest);

        bool emit(ZydisEncoderRequest& encoderRequest);

        // The original instruction as an encoder request for 64-bit mode, with its memory
        // operand made addressable there. Fails for segments other than the flat ones and FS.
        bool originalRequest(ZydisEncoderRequest& out);

        // The guest's FS is the thread's KPCR. The host's FS belongs to the host, so an
        // FS-relative operand becomes an absolute one: R13D = KPCR + offset.
        bool relocateFS(ZydisEncoderOperand& memory);

        // With based addressing, makes operand, if it is a memory access, one that reaches
        // the guest's memory: the guest's base plus its 32-bit address. The
        // address is computed into R13D where it may wrap around 4 GB, and LEA's operand,
        // which accesses nothing, keeps 32 bits. Emits what that needs, so it comes right
        // before the instruction, where the registers it uses have their values.
        // decoded is the instruction's operand it was made from.
        bool rebase(ZydisEncoderOperand& operand, const ZydisDecodedOperand& decoded);

        bool rebaseAll(ZydisEncoderRequest& out);

        // Loads the instruction's first operand into the scratch register.
        bool loadFirstOperand(ZydisRegister destination);

        // A guest memory operand for the encoder, with displacement.
        static ZydisEncoderOperand encoderMemory(const ZydisDecodedOperand& operand, std::int64_t displacement);

        // R13D = the guest's 32-bit address of operand, wrapping as the guest's does.
        bool addressInto(const ZydisDecodedOperand& operand);

        // The memory operand whose address needs a REX prefix, which AH, CH, DH and BH
        // cannot be encoded along: one through R9, R12 or R13, or ESP, which becomes R9.
        ZydisEncoderOperand* borrowedAddress(ZydisEncoderRequest& encoderRequest) const;

        // Puts borrowedAddress's address in a guest register the instruction does not
        // use, kept meanwhile in R14, for the caller to put back after the instruction.
        bool borrowAddress(ZydisEncoderRequest& encoderRequest, std::optional<x86::Gp>& borrowed);

        bool usesHighByte() const;

        // A guest register, other than ESP, that none of the instruction's operands use.
        std::optional<ZydisRegister> unusedRegister() const;

        // WriteMarks.cpp.

        Writes writes() const;

        // Before the instruction, whose writes to its registers would change it: the pages
        // of its store's first and last bytes into marks::Page and marks::Last, or for a
        // repeated one, where its base starts. See amd64/WriteMarks.hpp.
        bool prepareMarks(const Writes& written, const ZydisEncoderRequest& encoderRequest);

        void finishMarks(const Writes& written);

        // After the last of the stores that share their marks, those of the span MarkPlan
        // gathered, through the registers they all used.
        bool markSpan(const Writes& written);

        // marks::Page and marks::Last = the pages of the first and last bytes of a store
        // of size bytes to memory, a guest memory operand.
        bool preparePage(const ZydisEncoderOperand& memory, std::int32_t size);

        // From the address of a store of size bytes in marks::Page, the pages of its first
        // and last bytes; a byte store has no last. SHR changes the flags, which stay on
        // the host's stack meanwhile.
        void toPages(std::int32_t size);

        // After the store: the same page twice, unless it crossed into the next.
        void markPages(std::int32_t size);

        // Marks the pages a repeated string instruction wrote, its base having started
        // at marks::Page and ended at end: [start, end) forwards, and backwards the
        // elements from end's next to start's. Byte marks, so that nothing past them is
        // marked. The loop is the one branch writes take, as long as the copy or fill
        // itself.
        void markRange(x86::Gp end, std::int32_t size);

        // StackForwarding.cpp.

        // Copies the value the store just wrote into its stash register. Moves between
        // registers leave the guest's flags alone.
        void stashStore();

        // Builds the 16-byte load from the stash registers and 4-byte loads of the other
        // lanes, which the host forwards from any store: lanes 0 and 1 are interleaved
        // into the destination, lanes 2 and 3 into XMM10, which then fills its high
        // half. Fails, before emitting anything, unless this translation stashed every
        // lane the plan takes from a stash register.
        bool rebuildLoad();

        x86::Assembler& m_Assembler;
        void* m_ExitStub;
        bool m_Based;
        HostFeatures m_Features;
        std::vector<CodeSpan>* m_Spans;
        std::vector<ReturnCheck>& m_ReturnChecks;
        std::vector<ColdPath> m_Cold;
        std::vector<Constant> m_Constants;
        bool m_FlagsLiveAfter = true;
        const ZydisDecodedInstruction* m_Instruction = nullptr;
        const ZydisDecodedOperand* m_Operands = nullptr;
        Address m_Address = 0;
        Address m_Next = 0;
        std::uint32_t m_Index = 0;
        const StackForwarding::Action* m_Rewrite = nullptr;
        MarkPlan m_Marks;
        // Which instruction last stashed into each stash register, in this translation.
        std::array<std::uint32_t, StackForwarding::StashRegisters> m_StashedBy{};
        std::array<bool, StackForwarding::StashRegisters> m_Stashed{};
        std::uint32_t m_StashedStores = 0;
        std::uint32_t m_RebuiltLoads = 0;
    };
}

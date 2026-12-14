#include "translate/Translator.hpp"

#include "execute/BindingTable.hpp"
#include "execute/ThreadContext.hpp"
#include "magnum/Counters.hpp"
#include "magnum/T1.hpp"
#include "magnum/amd64/StackForwarding.hpp"
#include "support/Log.hpp"
#include "translate/BlockLinker.hpp"
#include "translate/BlockRuleContext.hpp"
#include "translate/Dump.hpp"
#include "translate/EncodingErrors.hpp"
#include "translate/InstructionHookTable.hpp"
#include "translate/RuleTable.hpp"
#include "translate/WatchTable.hpp"
#include "translate/WritePlan.hpp"
#include "translate/amd64/WriteMarks.hpp"
#include "xbe/Image.hpp"

#include <bjit/Magnum.hpp>
#include <bjit/guest/Execution.hpp>

#include <asmjit/x86.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <format>
#include <optional>
#include <span>
#include <vector>

namespace bjit::translate
{
    /// The x86-64 translation.
    ///
    /// Translated code keeps the guest's registers in the host's 32-bit registers, but for
    /// ESP, which is in R9. 32-bit operations zero-extend, and stack operations move 4 bytes.
    /// R15 holds the execute::ThreadContext; R10 and R8 are what stores mark the pages they
    /// write with, see amd64::marks; R11, R13, R14 and XMM8 to XMM11 are scratch, and XMM12 to
    /// XMM15 hold Magnum's stashes within a block. RSP is the host's: a guest call is a host
    /// call too, and a return a host return, see execute::StubTable.
    ///
    /// With identity addressing, memory operands use 32-bit address size, and R12 is scratch
    /// too. With based addressing, R12 holds the guest's base, R9 is the guest's ESP plus the
    /// base, and memory operands add the base to the guest's 32-bit address: see
    /// BlockBuilder::Rebase.
    namespace
    {
        using namespace asmjit;
        namespace marks = amd64::marks;

        /// The register that holds the thread's execute::ThreadContext.
        constexpr x86::Gp Context = x86::r15;
        /// The scratch register, R14D, as Zydis names it.
        constexpr ZydisRegister Scratch = ZYDIS_REGISTER_R14D;
        /// The register a guest address is computed into, R13D, as Zydis names it.
        constexpr ZydisRegister Address = ZYDIS_REGISTER_R13D;
        /// The register that holds the guest's base, with based addressing.
        constexpr ZydisRegister Base = ZYDIS_REGISTER_R12;
        /// The bound below which a displacement off a register is short.
        ///
        /// A displacement this short off a register is taken as a field of what the register
        /// points to, never as an address the register offsets, so that adding them does not
        /// wrap around 4 GB. Guest addresses are all above it.
        constexpr std::int64_t ShortDisplacement = 0x10000;

        /// The attributes of every segment override prefix, which translated code drops.
        constexpr ZyanU64 SegmentPrefixes = ZYDIS_ATTRIB_HAS_SEGMENT | ZYDIS_ATTRIB_HAS_SEGMENT_CS | ZYDIS_ATTRIB_HAS_SEGMENT_SS | ZYDIS_ATTRIB_HAS_SEGMENT_DS | ZYDIS_ATTRIB_HAS_SEGMENT_ES | ZYDIS_ATTRIB_HAS_SEGMENT_FS | ZYDIS_ATTRIB_HAS_SEGMENT_GS;

        /// A 32-bit field of the thread's context.
        ///
        /// @param offset The field's offset in execute::ThreadContext.
        /// @return The field, as a memory operand off Context.
        x86::Mem GetContextField(std::size_t offset)
        {
            return x86::dword_ptr(Context, static_cast<std::int32_t>(offset));
        }

        /// @param reg A register.
        /// @return Whether @p reg is one of the guest's 32-bit general registers, EAX to EDI.
        bool IsGPR32(ZydisRegister reg)
        {
            return reg >= ZYDIS_REGISTER_EAX && reg <= ZYDIS_REGISTER_EDI;
        }

        /// @param reg A register.
        /// @return The largest register in 64-bit mode that encloses @p reg.
        ZydisRegister Widened(ZydisRegister reg)
        {
            return ZydisRegisterGetLargestEnclosing(ZYDIS_MACHINE_MODE_LONG_64, reg);
        }

        /// @param reg A register.
        /// @return Whether @p reg is a 64-bit general register.
        bool IsGPR64(ZydisRegister reg)
        {
            return ZydisRegisterGetClass(reg) == ZYDIS_REGCLASS_GPR64;
        }

        /// @param reg A register.
        /// @return Whether @p reg is AH, CH, DH or BH, which no instruction with a REX prefix
        ///         can encode.
        bool IsHighByte(ZydisRegister reg)
        {
            return reg == ZYDIS_REGISTER_AH || reg == ZYDIS_REGISTER_CH || reg == ZYDIS_REGISTER_DH || reg == ZYDIS_REGISTER_BH;
        }

        /// @param reg A register.
        /// @return Whether @p reg is one of R8 to R15, whose encoding needs a REX prefix.
        bool IsExtended(ZydisRegister reg)
        {
            return reg >= ZYDIS_REGISTER_R8 && reg <= ZYDIS_REGISTER_R15;
        }

        /// Whether an operand writes the stack pointer, in any of its sizes.
        ///
        /// @param operand A decoded operand.
        /// @return Whether @p operand is a register operand that writes ESP, SP or SPL.
        bool WritesStackPointer(const ZydisDecodedOperand& operand)
        {
            return operand.type == ZYDIS_OPERAND_TYPE_REGISTER && (operand.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE) != 0 && Widened(operand.reg.value) == ZYDIS_REGISTER_RSP;
        }

        /// The host register a guest register is in: its own, but ESP's, which is R9's low
        /// half.
        ///
        /// @param reg One of the guest's 32-bit general registers.
        /// @return The host's 32-bit register for @p reg.
        x86::Gp GetHostGPR32(ZydisRegister reg)
        {
            return reg == ZYDIS_REGISTER_ESP ? x86::r9d : x86::gpd(static_cast<std::uint32_t>(reg - ZYDIS_REGISTER_EAX));
        }

        /// Puts the guest's stack pointer where translated code keeps it, in R9: as a
        /// register in its 32- and 16-bit sizes, and as a memory operand's base, whose low
        /// half is ESP.
        ///
        /// @param encoderRequest The request whose operands are renamed.
        void RenameStackPointer(ZydisEncoderRequest& encoderRequest)
        {
            for (std::uint8_t i = 0; i < encoderRequest.operand_count; i++)
            {
                ZydisEncoderOperand& operand = encoderRequest.operands[i];
                if (operand.type == ZYDIS_OPERAND_TYPE_REGISTER && operand.reg.value == ZYDIS_REGISTER_ESP)
                {
                    operand.reg.value = ZYDIS_REGISTER_R9D;
                }
                else if (operand.type == ZYDIS_OPERAND_TYPE_REGISTER && operand.reg.value == ZYDIS_REGISTER_SP)
                {
                    operand.reg.value = ZYDIS_REGISTER_R9W;
                }
                else if (operand.type == ZYDIS_OPERAND_TYPE_MEMORY && operand.mem.base == ZYDIS_REGISTER_ESP)
                {
                    operand.mem.base = ZYDIS_REGISTER_R9D;
                }
            }
        }

        /// @param reg A register.
        /// @return An encoder operand for @p reg.
        ZydisEncoderOperand RegisterOperand(ZydisRegister reg)
        {
            ZydisEncoderOperand operand{};
            operand.type = ZYDIS_OPERAND_TYPE_REGISTER;
            operand.reg.value = reg;
            return operand;
        }

        /// @param value A signed immediate.
        /// @return An encoder operand for @p value.
        ZydisEncoderOperand ImmediateOperand(std::int64_t value)
        {
            ZydisEncoderOperand operand{};
            operand.type = ZYDIS_OPERAND_TYPE_IMMEDIATE;
            operand.imm.s = value;
            return operand;
        }

        /// An encoder request for an instruction in 64-bit mode.
        ///
        /// @param mnemonic The instruction.
        /// @param operands Its operands, in order.
        /// @return The request.
        ZydisEncoderRequest Request(ZydisMnemonic mnemonic, std::initializer_list<ZydisEncoderOperand> operands)
        {
            ZydisEncoderRequest result{};
            result.machine_mode = ZYDIS_MACHINE_MODE_LONG_64;
            result.mnemonic = mnemonic;
            for (const ZydisEncoderOperand& operand : operands)
            {
                result.operands[result.operand_count++] = operand;
            }
            return result;
        }

        using guest::TranslationStage;
        using magnum::amd64::StackForwarding;

        /// @param instruction Guest instruction synthesized by Magnum.
        /// @return Replacement in Intel syntax, with targets relative to its original address.
        std::string ReplacementText(const DecodedInstruction& instruction)
        {
            ZydisFormatter formatter;
            ZydisFormatterInit(&formatter, ZYDIS_FORMATTER_STYLE_INTEL);
            char text[256];
            if (ZYAN_SUCCESS(ZydisFormatterFormatInstruction(&formatter, &instruction.Instruction, instruction.Operands.data(), instruction.Instruction.operand_count_visible, text, sizeof(text), instruction.Address, nullptr)))
            {
                return text;
            }
            return {};
        }

        /// How the translation of an instruction leaves the block.
        enum class Outcome
        {
            Continue, ///< The block goes on with the next instruction.
            EndBlock  ///< The instruction ended the block.
        };

        /// Emits the translation of one block, instruction by instruction.
        class BlockBuilder
        {
        public:
            /// Starts a block's translation.
            ///
            /// @param targetAssembler What the translation is emitted with.
            /// @param exitStubAddress The stub through which translated code leaves for the
            ///        dispatcher.
            /// @param isBased Whether the guest's memory is based: see guest::Addressing.
            /// @param hostFeatures The host's features: with BMI2, SHRX marks writes without the
            ///        flags.
            /// @param recordedSpans Where not null, gets the spans of what the translation adds.
            /// @param recordedReturnChecks Gets the calls' checks where they return.
            /// @param recordedSuccessors Gets where the block goes on to directly.
            /// @param changes Changes kept with the cached block.
            BlockBuilder(
                x86::Assembler& targetAssembler, void* exitStubAddress, bool isBased, const HostFeatures& hostFeatures, std::vector<CodeSpan>* recordedSpans, std::vector<ReturnCheck>& recordedReturnChecks, std::vector<guest::Address>& recordedSuccessors, std::vector<TranslationMark>& changes
            ) :
                assembler(targetAssembler),
                exitStub(exitStubAddress),
                based(isBased),
                features(hostFeatures),
                spans(recordedSpans),
                returnChecks(recordedReturnChecks),
                successors(recordedSuccessors),
                annotations(changes)
            {
            }

            /// Emits the translation of one instruction.
            ///
            /// @param instruction The decoded instruction.
            /// @param operands Its decoded operands, all of them.
            /// @param address Its guest address.
            /// @param index Its index in the block.
            /// @param rewrite What Magnum planned for it, or null.
            /// @param marks How its store marks the pages it writes.
            /// @param flagsLiveAfter For a call, whether the flags a return comes back with may
            ///        be read.
            /// @return Whether the block goes on after it.
            Outcome Translate(const ZydisDecodedInstruction& instruction, const ZydisDecodedOperand* operands, guest::Address address, std::uint32_t index, const StackForwarding::Action* rewrite, const WritePlan& marks, bool flagsLiveAfter)
            {
                currentInstruction = &instruction;
                currentOperands = operands;
                currentAddress = address;
                nextAddress = address + instruction.length;
                currentIndex = index;
                currentRewrite = rewrite;
                currentWritePlan = marks;
                currentFlagsLiveAfter = flagsLiveAfter;

                // Guests run at ring 0 and write back the CPU's caches before a device reads
                // what they wrote, but the host's memory is already what any reader sees.
                if (instruction.mnemonic == ZYDIS_MNEMONIC_WBINVD)
                {
                    return Outcome::Continue;
                }
                if (instruction.mnemonic == ZYDIS_MNEMONIC_RDTSC)
                {
                    return ReadTimeStampCounter();
                }
                if ((instruction.attributes & ZYDIS_ATTRIB_IS_PRIVILEGED) != 0 || instruction.meta.branch_type == ZYDIS_BRANCH_TYPE_FAR)
                {
                    return Unsupported();
                }
                switch (instruction.meta.category)
                {
                case ZYDIS_CATEGORY_COND_BR:
                    return ConditionalBranch();
                case ZYDIS_CATEGORY_UNCOND_BR:
                    return Jump();
                case ZYDIS_CATEGORY_CALL:
                    return Call();
                case ZYDIS_CATEGORY_RET:
                    return Ret();
                case ZYDIS_CATEGORY_INTERRUPT:
                case ZYDIS_CATEGORY_SYSCALL:
                case ZYDIS_CATEGORY_SYSTEM:
                    return Unsupported();
                default:
                    break;
                }
                switch (instruction.mnemonic)
                {
                case ZYDIS_MNEMONIC_PUSH:
                    return Push();
                case ZYDIS_MNEMONIC_POP:
                    return Pop();
                case ZYDIS_MNEMONIC_PUSHFD:
                    return PushFlags();
                case ZYDIS_MNEMONIC_POPFD:
                    return PopFlags();
                case ZYDIS_MNEMONIC_PUSHAD:
                    return PushAll();
                case ZYDIS_MNEMONIC_POPAD:
                    return PopAll();
                case ZYDIS_MNEMONIC_LEAVE:
                    return Leave();
                case ZYDIS_MNEMONIC_ENTER:
                case ZYDIS_MNEMONIC_PUSHF:
                case ZYDIS_MNEMONIC_POPF:
                case ZYDIS_MNEMONIC_PUSHA:
                case ZYDIS_MNEMONIC_POPA:
                    return Unsupported();
                default:
                    return Rewritten();
                }
            }

            /// @return How many stores the translation copied into stash registers.
            std::uint32_t GetStashedStores() const noexcept
            {
                return stashedStores;
            }

            /// @return How many loads the translation rebuilt from stash registers.
            std::uint32_t GetRebuiltLoads() const noexcept
            {
                return rebuiltLoads;
            }

            /// @return How many moves of ESP the translation merged into others.
            std::uint32_t GetMergedStackMoves() const noexcept
            {
                return mergedStackMoves;
            }

            /// Chooses whether Magnum T2 merges the moves of ESP of pushes, pops and direct
            /// calls in a row into one, see IsStackMoveOnly.
            ///
            /// @param merge Whether it does: off by default.
            void SetStackMerging(bool merge) noexcept
            {
                mergeStackMoves = merge;
            }

            /// Finish the preceding stack run before recording the next instruction's host offset.
            ///
            /// @param instruction Next guest instruction.
            void PrepareStack(const DecodedInstruction& instruction)
            {
                deferStack = mergeStackMoves && IsStackMoveOnly(instruction.Instruction, instruction.Operands.data());
                if (!deferStack)
                {
                    FlushStack();
                }
            }

            /// Moves ESP by what the instructions translated since it last moved left it to
            /// move, so that R9 is ESP again. Done before anything that reads R9 as ESP: any
            /// instruction but those IsStackMoveOnly takes, hooks, watches, rules, and the
            /// block's end. Moves of ESP after it are done at once, until the next instruction
            /// IsStackMoveOnly takes.
            void FlushStack()
            {
                deferStack = false;
                if (pendingStackMoves == 0)
                {
                    return;
                }
                if (pendingStack != 0)
                {
                    assembler.lea(based ? x86::r9 : x86::r9d, x86::ptr(x86::r9, pendingStack));
                    pendingStackMoves--;
                }
                FinishStackMoves();
            }

            /// Records the moves removed by a flush or an assignment to ESP.
            void FinishStackMoves()
            {
                if (pendingStackMoves)
                {
                    annotations.push_back({ TranslationStage::StackMerge, firstMove, lastMove, {} });
                    mergedStackMoves += pendingStackMoves;
                }
                pendingStack = 0;
                pendingStackMoves = 0;
            }

            /// @return What the translation is emitted with, for translation rules: see
            ///         TranslationEmitter.
            x86::Assembler& GetAssembler() noexcept
            {
                return assembler;
            }

            /// @return The host's features, for translation rules.
            const HostFeatures& GetFeatures() const noexcept
            {
                return features;
            }

            /// @return Whether the guest's memory is based, for translation rules.
            bool IsBased() const noexcept
            {
                return based;
            }

            /// Translates instructions of the block with a translation rule.
            ///
            /// Ends the block where the rule did, or where the last instruction does and the
            /// rule did not, stopping there as at an unsupported instruction.
            ///
            /// @param rule The rule that took the instructions.
            /// @param context What the rule sees of the block.
            /// @param block The block's instructions.
            /// @param index The index of the first instruction the rule took.
            /// @param count How many instructions it took.
            /// @return Whether the block goes on after them; none, having emitted nothing,
            ///         where the rule has no translation for them.
            std::optional<Outcome> ApplyRule(const translate::Rule& rule, const translate::RuleContext& context, std::span<const translate::DecodedInstruction> block, std::uint32_t index, std::uint32_t count);

            /// A guest memory operand as the host reaches it, in its size.
            ///
            /// It may emit code that computes the address into R13D first, so it is asked for
            /// right before the access.
            ///
            /// @param operand A memory operand of the instruction.
            /// @return The host's memory operand; none where @p operand is not a memory access,
            ///         goes through a segment other than DS, SS and ES, or uses registers other
            ///         than the guest's 32-bit general ones.
            std::optional<x86::Mem> GetMemory(const ZydisDecodedOperand& operand)
            {
                if (operand.type != ZYDIS_OPERAND_TYPE_MEMORY || operand.mem.type != ZYDIS_MEMOP_TYPE_MEM)
                {
                    return std::nullopt;
                }
                const ZydisRegister segment = operand.mem.segment;
                if (segment != ZYDIS_REGISTER_DS && segment != ZYDIS_REGISTER_SS && segment != ZYDIS_REGISTER_ES && segment != ZYDIS_REGISTER_NONE)
                {
                    return std::nullopt;
                }
                const ZydisRegister base = operand.mem.base;
                const ZydisRegister index = operand.mem.index;
                if ((base != ZYDIS_REGISTER_NONE && !IsGPR32(base)) || (index != ZYDIS_REGISTER_NONE && !IsGPR32(index)))
                {
                    return std::nullopt;
                }
                const auto displacement = static_cast<std::int32_t>(operand.mem.disp.value);
                const auto shift = static_cast<std::uint32_t>(std::countr_zero(static_cast<std::uint32_t>(std::max<std::uint8_t>(operand.mem.scale, 1))));
                x86::Mem memory;
                if (based)
                {
                    const bool shortDisplacement = displacement > -ShortDisplacement && displacement < ShortDisplacement;
                    if (index == ZYDIS_REGISTER_NONE && base == ZYDIS_REGISTER_ESP)
                    {
                        memory = x86::ptr(x86::r9, displacement);
                    }
                    else if (index == ZYDIS_REGISTER_NONE && base != ZYDIS_REGISTER_NONE && shortDisplacement)
                    {
                        memory = x86::ptr(x86::r12, GetHostGPR32(base).r64(), 0, displacement);
                    }
                    else if (index == ZYDIS_REGISTER_NONE && base == ZYDIS_REGISTER_NONE && displacement >= 0)
                    {
                        memory = x86::ptr(x86::r12, displacement);
                    }
                    else if (!AddressInto(operand))
                    {
                        return std::nullopt;
                    }
                    else
                    {
                        memory = x86::ptr(x86::r12, x86::r13);
                    }
                }
                else if (base != ZYDIS_REGISTER_NONE && index != ZYDIS_REGISTER_NONE)
                {
                    memory = x86::ptr(GetHostGPR32(base), GetHostGPR32(index), shift, displacement);
                }
                else if (base != ZYDIS_REGISTER_NONE)
                {
                    memory = x86::ptr(GetHostGPR32(base), displacement);
                }
                else if (!AddressInto(operand))
                {
                    return std::nullopt;
                }
                else
                {
                    memory = x86::ptr(x86::r13);
                }
                memory.set_size(operand.size / 8);
                return memory;
            }

            /// Marks the pages a store through a guest memory operand wrote, after the store.
            /// Stores through ESP need none.
            ///
            /// @param operand The memory operand stored through.
            /// @return Whether it could, false where @p operand is not a memory access or its
            ///         address cannot be encoded.
            bool MarkWritten(const ZydisDecodedOperand& operand)
            {
                if (operand.type != ZYDIS_OPERAND_TYPE_MEMORY || operand.mem.type != ZYDIS_MEMOP_TYPE_MEM)
                {
                    return false;
                }
                if (operand.mem.base == ZYDIS_REGISTER_ESP)
                {
                    return true;
                }
                const auto size = static_cast<std::int32_t>(operand.size / 8);
                return Span(CodePart::WriteMarks, [&]
                {
                    if (!PreparePage(GetEncoderMemory(operand, operand.mem.disp.value), size))
                    {
                        return false;
                    }
                    MarkPages(size);
                    return true;
                });
            }

            /// Adds data for a rule's code to read, placed after the block's code by Finish.
            ///
            /// @param bytes The data, copied.
            /// @param alignment Its alignment, at least 1.
            /// @return A memory operand that reads it.
            x86::Mem AddConstant(std::span<const std::byte> bytes, std::uint32_t alignment)
            {
                const Label label = assembler.new_label();
                constants.push_back({ label, { bytes.begin(), bytes.end() }, std::max<std::uint32_t>(alignment, 1) });
                return x86::ptr(label);
            }

            /// Returns as RET does: pops the return address into R14D, and returns as the host
            /// does.
            ///
            /// @param release How many bytes of arguments to release after the return address.
            void ReturnFrom(std::uint16_t release)
            {
                assembler.mov(x86::r14d, GetStackSlot(0));
                MoveStack(4 + release);
                assembler.ret();
            }

            /// Leaves the block for the dispatcher.
            ///
            /// @param address The guest address the dispatcher goes on at.
            void ExitTo(guest::Address address)
            {
                assembler.mov(GetContextField(offsetof(execute::ThreadContext, EIP)), address);
                assembler.jmp(imm(exitStub));
            }

            /// Goes on to another block: through the dispatcher until it links the jump to that
            /// block. See BlockLinker.
            ///
            /// @param address The guest address of the block to go on to.
            void LinkableExit(guest::Address address)
            {
                successors.push_back(address);
                AlignLinkable();
                Label jump = assembler.new_label();
                assembler.bind(jump);
                // JMP rel32 to the code right after it, until linked.
                assembler.embed_uint8(0xE9);
                assembler.embed_uint32(0);
                assembler.mov(GetContextField(offsetof(execute::ThreadContext, EIP)), address);
                assembler.lea(x86::r14, x86::ptr(jump));
                assembler.mov(x86::qword_ptr(Context, static_cast<std::int32_t>(offsetof(execute::ThreadContext, ExitLink))), x86::r14);
                assembler.jmp(imm(exitStub));
            }

            /// Stops the guest's thread: leaves for the dispatcher with a reason to stop.
            ///
            /// @param reason Why it stops.
            /// @param address The guest address it stops at.
            void Stop(guest::StopReason reason, guest::Address address)
            {
                assembler.mov(GetContextField(offsetof(execute::ThreadContext, Stop)), static_cast<std::uint32_t>(reason));
                ExitTo(address);
            }

            /// Ends the block's code: emits the code the block runs only on its uncommon
            /// paths, after all the rest, so that the common ones fall through, and then the
            /// rules' constants.
            ///
            /// @return Length of the directly entered code, including cold paths but excluding data.
            std::uint32_t Finish()
            {
                for (const ColdPath& cold : coldPaths)
                {
                    assembler.bind(cold.Entry);
                    switch (cold.Kind)
                    {
                    case ColdKind::UnlinkedCall:
                        // The return frame the call pushed is dropped with the others.
                        assembler.mov(GetContextField(offsetof(execute::ThreadContext, EIP)), cold.Target);
                        assembler.lea(x86::r14, x86::ptr(cold.Site));
                        assembler.mov(x86::qword_ptr(Context, static_cast<std::int32_t>(offsetof(execute::ThreadContext, ExitLink))), x86::r14);
                        assembler.jmp(imm(exitStub));
                        break;
                    case ColdKind::ReturnMissKeepingFlags:
                        assembler.mov(x86::rcx, x86::r13);
                        IndirectExit();
                        break;
                    case ColdKind::ReturnMiss:
                        IndirectExit();
                        break;
                    }
                }
                coldPaths.clear();
                const auto length = static_cast<std::uint32_t>(assembler.offset() - IndirectEntrySize);
                // The rules' data, after all the code.
                for (const Constant& constant : constants)
                {
                    assembler.align(AlignMode::kData, constant.Alignment);
                    assembler.bind(constant.At);
                    assembler.embed(constant.Bytes.data(), constant.Bytes.size());
                }
                constants.clear();
                return length;
            }

        private:
            /// What an uncommon path does.
            enum class ColdKind : std::uint8_t
            {
                /// A direct call not linked yet: leaves for the dispatcher, which links it.
                UnlinkedCall,
                /// A return to another address than the one after the call: looks it up.
                ReturnMiss,
                /// The same, with RCX saved in R13 to restore first.
                ReturnMissKeepingFlags,
            };

            /// An uncommon path, emitted by Finish.
            struct ColdPath
            {
                Label Entry;               ///< Where the common path jumps to it.
                ColdKind Kind;             ///< What it does.
                guest::Address Target = 0; ///< An unlinked call's guest target.
                Label Site;                ///< An unlinked call's CALL, which the dispatcher links.
            };

            /// Adds an uncommon path.
            ///
            /// @param kind What it does.
            /// @param target An unlinked call's guest target.
            /// @param site An unlinked call's CALL.
            /// @return Where to jump to it.
            Label Cold(ColdKind kind, guest::Address target = 0, Label site = {})
            {
                Label label = assembler.new_label();
                coldPaths.push_back({ label, kind, target, site });
                return label;
            }

            /// Pads so that the displacement of a linkable jump emitted next, after its opcode,
            /// is aligned, so that one store replaces it.
            void AlignLinkable()
            {
                while ((assembler.offset() + 1) % 4 != 0)
                {
                    assembler.embed_uint8(0x90);
                }
            }

            /// Translates RDTSC: asks the dispatcher, which keeps the counter at the Xbox CPU's
            /// rate, and goes on past it.
            ///
            /// @return EndBlock.
            Outcome ReadTimeStampCounter()
            {
                assembler.mov(GetContextField(offsetof(execute::ThreadContext, Service)), static_cast<std::uint32_t>(execute::ServiceRequest::ReadTimeStampCounter));
                ExitTo(nextAddress);
                return Outcome::EndBlock;
            }

            /// Stops at the instruction, which is not translated.
            ///
            /// @return EndBlock.
            Outcome Unsupported()
            {
                FlushStack();
                Stop(guest::StopReason::UnsupportedInstruction, currentAddress);
                return Outcome::EndBlock;
            }

        public:
            /// Goes on to the guest address in R14D: to the indirect entry the table has for it,
            /// which checks that it is the target's, or to the table's miss code, which leaves
            /// for the dispatcher. See BlockLinker.
            void IndirectExit()
            {
                const SpanScope scope(*this, CodePart::IndirectLookup);
                assembler.mov(x86::r11, x86::qword_ptr(Context, static_cast<std::int32_t>(offsetof(execute::ThreadContext, IndirectTable))));
                assembler.movzx(x86::r13d, x86::r14w);
                static_assert(BlockLinker::IndirectIndexBits == 16);
                assembler.jmp(x86::qword_ptr(x86::r11, x86::r13, 3));
            }

        private:
            /// Encodes and emits an instruction, with the guest's stack pointer renamed to R9.
            ///
            /// Memory operands use 32-bit addressing, but for those Rebase made 64-bit.
            ///
            /// @param encoderRequest The instruction, changed in place.
            /// @return Whether Zydis could encode it.
            bool Emit(ZydisEncoderRequest& encoderRequest)
            {
                std::array<std::uint8_t, ZYDIS_MAX_INSTRUCTION_LENGTH> bytes;
                ZyanUSize length = bytes.size();
                RenameStackPointer(encoderRequest);
                // 32-bit addressing, but for operands Rebase made 64-bit.
                for (std::uint8_t i = 0; i < encoderRequest.operand_count; i++)
                {
                    const ZydisEncoderOperand& operand = encoderRequest.operands[i];
                    if (operand.type == ZYDIS_OPERAND_TYPE_MEMORY)
                    {
                        const bool wide = IsGPR64(operand.mem.base) || IsGPR64(operand.mem.index);
                        encoderRequest.address_size_hint = wide ? ZYDIS_ADDRESS_SIZE_HINT_64 : ZYDIS_ADDRESS_SIZE_HINT_32;
                    }
                }
                if (!ZYAN_SUCCESS(ZydisEncoderEncodeInstruction(&encoderRequest, bytes.data(), &length)))
                {
                    return false;
                }
                assembler.embed(bytes.data(), length);
                return true;
            }

            /// The original instruction as an encoder request for 64-bit mode, with its memory
            /// operand made addressable there.
            ///
            /// @param out Gets the request.
            /// @return Whether it could; false for segments other than the flat ones and FS,
            ///         or an implicit operand through FS.
            bool OriginalRequest(ZydisEncoderRequest& out)
            {
                if (!ZYAN_SUCCESS(ZydisEncoderDecodedInstructionToEncoderRequest(currentInstruction, currentOperands, currentInstruction->operand_count_visible, &out)))
                {
                    return false;
                }
                out.machine_mode = ZYDIS_MACHINE_MODE_LONG_64;
                out.prefixes &= ~SegmentPrefixes;

                for (std::uint8_t i = 0; i < currentInstruction->operand_count; i++)
                {
                    const ZydisDecodedOperand& operand = currentOperands[i];
                    if (operand.type != ZYDIS_OPERAND_TYPE_MEMORY || operand.mem.type != ZYDIS_MEMOP_TYPE_MEM)
                    {
                        continue;
                    }
                    if (operand.mem.segment == ZYDIS_REGISTER_GS || (operand.mem.segment == ZYDIS_REGISTER_FS && operand.visibility != ZYDIS_OPERAND_VISIBILITY_EXPLICIT))
                    {
                        return false;
                    }
                    if (operand.mem.segment == ZYDIS_REGISTER_FS && !RelocateFS(out.operands[i]))
                    {
                        return false;
                    }
                }
                return true;
            }

            /// Makes an FS-relative operand an absolute one: R13D = KPCR + offset.
            ///
            /// The guest's FS is the thread's KPCR. The host's FS belongs to the host.
            ///
            /// @param memory The operand, changed in place to address through R13D.
            /// @return Whether the LEA could be encoded.
            bool RelocateFS(ZydisEncoderOperand& memory)

            {
                ZydisEncoderRequest lea = Request(ZYDIS_MNEMONIC_LEA, { RegisterOperand(Address), memory });
                lea.operands[1].mem.size = 4;
                if (!Emit(lea))
                {
                    return false;
                }
                // LEA keeps the guest's flags intact.
                assembler.mov(x86::r14d, GetContextField(offsetof(execute::ThreadContext, KPCR)));
                assembler.lea(x86::r13d, x86::ptr(x86::r13d, x86::r14d));
                memory.mem.base = Address;
                memory.mem.index = ZYDIS_REGISTER_NONE;
                memory.mem.scale = 0;
                memory.mem.displacement = 0;
                return true;
            }

            /// With based addressing, makes an operand, if it is a memory access, one that
            /// reaches the guest's memory: the guest's base plus its 32-bit address.
            ///
            /// The address is computed into R13D where it may wrap around 4 GB, and LEA's
            /// operand, which accesses nothing, keeps 32 bits. Emits what that needs, so it
            /// comes right before the instruction, where the registers it uses have their
            /// values.
            ///
            /// @param operand The encoder operand, changed in place.
            /// @param decoded The instruction's operand it was made from.
            /// @return Whether the LEA it needed could be encoded.
            bool Rebase(ZydisEncoderOperand& operand, const ZydisDecodedOperand& decoded)
            {
                if (!based || operand.type != ZYDIS_OPERAND_TYPE_MEMORY || decoded.mem.type != ZYDIS_MEMOP_TYPE_MEM)
                {
                    return true;
                }
                auto& memory = operand.mem;
                const bool shortDisplacement = memory.displacement > -ShortDisplacement && memory.displacement < ShortDisplacement;
                if (memory.index == ZYDIS_REGISTER_NONE)
                {
                    // R9 already is ESP plus the base, and stack addresses never wrap.
                    if (memory.base == ZYDIS_REGISTER_ESP)
                    {
                        memory.base = ZYDIS_REGISTER_R9;
                        return true;
                    }
                    // The guest's registers are zero-extended.
                    if (memory.base != ZYDIS_REGISTER_NONE && shortDisplacement)
                    {
                        memory.index = Widened(memory.base);
                        memory.scale = 1;
                        memory.base = Base;
                        return true;
                    }
                    if (memory.base == ZYDIS_REGISTER_NONE && memory.displacement >= 0 && memory.displacement <= INT32_MAX)
                    {
                        memory.base = Base;
                        return true;
                    }
                }
                ZydisEncoderRequest lea = Request(ZYDIS_MNEMONIC_LEA, { RegisterOperand(Address), operand });
                lea.operands[1].mem.size = 4;
                if (!Emit(lea))
                {
                    return false;
                }
                memory.base = Base;
                memory.index = Widened(Address);
                memory.scale = 1;
                memory.displacement = 0;
                return true;
            }

            /// Rebases each operand of a request made from the instruction.
            ///
            /// @param out The request, changed in place.
            /// @return Whether every operand could be rebased.
            bool RebaseAll(ZydisEncoderRequest& out)
            {
                for (std::uint8_t i = 0; i < out.operand_count; i++)
                {
                    if (!Rebase(out.operands[i], currentOperands[i]))
                    {
                        return false;
                    }
                }
                return true;
            }

            /// Tells the instructions whose only use of ESP is to move it and address their own
            /// stack slots, through MoveStack and GetStackSlot: those Magnum T2 merges the
            /// moves of. A 32-bit PUSH of a register other than ESP or of an immediate, a
            /// 32-bit POP into a register other than ESP, and a CALL to a direct target.
            ///
            /// @param instruction The decoded instruction.
            /// @param operands Its decoded operands.
            /// @return Whether it is one of them.
            static bool IsStackMoveOnly(const ZydisDecodedInstruction& instruction, const ZydisDecodedOperand* operands)
            {
                const ZydisDecodedOperand& operand = operands[0];
                const bool otherRegister = operand.type == ZYDIS_OPERAND_TYPE_REGISTER && IsGPR32(operand.reg.value) && operand.reg.value != ZYDIS_REGISTER_ESP;
                switch (instruction.mnemonic)
                {
                case ZYDIS_MNEMONIC_PUSH:
                    return instruction.operand_width == 32 && (otherRegister || operand.type == ZYDIS_OPERAND_TYPE_IMMEDIATE);
                case ZYDIS_MNEMONIC_POP:
                    return instruction.operand_width == 32 && otherRegister;
                case ZYDIS_MNEMONIC_CALL:
                    return instruction.meta.branch_type != ZYDIS_BRANCH_TYPE_FAR && operand.type == ZYDIS_OPERAND_TYPE_IMMEDIATE;
                default:
                    return false;
                }
            }

            /// The stack pointer as translated code addresses the guest's stack with it: ESP,
            /// zero-extended, or with based addressing, ESP plus the base. Stack addresses
            /// never wrap around 4 GB.
            ///
            /// @return R9.
            static x86::Gp GetStackPointer()
            {
                return x86::r9;
            }

            /// @param displacement The slot's offset from ESP.
            /// @return The 4-byte stack slot at ESP plus @p displacement.
            x86::Mem GetStackSlot(std::int32_t displacement) const
            {
                return x86::dword_ptr(GetStackPointer(), pendingStack + displacement);
            }

            /// Moves ESP; LEA keeps the guest's flags intact.
            ///
            /// @param delta How many bytes to add to it.
            void MoveStack(std::int32_t delta)
            {
                // Deferred while the stack moves are being merged, or else done with those
                // deferred before it.
                if (!pendingStackMoves)
                {
                    firstMove = currentAddress;
                }
                lastMove = currentAddress;
                pendingStack += delta;
                pendingStackMoves++;
                if (!deferStack)
                {
                    FlushStack();
                }
            }

            /// Sets ESP to a guest address.
            ///
            /// @param value The 32-bit register that holds it.
            void SetStack(x86::Gp value)
            {
                // ESP is set whole: what was deferred no longer applies.
                FinishStackMoves();
                if (based)
                {
                    assembler.lea(x86::r9, x86::ptr(x86::r12, value.r64()));
                }
                else
                {
                    assembler.mov(x86::r9d, value);
                }
            }

            /// Loads the instruction's first operand, 32 bits, into a register.
            ///
            /// @param destination The register, in practice Scratch.
            /// @return Whether it could: false for registers other than the guest's 32-bit
            ///         general ones, or memory the encoder cannot reach.
            bool LoadFirstOperand(ZydisRegister destination)
            {
                const ZydisDecodedOperand& operand = currentOperands[0];
                if (operand.type == ZYDIS_OPERAND_TYPE_IMMEDIATE)
                {
                    ZydisEncoderRequest mov = Request(ZYDIS_MNEMONIC_MOV, { RegisterOperand(destination), ImmediateOperand(static_cast<std::int32_t>(operand.imm.value.s)) });
                    return Emit(mov);
                }
                if (operand.type == ZYDIS_OPERAND_TYPE_REGISTER)
                {
                    if (!IsGPR32(operand.reg.value))
                    {
                        return false;
                    }
                    ZydisEncoderRequest mov = Request(ZYDIS_MNEMONIC_MOV, { RegisterOperand(destination), RegisterOperand(operand.reg.value) });
                    return Emit(mov);
                }
                ZydisEncoderRequest original;
                if (!OriginalRequest(original))
                {
                    return false;
                }
                ZydisEncoderRequest mov = Request(ZYDIS_MNEMONIC_MOV, { RegisterOperand(destination), original.operands[0] });
                return Rebase(mov.operands[1], operand) && Emit(mov);
            }

            /// Pushes a 32-bit register onto the guest's stack.
            ///
            /// @param value The register.
            /// @return Continue.
            Outcome PushValue(x86::Gp value)
            {
                MoveStack(-4);
                assembler.mov(GetStackSlot(0), value);
                return Outcome::Continue;
            }

            /// Translates a 32-bit PUSH.
            ///
            /// @return Whether the block goes on; it stops at other widths and at operands it
            ///         cannot load.
            Outcome Push()
            {
                if (currentInstruction->operand_width != 32)
                {
                    return Unsupported();
                }
                // A register other than ESP, or an immediate, is stored as it is; anything else
                // is evaluated before ESP changes.
                const ZydisDecodedOperand& operand = currentOperands[0];
                if (operand.type == ZYDIS_OPERAND_TYPE_REGISTER && IsGPR32(operand.reg.value) && operand.reg.value != ZYDIS_REGISTER_ESP)
                {
                    return PushValue(GetHostGPR32(operand.reg.value));
                }
                if (operand.type == ZYDIS_OPERAND_TYPE_IMMEDIATE)
                {
                    MoveStack(-4);
                    assembler.mov(GetStackSlot(0), static_cast<std::int32_t>(operand.imm.value.s));
                    return Outcome::Continue;
                }
                if (!LoadFirstOperand(Scratch))
                {
                    return Unsupported();
                }
                return PushValue(x86::r14d);
            }

            /// Translates a 32-bit POP, to a register or to memory, whose store marks its pages.
            ///
            /// @return Whether the block goes on; it stops at other widths and at operands it
            ///         cannot encode.
            Outcome Pop()
            {
                if (currentInstruction->operand_width != 32)
                {
                    return Unsupported();
                }
                const ZydisDecodedOperand& operand = currentOperands[0];
                if (operand.type == ZYDIS_OPERAND_TYPE_REGISTER)
                {
                    if (!IsGPR32(operand.reg.value))
                    {
                        return Unsupported();
                    }
                    if (operand.reg.value == ZYDIS_REGISTER_ESP)
                    {
                        assembler.mov(x86::r14d, GetStackSlot(0));
                        SetStack(x86::r14d);
                    }
                    else
                    {
                        assembler.mov(GetHostGPR32(operand.reg.value), GetStackSlot(0));
                        MoveStack(4);
                    }
                    return Outcome::Continue;
                }
                // A memory destination is addressed with the incremented ESP.
                ZydisEncoderRequest original;
                if (!OriginalRequest(original))
                {
                    return Unsupported();
                }
                assembler.mov(x86::r14d, GetStackSlot(0));
                MoveStack(4);
                const bool marked = operand.mem.base != ZYDIS_REGISTER_ESP;
                if (marked && !PreparePage(original.operands[0], 4))
                {
                    return Unsupported();
                }
                ZydisEncoderRequest store = Request(ZYDIS_MNEMONIC_MOV, { original.operands[0], RegisterOperand(Scratch) });
                if (!Rebase(store.operands[0], operand) || !Emit(store))
                {
                    return Unsupported();
                }
                if (marked)
                {
                    MarkPages(4);
                }
                return Outcome::Continue;
            }

            /// Translates PUSHFD, through the host's stack.
            ///
            /// @return Continue.
            Outcome PushFlags()
            {
                assembler.pushfq();
                assembler.pop(x86::r14);
                return PushValue(x86::r14d);
            }

            /// Translates POPFD, through the host's stack.
            ///
            /// @return Continue.
            Outcome PopFlags()
            {
                assembler.mov(x86::r14d, GetStackSlot(0));
                MoveStack(4);
                assembler.push(x86::r14);
                assembler.popfq();
                return Outcome::Continue;
            }

            /// Translates PUSHAD: EAX, ECX, EDX, EBX, the original ESP, EBP, ESI, EDI, from the
            /// top down.
            ///
            /// @return Continue.
            Outcome PushAll()
            {
                MoveStack(-32);
                for (std::uint32_t i = 0; i < 8; i++)
                {
                    const x86::Mem slot = GetStackSlot(std::int32_t(28 - i * 4));
                    if (i == 4)
                    {
                        assembler.lea(x86::r14d, x86::ptr(GetStackPointer(), 32));
                        assembler.mov(slot, x86::r14d);
                    }
                    else
                    {
                        assembler.mov(slot, x86::gpd(i));
                    }
                }
                return Outcome::Continue;
            }

            /// Translates POPAD, which skips the saved ESP.
            ///
            /// @return Continue.
            Outcome PopAll()
            {
                for (std::uint32_t i = 0; i < 8; i++)
                {
                    if (i != 4)
                    {
                        assembler.mov(x86::gpd(i), GetStackSlot(std::int32_t(28 - i * 4)));
                    }
                }
                MoveStack(32);
                return Outcome::Continue;
            }

            /// Translates LEAVE.
            ///
            /// @return Continue.
            Outcome Leave()
            {
                SetStack(x86::ebp);
                assembler.mov(x86::ebp, GetStackSlot(0));
                MoveStack(4);
                return Outcome::Continue;
            }

            /// @return The guest target of a relative branch; none where the instruction's
            ///         first operand is not an immediate.
            std::optional<guest::Address> GetBranchTarget() const
            {
                ZyanU64 target = 0;
                if (currentOperands[0].type != ZYDIS_OPERAND_TYPE_IMMEDIATE || !ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(currentInstruction, &currentOperands[0], currentAddress, &target)))
                {
                    return std::nullopt;
                }
                return static_cast<guest::Address>(target);
            }

            /// Translates a conditional branch, JECXZ or LOOP: linkable exits to the next
            /// instruction and to the target.
            ///
            /// @return EndBlock; it also stops at JCXZ, a 16-bit LOOP, or a target it cannot
            ///         compute.
            Outcome ConditionalBranch()
            {
                const std::optional<guest::Address> target = GetBranchTarget();
                if (!target)
                {
                    return Unsupported();
                }
                Label taken = assembler.new_label();
                switch (currentInstruction->mnemonic)
                {
                case ZYDIS_MNEMONIC_JECXZ:
                    assembler.jecxz(x86::ecx, taken);
                    break;
                case ZYDIS_MNEMONIC_LOOP:
                case ZYDIS_MNEMONIC_LOOPE:
                case ZYDIS_MNEMONIC_LOOPNE: {
                    if (currentInstruction->address_width != 32)
                    {
                        return Unsupported();
                    }
                    // LOOP leaves the flags alone, so the count goes through LEA and JECXZ.
                    Label done = assembler.new_label();
                    assembler.lea(x86::ecx, x86::ptr(x86::ecx, -1));
                    assembler.jecxz(x86::ecx, done);
                    if (currentInstruction->mnemonic == ZYDIS_MNEMONIC_LOOPE)
                    {
                        assembler.jz(taken);
                    }
                    else if (currentInstruction->mnemonic == ZYDIS_MNEMONIC_LOOPNE)
                    {
                        assembler.jnz(taken);
                    }
                    else
                    {
                        assembler.jmp(taken);
                    }
                    assembler.bind(done);
                    break;
                }
                default:
                    if (currentInstruction->mnemonic == ZYDIS_MNEMONIC_JCXZ)
                    {
                        return Unsupported();
                    }
                    // Jcc encodes its condition in the low opcode bits, as AsmJit numbers them.
                    assembler.j(static_cast<x86::CondCode>(currentInstruction->opcode & 0x0F), taken);
                    break;
                }
                LinkableExit(nextAddress);
                assembler.bind(taken);
                LinkableExit(*target);
                return Outcome::EndBlock;
            }

            /// Translates JMP: a linkable exit to a direct target, or an indirect exit.
            ///
            /// @return EndBlock.
            Outcome Jump()
            {
                if (const std::optional<guest::Address> target = GetBranchTarget())
                {
                    LinkableExit(*target);
                    return Outcome::EndBlock;
                }
                if (!LoadFirstOperand(Scratch))
                {
                    return Unsupported();
                }
                IndirectExit();
                return Outcome::EndBlock;
            }

            /// Translates CALL as a host call too, so that the guest's return is a host
            /// return, which the processor predicts.
            ///
            /// The block goes on after it, where the return lands: see EmitReturnCheck. A
            /// direct call is linkable, as a jump is, though its unlinked path is cold; an
            /// indirect one calls what the table has for its target.
            ///
            /// @return Continue, or EndBlock where its target cannot be loaded.
            Outcome Call()
            {
                const std::optional<guest::Address> target = GetBranchTarget();
                // An indirect target is evaluated before the return address is pushed.
                if (!target && !LoadFirstOperand(Scratch))
                {
                    return Unsupported();
                }
                MoveStack(-4);
                assembler.mov(GetStackSlot(0), nextAddress);
                FlushStack();
                CallPushed(target, nextAddress, currentFlagsLiveAfter);
                return Outcome::Continue;
            }

        public:
            /// Emits the rest of a call, once its return address is pushed.
            ///
            /// A call to the next instruction, which pops its own address rather than
            /// returning, only pushes it.
            ///
            /// @param target The call's guest target; none for the guest address in R14D.
            /// @param next Where its return goes on.
            /// @param flagsLiveAfter Whether the flags may be read there.
            void CallPushed(std::optional<guest::Address> target, guest::Address next, bool flagsLiveAfter)
            {
                nextAddress = next;
                currentFlagsLiveAfter = flagsLiveAfter;
                // A call to the next instruction, which pops its own address rather than
                // returning, only pushes it.
                if (target == nextAddress)
                {
                    return;
                }
                if (target)
                {
                    successors.push_back(*target);
                    AlignLinkable();
                    Label site = assembler.new_label();
                    assembler.bind(site);
                    // CALL rel32, to the unlinked path until linked.
                    assembler.call(Cold(ColdKind::UnlinkedCall, *target, site));
                }
                else
                {
                    const SpanScope scope(*this, CodePart::IndirectLookup);
                    assembler.mov(x86::r11, x86::qword_ptr(Context, static_cast<std::int32_t>(offsetof(execute::ThreadContext, IndirectTable))));
                    assembler.movzx(x86::r13d, x86::r14w);
                    static_assert(BlockLinker::IndirectIndexBits == 16);
                    assembler.call(x86::qword_ptr(x86::r11, x86::r13, 3));
                }
                EmitReturnCheck();
            }

            /// Branches as a Jcc does, through linkable exits.
            ///
            /// @param condition The condition.
            /// @param taken Where to go on where it holds.
            /// @param notTaken Where to go on otherwise.
            void BranchOn(x86::CondCode condition, guest::Address taken, guest::Address notTaken)
            {
                Label holds = assembler.new_label();
                assembler.j(condition, holds);
                LinkableExit(notTaken);
                assembler.bind(holds);
                LinkableExit(taken);
            }

            /// Branches on ECX, as JECXZ and LOOP do. JECXZ reaches only a short way, so it
            /// jumps over a jump.
            ///
            /// @param zero Where to go on where ECX is zero.
            /// @param condition Otherwise, the condition to branch on as BranchOn does; none
            ///        to go on at @p taken.
            /// @param taken Where to go on where @p condition holds, or has none.
            /// @param notTaken Where to go on where it does not.
            void BranchOnCount(guest::Address zero, std::optional<x86::CondCode> condition, guest::Address taken, guest::Address notTaken)
            {
                Label isZero = assembler.new_label();
                Label notZero = assembler.new_label();
                assembler.jecxz(x86::ecx, isZero);
                assembler.jmp(notZero);
                assembler.bind(isZero);
                LinkableExit(zero);
                assembler.bind(notZero);
                if (condition)
                {
                    BranchOn(*condition, taken, notTaken);
                }
                else
                {
                    LinkableExit(taken);
                }
            }

            /// Write marks for a store at the guest address LEA computes from a memory
            /// operand: its pages, before it. MarkPagesOf marks them after it.
            ///
            /// @param address The store's memory operand.
            /// @param size How many bytes it stores.
            void PreparePagesOf(x86::Mem address, std::int32_t size)
            {
                address.set_size(4);
                assembler.lea(marks::Page, address);
                ToPages(size);
            }

            /// Marks the pages PreparePagesOf computed, after the store.
            ///
            /// @param size How many bytes it stored.
            void MarkPagesOf(std::int32_t size)
            {
                MarkPages(size);
            }

            /// Write marks for a repeated string instruction: where its base starts, before
            /// it. MarkRangeOf marks the range after it.
            ///
            /// @param start The register its base starts in.
            void PrepareRangeOf(const x86::Gp& start)
            {
                assembler.mov(marks::Page, start.r32());
            }

            /// Marks the pages a repeated string instruction wrote, after it: see MarkRange.
            ///
            /// @param end The register its base ended in.
            /// @param size The size of its elements, in bytes.
            void MarkRangeOf(const x86::Gp& end, std::int32_t size)

            {
                MarkRange(end.r32(), size);
            }

        private:
            /// Emits the check where a call returns, with the guest address the return came
            /// back to in R14D: on in the block where it is the one after the call, else to
            /// what the table has for it.
            ///
            /// Where the flags may be read after the call, the check leaves them as they are,
            /// borrowing RCX, at the cost of a taken branch. The checked value is aligned and
            /// recorded in the ReturnCheck list, with the value that retires the check.
            void EmitReturnCheck()
            {
                const SpanScope scope(*this, CodePart::ReturnCheck);
                // The checked value's offset in its instruction, after REX, opcode and ModRM.
                constexpr std::size_t ValueOffset = 3;
                const auto pad = [&]
                {
                    while ((assembler.offset() + ValueOffset) % 4 != 0)
                    {
                        assembler.embed_uint8(0x90);
                    }
                };
                const auto record = [&](std::uint32_t retired)
                {
                    returnChecks.push_back({ static_cast<std::uint32_t>(assembler.offset() + ValueOffset - IndirectEntrySize), retired });
                };
                // No guest code lies at the address a retired check accepts.
                constexpr std::uint32_t Nowhere = 0xFFFFFFFF;
                if (currentFlagsLiveAfter)
                {
                    assembler.mov(x86::r13, x86::rcx);
                    pad();
                    record(0u - Nowhere);
                    // LEA ECX, [R14 + disp32]: ECX is zero where R14D is nextAddress.
                    static constexpr std::uint8_t Lea[] = { 0x41, 0x8D, 0x8E };
                    assembler.embed(Lea, sizeof(Lea));
                    assembler.embed_uint32(0u - nextAddress);
                    Label hit = assembler.new_label();
                    assembler.short_().jecxz(x86::ecx, hit);
                    assembler.jmp(Cold(ColdKind::ReturnMissKeepingFlags));
                    assembler.bind(hit);
                    assembler.mov(x86::rcx, x86::r13);
                    return;
                }
                pad();
                record(Nowhere);
                // CMP R14D, imm32.
                static constexpr std::uint8_t Cmp[] = { 0x41, 0x81, 0xFE };
                assembler.embed(Cmp, sizeof(Cmp));
                assembler.embed_uint32(nextAddress);
                assembler.jne(Cold(ColdKind::ReturnMiss));
            }

            /// Translates RET: returns as the host does, to the return check of the call that
            /// made the return frame, or to the sentinel, with the return address in R14D.
            ///
            /// @return EndBlock.
            Outcome Ret()
            {
                ReturnFrom(currentInstruction->operand_count_visible > 0 ? static_cast<std::uint16_t>(currentOperands[0].imm.value.u) : std::uint16_t{ 0 });
                return Outcome::EndBlock;
            }

            /// A guest memory operand for the encoder, 4 bytes in size.
            ///
            /// @param operand The decoded memory operand, whose base, index and scale it takes.
            /// @param displacement Its displacement.
            /// @return The encoder operand.
            static ZydisEncoderOperand GetEncoderMemory(const ZydisDecodedOperand& operand, std::int64_t displacement)
            {
                ZydisEncoderOperand memory{};
                memory.type = ZYDIS_OPERAND_TYPE_MEMORY;
                memory.mem.base = operand.mem.base;
                memory.mem.index = operand.mem.index;
                memory.mem.scale = operand.mem.index == ZYDIS_REGISTER_NONE ? 0 : operand.mem.scale;
                memory.mem.displacement = displacement;
                memory.mem.size = 4;
                return memory;
            }

            /// R13D = the guest's 32-bit address of a memory operand, wrapping as the guest's
            /// does.
            ///
            /// @param operand The decoded memory operand.
            /// @return Whether the LEA could be encoded.
            bool AddressInto(const ZydisDecodedOperand& operand)
            {
                ZydisEncoderRequest lea = Request(ZYDIS_MNEMONIC_LEA, { RegisterOperand(Address), GetEncoderMemory(operand, operand.mem.disp.value) });
                return Emit(lea);
            }

            /// Translates any other instruction, re-encoded, with what Magnum planned for it.
            ///
            /// @return Whether the block goes on.
            Outcome Rewritten()
            {
                if (currentRewrite && currentRewrite->Kind == StackForwarding::Rewrite::Reuse)
                {
                    annotations.push_back({ TranslationStage::Reuse, currentAddress, currentAddress, {} });
                    rebuiltLoads++;
                    return Outcome::Continue;
                }
                if (currentRewrite && currentRewrite->Kind == StackForwarding::Rewrite::Rebuild && RebuildLoad())
                {
                    return Outcome::Continue;
                }
                if (currentRewrite && currentRewrite->Kind == StackForwarding::Rewrite::Convert)
                {
                    const auto stash = StashRegister(currentRewrite->Stash);
                    const auto source = GetHostGPR32(currentOperands[1].reg.value);
                    annotations.push_back({ TranslationStage::Convert, currentAddress, currentAddress, {} });
                    // Only the low lane is used. An independent merge source breaks the
                    // dependency between consecutive conversions to the same guest XMM.
                    if (features.AVX)
                    {
                        assembler.vcvtsi2ss(stash, x86::xmm8, source);
                    }
                    else
                    {
                        assembler.xorps(stash, stash);
                        assembler.cvtsi2ss(stash, source);
                    }
                    return Outcome::Continue;
                }
                if (currentRewrite && currentRewrite->Kind == StackForwarding::Rewrite::StoreConverted)
                {
                    StashStore();
                    return Outcome::Continue;
                }
                const Outcome outcome = Reencode();
                if (outcome == Outcome::Continue && currentRewrite && currentRewrite->Kind == StackForwarding::Rewrite::Stash)
                {
                    StashStore();
                }
                return outcome;
            }

            /// @param stash A stash's index.
            /// @return The XMM register that holds it.
            static x86::Vec StashRegister(std::int32_t stash)
            {
                return x86::xmm(static_cast<std::uint32_t>(StackForwarding::FirstStash + stash));
            }

            /// @param reg One of the guest's XMM registers.
            /// @return The host's XMM register that holds it: the same one.
            static x86::Vec GetGuestXMM(ZydisRegister reg)
            {
                return x86::xmm(static_cast<std::uint32_t>(reg - ZYDIS_REGISTER_XMM0));
            }

            /// Saves a store's value, or emits the store itself when the conversion
            /// already placed the value in its stash. Neither changes flags.
            void StashStore()
            {
                const x86::Vec stash = StashRegister(currentRewrite->Stash);
                const ZydisDecodedOperand& source = currentOperands[1];
                if (currentRewrite->Kind == StackForwarding::Rewrite::StoreConverted)
                {
                    const auto offset = static_cast<std::int32_t>(currentOperands[0].mem.disp.value);
                    assembler.movss(x86::dword_ptr(based ? x86::r9 : x86::r9d, offset), stash);
                }
                else if (source.type == ZYDIS_OPERAND_TYPE_IMMEDIATE)
                {
                    assembler.mov(x86::r14d, static_cast<std::uint32_t>(source.imm.value.u));
                    assembler.movd(stash, x86::r14d);
                }
                else if (IsGPR32(source.reg.value))
                {
                    assembler.movd(stash, GetHostGPR32(source.reg.value));
                }
                else
                {
                    assembler.movaps(stash, GetGuestXMM(source.reg.value));
                }
                stashedBy[currentRewrite->Stash] = currentIndex;
                stashed[currentRewrite->Stash] = true;
                annotations.push_back({ TranslationStage::Stash, currentAddress, currentAddress, {} });
                stashedStores++;
            }

            /// Builds the 16-byte load from the stash registers and 4-byte loads of the other
            /// lanes, which the host forwards from any store: lanes 0 and 1 are interleaved
            /// into the destination, lanes 2 and 3 into XMM10, which then fills its high half.
            ///
            /// @return Whether it did; false, before emitting anything, unless this
            ///         translation stashed every lane the plan takes from a stash register.
            bool RebuildLoad()
            {
                for (std::uint8_t lane = 0; lane < StackForwarding::LaneCount; lane++)
                {
                    const std::int8_t stash = currentRewrite->Lanes[lane];
                    if (stash != StackForwarding::FromMemory && (!stashed[stash] || stashedBy[stash] != currentRewrite->StashedBy[lane]))
                    {
                        return false;
                    }
                }
                const x86::Vec destination = GetGuestXMM(currentOperands[0].reg.value);
                const auto displacement = static_cast<std::int32_t>(currentOperands[1].mem.disp.value);
                // Lane's value: its stash register, or temporary loaded from memory.
                const auto lane = [&](std::uint8_t index, x86::Vec temporary)
                {
                    const std::int8_t stash = currentRewrite->Lanes[index];
                    if (stash != StackForwarding::FromMemory)
                    {
                        return StashRegister(stash);
                    }
                    assembler.movss(temporary, GetStackSlot(displacement + index * 4));
                    return temporary;
                };
                const auto pair = [&](std::uint8_t index, x86::Vec target, x86::Vec temporary)
                {
                    const auto low = lane(index, target);
                    const auto high = lane(index + 1, temporary);
                    if (features.AVX)
                    {
                        assembler.vunpcklps(target, low, high);
                    }
                    else
                    {
                        if (low != target)
                        {
                            assembler.movaps(target, low);
                        }
                        assembler.unpcklps(target, high);
                    }
                };
                pair(0, destination, x86::xmm9);
                pair(2, x86::xmm10, x86::xmm11);
                assembler.movlhps(destination, x86::xmm10);
                annotations.push_back({ TranslationStage::Rebuild, currentAddress, currentAddress, {} });
                rebuiltLoads++;
                return true;
            }

            /// Re-encodes the instruction for the host, rebased where memory is based, and
            /// marks the pages its store writes as the instruction's WritePlan says.
            ///
            /// @return Whether the block goes on; it stops at what cannot be encoded.
            Outcome Reencode()
            {
                ZydisEncoderRequest encoderRequest;
                if (!OriginalRequest(encoderRequest))
                {
                    return Unsupported();
                }
                const Writes written = GetWrites();
                const bool own = currentWritePlan.Mark == WritePlan::Kind::Own || written.Operand < 0;
                if (own && !Span(CodePart::WriteMarks, [&]
                {
                    return PrepareMarks(written, encoderRequest);
                }))
                {
                    return Unsupported();
                }
                Outcome outcome = Outcome::Continue;
                if (based)
                {
                    outcome = ReencodeBased(encoderRequest);
                }
                else
                {
                    std::optional<x86::Gp> borrowed;
                    if (!BorrowAddress(encoderRequest, borrowed) || !Emit(encoderRequest))
                    {
                        outcome = Unsupported();
                    }
                    else if (borrowed)
                    {
                        assembler.mov(*borrowed, x86::r14);
                    }
                }
                if (outcome == Outcome::Continue && own)
                {
                    const SpanScope scope(*this, CodePart::WriteMarks);
                    FinishMarks(written);
                }
                else if (outcome == Outcome::Continue && currentWritePlan.Mark == WritePlan::Kind::Span && !Span(CodePart::WriteMarks, [&]
                {
                    return MarkSpan(written);
                }))
                {
                    return Unsupported();
                }
                return outcome;
            }

            /// What the instruction writes of guest memory, other than its stack.
            ///
            /// A memory operand, by its index, or the base register of an implicit one such as
            /// a string instruction's; repeated, the range from where the base started, by
            /// elements of Size bytes.
            struct Writes
            {
                /// The written visible memory operand's index, or -1.
                std::int32_t Operand = -1;
                /// The base register of the written implicit or repeated memory operand.
                ZydisRegister Implicit = ZYDIS_REGISTER_NONE;
                /// Whether a REP prefix repeats the write.
                bool Repeated = false;
                /// The size of the write, or of each repeated element, in bytes.
                std::int32_t Size = 0;

                /// @return Whether the instruction writes guest memory at all.
                bool Any() const noexcept
                {
                    return Operand >= 0 || Implicit != ZYDIS_REGISTER_NONE;
                }
            };

            /// @return What the instruction writes of guest memory, other than its stack.
            Writes GetWrites() const
            {
                Writes found;
                for (std::uint8_t i = 0; i < currentInstruction->operand_count; i++)
                {
                    const ZydisDecodedOperand& operand = currentOperands[i];
                    if (operand.type != ZYDIS_OPERAND_TYPE_MEMORY || operand.mem.type != ZYDIS_MEMOP_TYPE_MEM || (operand.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE) == 0 || operand.mem.base == ZYDIS_REGISTER_ESP)
                    {
                        continue;
                    }
                    found.Repeated = (currentInstruction->attributes & ZYDIS_ATTRIB_HAS_REP) != 0 && IsGPR32(operand.mem.base);
                    found.Size = operand.size / 8;
                    if (i < currentInstruction->operand_count_visible && !found.Repeated)
                    {
                        found.Operand = i;
                    }
                    else
                    {
                        found.Implicit = operand.mem.base;
                    }
                }
                return found;
            }

            /// @param written The single instruction's write, never a gathered range.
            /// @return The span whose endpoints need marking after a successful store.
            /// @note MOVAPS faults unless its 16 bytes are aligned. The page size and
            /// guest base are multiples of 16, so the first byte covers the whole store.
            std::int32_t GetMarkSpan(const Writes& written) const
            {
                static_assert(guest::WriteMarks::PageShift >= 4);
                if (written.Operand >= 0 && written.Size == 16 && currentInstruction->mnemonic == ZYDIS_MNEMONIC_MOVAPS)
                {
                    return 1;
                }
                return written.Size;
            }

            /// Before the instruction, whose writes to its registers would change it: the pages
            /// of its store's first and last bytes into marks::Page and marks::Last, or for a
            /// repeated one, where its base starts. See amd64::marks.
            ///
            /// @param written What the instruction writes.
            /// @param encoderRequest The instruction, before it is rebased.
            /// @return Whether it could: false for an implicit base other than the guest's
            ///         32-bit general registers, or an address that cannot be encoded.
            bool PrepareMarks(const Writes& written, const ZydisEncoderRequest& encoderRequest)
            {
                if (written.Operand >= 0)
                {
                    return PreparePage(encoderRequest.operands[written.Operand], GetMarkSpan(written));
                }
                if (written.Implicit != ZYDIS_REGISTER_NONE)
                {
                    if (!IsGPR32(written.Implicit))
                    {
                        return false;
                    }
                    assembler.mov(marks::Page, GetHostGPR32(written.Implicit));
                    if (!written.Repeated)
                    {
                        ToPages(written.Size);
                    }
                }
                return true;
            }

            /// After the instruction, marks the pages PrepareMarks prepared.
            ///
            /// @param written What the instruction writes.
            void FinishMarks(const Writes& written)
            {
                if (written.Repeated)
                {
                    MarkRange(GetHostGPR32(written.Implicit), written.Size);
                }
                else if (written.Any())
                {
                    MarkPages(GetMarkSpan(written));
                }
            }

            /// After the last of the stores that share their marks, marks the pages of the span
            /// WritePlan gathered, through the registers they all used.
            ///
            /// @param written What the instruction writes: a visible memory operand.
            /// @return Whether the address could be encoded.
            bool MarkSpan(const Writes& written)
            {
                const ZydisDecodedOperand& store = currentOperands[written.Operand];
                ZydisEncoderOperand memory{};
                memory.type = ZYDIS_OPERAND_TYPE_MEMORY;
                memory.mem.base = store.mem.base;
                memory.mem.index = store.mem.index;
                memory.mem.scale = store.mem.index == ZYDIS_REGISTER_NONE ? 0 : store.mem.scale;
                memory.mem.displacement = currentWritePlan.First;
                if (!PreparePage(memory, currentWritePlan.Size))
                {
                    return false;
                }
                MarkPages(currentWritePlan.Size);
                return true;
            }

            /// marks::Page and marks::Last = the pages of the first and last bytes of a store.
            ///
            /// @param memory The store's guest memory operand.
            /// @param size How many bytes it stores.
            /// @return Whether the LEA could be encoded.
            bool PreparePage(const ZydisEncoderOperand& memory, std::int32_t size)
            {
                ZydisEncoderRequest lea = Request(ZYDIS_MNEMONIC_LEA, { RegisterOperand(ZYDIS_REGISTER_R11D), memory });
                lea.operands[1].mem.size = 4;
                if (!Emit(lea))
                {
                    return false;
                }
                ToPages(size);
                return true;
            }

            /// From the address of a store in marks::Page, the pages of its first and last
            /// bytes. Single-page stores need only the first. Without BMI2, SHR changes the flags, which stay
            /// on the host's stack meanwhile.
            ///
            /// @param size How many bytes it stores.
            void ToPages(std::int32_t size)
            {
                const bool last = size > 1;
                if (last)
                {
                    assembler.lea(marks::Last, x86::ptr(marks::Page, size - 1));
                }
                if (features.BMI2)
                {
                    assembler.shrx(marks::Page, marks::Page, marks::Count);
                    if (last)
                    {
                        assembler.shrx(marks::Last, marks::Last, marks::Count);
                    }
                    return;
                }
                assembler.pushfq();
                assembler.shr(marks::Page, guest::WriteMarks::PageShift);
                if (last)
                {
                    assembler.shr(marks::Last, guest::WriteMarks::PageShift);
                }
                assembler.popfq();
            }

            /// Marks the pages ToPages computed, after the store: the same page twice, unless
            /// it crossed into the next.
            ///
            /// @param size How many bytes it stored.
            void MarkPages(std::int32_t size)
            {
                assembler.mov(x86::byte_ptr(marks::Map, marks::Page.r64()), guest::WriteMarks::Written);
                if (size > 1)
                {
                    assembler.mov(x86::byte_ptr(marks::Map, marks::Last.r64()), guest::WriteMarks::Written);
                }
            }

            /// Marks the pages a repeated string instruction wrote, its base having started at
            /// marks::Page and ended at @p end: `[start, end)` forwards, and backwards the
            /// elements from end's next to start's.
            ///
            /// Byte marks, so that nothing past them is marked. The loop is the one branch
            /// writes take, as long as the copy or fill itself.
            ///
            /// @param end The register the base ended in.
            /// @param size The size of the elements, in bytes.
            void MarkRange(x86::Gp end, std::int32_t size)
            {
                Label backwards = assembler.new_label();
                Label ordered = assembler.new_label();
                Label next = assembler.new_label();
                assembler.pushfq();
                assembler.mov(x86::r13d, end);
                assembler.cmp(marks::Page, x86::r13d);
                assembler.ja(backwards);
                assembler.lea(x86::r13d, x86::ptr(x86::r13d, -1));
                assembler.jmp(ordered);
                assembler.bind(backwards);
                assembler.lea(x86::r14d, x86::ptr(x86::r13d, size));
                assembler.lea(x86::r13d, x86::ptr(marks::Page, size - 1));
                assembler.mov(marks::Page, x86::r14d);
                assembler.bind(ordered);
                assembler.shr(marks::Page, guest::WriteMarks::PageShift);
                assembler.shr(x86::r13d, guest::WriteMarks::PageShift);
                assembler.bind(next);
                assembler.mov(x86::byte_ptr(marks::Map, marks::Page.r64()), guest::WriteMarks::Written);
                assembler.inc(marks::Page);
                assembler.cmp(marks::Page, x86::r13d);
                assembler.jbe(next);
                assembler.popfq();
            }

            /// Re-encodes the instruction with based addressing.
            ///
            /// Memory operands are rebased; an ESP the instruction writes is computed in R14D
            /// and set from there; and the registers that implicit memory operands such as
            /// string instructions' use get the base added for the instruction, which then uses
            /// 64-bit addressing, and taken off again.
            ///
            /// @param encoderRequest The instruction, changed in place.
            /// @return Whether the block goes on; it stops at what it cannot combine or encode.
            Outcome ReencodeBased(ZydisEncoderRequest& encoderRequest)
            {
                bool stackWritten = false;
                std::array<ZydisRegister, 2> implicitBases{};
                std::size_t implicitCount = 0;
                for (std::uint8_t i = 0; i < currentInstruction->operand_count; i++)
                {
                    const ZydisDecodedOperand& operand = currentOperands[i];
                    const bool visible = i < currentInstruction->operand_count_visible;
                    if (WritesStackPointer(operand))
                    {
                        if (!visible || operand.reg.value != ZYDIS_REGISTER_ESP)
                        {
                            return Unsupported();
                        }
                        stackWritten = true;
                    }
                    if (visible || operand.type != ZYDIS_OPERAND_TYPE_MEMORY || operand.mem.type != ZYDIS_MEMOP_TYPE_MEM)
                    {
                        continue;
                    }
                    const ZydisRegister base = operand.mem.base;
                    if (!IsGPR32(base) || base == ZYDIS_REGISTER_ESP)
                    {
                        return Unsupported();
                    }
                    if (std::find(implicitBases.begin(), implicitBases.begin() + implicitCount, base) == implicitBases.begin() + implicitCount)
                    {
                        if (implicitCount == implicitBases.size())
                        {
                            return Unsupported();
                        }
                        implicitBases[implicitCount++] = base;
                    }
                }
                if (stackWritten)
                {
                    if (implicitCount != 0)
                    {
                        return Unsupported();
                    }
                    assembler.mov(x86::r14d, x86::r9d);
                    for (std::uint8_t i = 0; i < encoderRequest.operand_count; i++)
                    {
                        ZydisEncoderOperand& operand = encoderRequest.operands[i];
                        if (operand.type == ZYDIS_OPERAND_TYPE_REGISTER && operand.reg.value == ZYDIS_REGISTER_ESP)
                        {
                            operand.reg.value = Scratch;
                        }
                    }
                }
                if (!RebaseAll(encoderRequest))
                {
                    return Unsupported();
                }
                if (GetBorrowedAddress(encoderRequest) && (stackWritten || implicitCount != 0))
                {
                    return Unsupported();
                }
                std::optional<x86::Gp> borrowed;
                if (!BorrowAddress(encoderRequest, borrowed))
                {
                    return Unsupported();
                }
                for (std::size_t i = 0; i < implicitCount; i++)
                {
                    const x86::Gp reg = GetHostGPR32(implicitBases[i]).r64();
                    assembler.lea(reg, x86::ptr(reg, x86::r12));
                }
                if (implicitCount != 0)
                {
                    encoderRequest.address_size_hint = ZYDIS_ADDRESS_SIZE_HINT_64;
                }
                if (!Emit(encoderRequest))
                {
                    return Unsupported();
                }
                // The base's low half is zero, so the low half is the guest's address.
                for (std::size_t i = 0; i < implicitCount; i++)
                {
                    const x86::Gp reg = GetHostGPR32(implicitBases[i]);
                    assembler.mov(reg, reg);
                }
                if (borrowed)
                {
                    assembler.mov(*borrowed, x86::r14);
                }
                if (stackWritten)
                {
                    SetStack(x86::r14d);
                }
                return Outcome::Continue;
            }

            /// The memory operand whose address needs a REX prefix, which AH, CH, DH and BH
            /// cannot be encoded along: one through R9, R12 or R13, or ESP, which becomes R9.
            ///
            /// @param encoderRequest The instruction.
            /// @return The operand, or null where the instruction uses no high byte register
            ///         or no such operand.
            ZydisEncoderOperand* GetBorrowedAddress(ZydisEncoderRequest& encoderRequest) const
            {
                if (!UsesHighByte())
                {
                    return nullptr;
                }
                for (std::uint8_t i = 0; i < encoderRequest.operand_count; i++)
                {
                    ZydisEncoderOperand& operand = encoderRequest.operands[i];
                    if (operand.type == ZYDIS_OPERAND_TYPE_MEMORY && (IsExtended(operand.mem.base) || IsExtended(operand.mem.index) || operand.mem.base == ZYDIS_REGISTER_ESP))
                    {
                        return &operand;
                    }
                }
                return nullptr;
            }

            /// Puts the address of GetBorrowedAddress's operand in a guest register the
            /// instruction does not use, kept meanwhile in R14, for the caller to put back
            /// after the instruction.
            ///
            /// @param encoderRequest The instruction, whose operand is changed in place.
            /// @param borrowed Gets the borrowed register, where one was needed.
            /// @return Whether it could, also where none was needed; false where no register is
            ///         free or the LEA cannot be encoded.
            bool BorrowAddress(ZydisEncoderRequest& encoderRequest, std::optional<x86::Gp>& borrowed)
            {
                ZydisEncoderOperand* const operand = GetBorrowedAddress(encoderRequest);
                if (!operand)
                {
                    return true;
                }
                const std::optional<ZydisRegister> free = GetUnusedRegister();
                if (!free)
                {
                    return false;
                }
                borrowed = GetHostGPR32(*free).r64();
                assembler.mov(x86::r14, *borrowed);
                // The guest's 32-bit address, zero-extended, or with the base, the host's.
                ZydisEncoderRequest lea = Request(ZYDIS_MNEMONIC_LEA, { RegisterOperand(based ? Widened(*free) : *free), *operand });
                lea.operands[1].mem.size = based ? 8 : 4;
                if (!Emit(lea))
                {
                    return false;
                }
                operand->mem.base = Widened(*free);
                operand->mem.index = ZYDIS_REGISTER_NONE;
                operand->mem.scale = 0;
                operand->mem.displacement = 0;
                return true;
            }

            /// @return Whether a register operand of the instruction is AH, CH, DH or BH.
            bool UsesHighByte() const
            {
                for (std::uint8_t i = 0; i < currentInstruction->operand_count; i++)
                {
                    if (currentOperands[i].type == ZYDIS_OPERAND_TYPE_REGISTER && IsHighByte(currentOperands[i].reg.value))
                    {
                        return true;
                    }
                }
                return false;
            }

            /// @return A guest register, other than ESP, that none of the instruction's
            ///         operands use; none where they use them all.
            std::optional<ZydisRegister> GetUnusedRegister() const
            {
                for (const ZydisRegister candidate : { ZYDIS_REGISTER_EBP, ZYDIS_REGISTER_ESI, ZYDIS_REGISTER_EDI, ZYDIS_REGISTER_EDX, ZYDIS_REGISTER_ECX, ZYDIS_REGISTER_EBX, ZYDIS_REGISTER_EAX })
                {
                    bool used = false;
                    for (std::uint8_t i = 0; i < currentInstruction->operand_count && !used; i++)
                    {
                        const ZydisDecodedOperand& operand = currentOperands[i];
                        if (operand.type == ZYDIS_OPERAND_TYPE_REGISTER)
                        {
                            used = Widened(operand.reg.value) == Widened(candidate);
                        }
                        else if (operand.type == ZYDIS_OPERAND_TYPE_MEMORY)
                        {
                            used = Widened(operand.mem.base) == Widened(candidate) || Widened(operand.mem.index) == Widened(candidate);
                        }
                    }
                    if (!used)
                    {
                        return candidate;
                    }
                }
                return std::nullopt;
            }

            /// Records the code emitted while it lives as a CodeSpan of one part, where the
            /// builder records spans.
            class SpanScope
            {
            public:
                /// Starts the span at the code emitted next.
                ///
                /// @param owner The builder whose code it records.
                /// @param codePart What the code is for.
                SpanScope(BlockBuilder& owner, CodePart codePart) noexcept :
                    builder(owner),
                    start(owner.assembler.offset()),
                    part(codePart)
                {
                }

                /// Ends the span at the code emitted last and records it, where code was emitted.
                ~SpanScope()
                {
                    const std::size_t end = builder.assembler.offset();
                    if (builder.spans && end > start)
                    {
                        builder.spans->push_back({ static_cast<std::uint32_t>(start - IndirectEntrySize), static_cast<std::uint32_t>(end - IndirectEntrySize), part });
                    }
                }

                SpanScope(const SpanScope&) = delete;
                SpanScope& operator=(const SpanScope&) = delete;

            private:
                BlockBuilder& builder; ///< The builder whose code it records.
                std::size_t start;     ///< The assembler's offset where it started.
                CodePart part;         ///< What the code is for.
            };

            /// Emits code as a span of one part.
            ///
            /// @tparam Emit A callable that emits the code and returns whether it could.
            /// @param part What the code is for.
            /// @param emit Emits it.
            /// @return What @p emit returns.
            template <typename Emit>
            bool Span(CodePart part, const Emit& emit)
            {
                const SpanScope scope(*this, part);
                return emit();
            }

            x86::Assembler& assembler;               ///< What the translation is emitted with.
            void* exitStub;                          ///< The stub that leaves for the dispatcher.
            bool based;                              ///< Whether the guest's memory is based.
            HostFeatures features;                   ///< The host's features.
            std::vector<CodeSpan>* spans;            ///< Gets the code's spans, where not null.
            std::vector<ReturnCheck>& returnChecks;  ///< Gets the calls' return checks.
            std::vector<guest::Address>& successors; ///< Gets where the block goes on to directly.
            std::vector<ColdPath> coldPaths;         ///< The uncommon paths Finish emits.

            /// Data a rule's code reads, placed after the block's code.
            struct Constant
            {
                Label At;                     ///< Where it is placed.
                std::vector<std::byte> Bytes; ///< The data.
                std::uint32_t Alignment;      ///< Its alignment, at least 1.
            };

            /// The rules' data, which Finish emits.
            std::vector<Constant> constants;
            /// For a call, whether the flags may be read where it returns.
            bool currentFlagsLiveAfter = true;
            /// The instruction being translated.
            const ZydisDecodedInstruction* currentInstruction = nullptr;
            /// Its decoded operands.
            const ZydisDecodedOperand* currentOperands = nullptr;
            /// Its guest address.
            guest::Address currentAddress = 0;
            /// The guest address after it, where a call returns.
            guest::Address nextAddress = 0;
            /// Its index in the block.
            std::uint32_t currentIndex = 0;
            /// What Magnum planned for it, or null.
            const StackForwarding::Action* currentRewrite = nullptr;
            /// How its store marks the pages it writes.
            WritePlan currentWritePlan;
            /// Which instruction last stashed into each stash register, in this translation.
            std::array<std::uint32_t, StackForwarding::StashRegisters> stashedBy{};
            /// Whether each stash register was stashed into, in this translation.
            std::array<bool, StackForwarding::StashRegisters> stashed{};
            std::uint32_t stashedStores = 0;           ///< How many stores were stashed.
            std::uint32_t rebuiltLoads = 0;            ///< How many loads were rebuilt.
            std::vector<TranslationMark>& annotations; ///< Sparse record of successful rewrites.
            guest::Address firstMove = 0;              ///< First adjustment pending for a stack merge.
            guest::Address lastMove = 0;               ///< Last adjustment pending for a stack merge.
            /// Whether Magnum T2 merges moves of ESP, see SetStackMerging.
            bool mergeStackMoves = false;
            /// Whether the instruction being translated defers its moves of ESP.
            bool deferStack = false;
            /// How far ESP is from R9: the moves deferred, which FlushStack does.
            std::int32_t pendingStack = 0;
            /// How many moves of ESP were deferred since it last moved.
            std::uint32_t pendingStackMoves = 0;
            std::uint32_t mergedStackMoves = 0; ///< How many moves of ESP were merged.
        };

        /// What a rule translates with: the block's builder, at the instructions it took.
        class BuilderRuleEmitter final : public translate::RuleEmitter
        {
        public:
            /// Lets a rule translate with a builder.
            ///
            /// @param owner The block's builder.
            /// @param ruleContext What the rule sees of the block, at the instructions it took.
            BuilderRuleEmitter(BlockBuilder& owner, const translate::RuleContext& ruleContext) noexcept :
                builder(owner),
                context(ruleContext)
            {
            }

            /// @return The block's instructions.
            std::span<const translate::DecodedInstruction> GetBlock() const noexcept override
            {
                return context.GetBlock();
            }

            /// @return The index of the first instruction the rule took.
            std::uint32_t GetIndex() const noexcept override
            {
                return context.GetIndex();
            }

            /// @return Whether the guest's memory is based.
            bool IsBased() const noexcept override
            {
                return context.IsBased();
            }

            /// @param count How many instructions on from the rule's first.
            /// @return Whether the code after them may read the flags as they are left.
            bool AreFlagsLiveAfter(std::uint32_t count) const override
            {
                return context.AreFlagsLiveAfter(count);
            }

            /// @return What the rule emits its translation with.
            x86::Assembler& GetAssembler() noexcept override
            {
                return builder.GetAssembler();
            }

            /// The host register a guest general register is in, in the size given.
            ///
            /// @param reg A guest general register of 8, 16 or 32 bits.
            /// @return The host's register; ESP's is R9's low half. Empty for other registers.
            x86::Gp GetHostRegister(ZydisRegister reg) const override
            {
                const ZydisRegisterClass kind = ZydisRegisterGetClass(reg);
                const bool stack = Widened(reg) == ZYDIS_REGISTER_RSP;
                switch (kind)
                {
                case ZYDIS_REGCLASS_GPR32:
                    return GetHostGPR32(reg);
                case ZYDIS_REGCLASS_GPR16:
                    return stack ? x86::r9w : x86::gpw(static_cast<std::uint32_t>(reg - ZYDIS_REGISTER_AX));
                case ZYDIS_REGCLASS_GPR8:
                    if (IsHighByte(reg))
                    {
                        return x86::gpb_hi(static_cast<std::uint32_t>(reg - ZYDIS_REGISTER_AH));
                    }
                    if (reg >= ZYDIS_REGISTER_AL && reg <= ZYDIS_REGISTER_BL)
                    {
                        return x86::gpb_lo(static_cast<std::uint32_t>(reg - ZYDIS_REGISTER_AL));
                    }
                    return {};
                default:
                    return {};
                }
            }

            /// A memory operand as the host reaches it: see BlockBuilder::GetMemory.
            ///
            /// @param operand A memory operand of one of the instructions.
            /// @return The host's memory operand, or none.
            std::optional<x86::Mem> GetMemory(const ZydisDecodedOperand& operand) override
            {
                return builder.GetMemory(operand);
            }

            /// Marks the pages a store wrote: see BlockBuilder::MarkWritten.
            ///
            /// @param memory The memory operand stored through.
            /// @return Whether it could.
            bool MarkWritten(const ZydisDecodedOperand& memory) override
            {
                return builder.MarkWritten(memory);
            }

            /// Adds data for the rule's code: see BlockBuilder::AddConstant.
            ///
            /// @param bytes The data.
            /// @param alignment Its alignment.
            /// @return A memory operand that reads it.
            x86::Mem AddConstant(std::span<const std::byte> bytes, std::uint32_t alignment) override
            {
                return builder.AddConstant(bytes, alignment);
            }

            /// Ends the block with a linkable exit.
            ///
            /// @param address The guest address to go on at.
            void JumpTo(guest::Address address) override
            {
                builder.LinkableExit(address);
                ended = true;
            }

            /// Ends the block with a return from the guest's function, as RET does.
            ///
            /// @param release How many bytes of arguments to release.
            void ReturnFromFunction(std::uint16_t release) override
            {
                builder.ReturnFrom(release);
                ended = true;
            }

            /// @return Whether the rule ended the block.
            bool HasEnded() const noexcept
            {
                return ended;
            }

        private:
            BlockBuilder& builder;                 ///< The block's builder.
            const translate::RuleContext& context; ///< What the rule sees of the block.
            bool ended = false;                    ///< Whether the rule ended the block.
        };

        std::optional<Outcome> BlockBuilder::ApplyRule(const translate::Rule& rule, const translate::RuleContext& context, std::span<const translate::DecodedInstruction> block, std::uint32_t index, std::uint32_t count)
        {
            const translate::DecodedInstruction& last = block[index + count - 1];
            BuilderRuleEmitter emitter(*this, context);
            {
                const SpanScope scope(*this, CodePart::Rule);
                if (!rule.Translate(emitter, count))
                {
                    return std::nullopt;
                }
            }
            if (emitter.HasEnded())
            {
                return Outcome::EndBlock;
            }
            // The last instruction ended the block, but the rule did not.
            if (EndsBlock(last.Instruction))
            {
                Stop(guest::StopReason::UnsupportedInstruction, last.Address);
                return Outcome::EndBlock;
            }
            return Outcome::Continue;
        }

        /// Emits the code before the block's own, IndirectEntrySize bytes long: the indirect
        /// entry, which falls through to the block's code where R14D is the entry's guest
        /// address, after the code that leaves through the context's IndirectMiss where it is
        /// not.
        ///
        /// Where the flags the block is entered with matter, the check leaves them as they
        /// are, at the cost of a taken branch and of borrowing RCX meanwhile, in R13; elsewhere
        /// it compares. Bytes not run are INT3.
        ///
        /// @param assembler What the code is emitted with, at the start of the block.
        /// @param entry The block's guest address.
        /// @param keepFlags Whether the check must leave the flags as they are.
        /// @return The indirect entry's offset from the start, or none where the code does not
        ///         fit, which no encoding should make.
        std::optional<std::size_t> EmitIndirectEntry(x86::Assembler& assembler, guest::Address entry, bool keepFlags)
        {
            const std::size_t start = assembler.offset();
            const x86::Mem missTarget = x86::qword_ptr(Context, static_cast<std::int32_t>(offsetof(execute::ThreadContext, IndirectMiss)));
            const auto padTo = [&](std::size_t offset)
            {
                if (assembler.offset() - start > offset)
                {
                    return false;
                }
                while (assembler.offset() - start < offset)
                {
                    assembler.embed_uint8(0xCC);
                }
                return true;
            };
            // The checks take the address as a 32-bit value, also where it would fit in eight
            // bits, as bound addresses at the top of the 4 GB do, so that they have one size.
            Label miss = assembler.new_label();
            assembler.bind(miss);
            std::size_t check = 0;
            if (keepFlags)
            {
                // MOV, LEA, JRCXZ and a short JMP, then the hit's MOV.
                constexpr std::size_t CheckSize = 3 + 7 + 2 + 2 + 3;
                assembler.mov(x86::rcx, x86::r13);
                assembler.jmp(missTarget);
                check = IndirectEntrySize - CheckSize;
                if (!padTo(check))
                {
                    return std::nullopt;
                }
                Label hit = assembler.new_label();
                assembler.mov(x86::r13, x86::rcx);
                // LEA ECX, [R14 + disp32]: ECX is zero where R14D is entry.
                static constexpr std::uint8_t Lea[] = { 0x41, 0x8D, 0x8E };
                assembler.embed(Lea, sizeof(Lea));
                assembler.embed_uint32(0u - entry);
                assembler.short_().jecxz(x86::rcx, hit);
                assembler.short_().jmp(miss);
                assembler.bind(hit);
                assembler.mov(x86::rcx, x86::r13);
            }
            else
            {
                // CMP and a short JNE.
                constexpr std::size_t CheckSize = 7 + 2;
                assembler.jmp(missTarget);
                check = IndirectEntrySize - CheckSize;
                if (!padTo(check))
                {
                    return std::nullopt;
                }
                // CMP R14D, imm32.
                static constexpr std::uint8_t Cmp[] = { 0x41, 0x81, 0xFE };
                assembler.embed(Cmp, sizeof(Cmp));
                assembler.embed_uint32(entry);
                assembler.short_().jne(miss);
            }
            if (assembler.offset() - start != IndirectEntrySize)
            {
                return std::nullopt;
            }
            return check;
        }

        /// Emits the hook prefix up to the guest instruction's own translation.
        ///
        /// @param assembler Destination for the prefix.
        /// @param hookStub Target of the call into the hook dispatcher.
        /// @param address Guest instruction.
        /// @param next Fallthrough instruction.
        /// @param debugInstruction Guest instruction when the instruction debugger is active.
        void EmitHook(x86::Assembler& assembler, void* hookStub, guest::Address address, guest::Address next, const DecodedInstruction* debugInstruction)
        {
            // To the hook stub, with where the hooks are and where to come back; stores and
            // LEA leave the flags alone.
            Label resume = assembler.new_label();
            const bool probe = debugInstruction && !debugInstruction->Hooked;
            Label skip;
            if (probe)
            {
                // JRCXZ tests a byte without touching guest flags. R14 is scratch here.
                skip = assembler.new_label();
                assembler.mov(x86::r14, x86::rcx);
                assembler.mov(x86::rcx, x86::qword_ptr(Context, static_cast<std::int32_t>(offsetof(execute::ThreadContext, DebugProbes))));
                assembler.movzx(x86::ecx, x86::byte_ptr(x86::rcx, static_cast<std::int32_t>(execute::ProbeIndex(address))));
                assembler.short_().jecxz(x86::rcx, skip);
                assembler.mov(x86::rcx, x86::r14);
            }
            if (debugInstruction)
            {
                const auto category = debugInstruction->Instruction.meta.category;
                auto flow = execute::DebugFlow::Other;
                if (category == ZYDIS_CATEGORY_CALL)
                {
                    flow = execute::DebugFlow::Call;
                }
                else if (category == ZYDIS_CATEGORY_RET)
                {
                    flow = execute::DebugFlow::Return;
                }
                assembler.mov(x86::byte_ptr(Context, static_cast<std::int32_t>(offsetof(execute::ThreadContext, Flow))), static_cast<std::uint8_t>(flow));
            }
            assembler.mov(x86::dword_ptr(Context, static_cast<std::int32_t>(offsetof(execute::ThreadContext, EIP))), address);
            assembler.mov(x86::dword_ptr(Context, static_cast<std::int32_t>(offsetof(execute::ThreadContext, HookNext))), next);
            assembler.lea(x86::r14, x86::ptr(resume));
            assembler.mov(x86::qword_ptr(Context, static_cast<std::int32_t>(offsetof(execute::ThreadContext, HookResume))), x86::r14);
            assembler.jmp(imm(hookStub));
            if (probe)
            {
                assembler.bind(skip);
                assembler.mov(x86::rcx, x86::r14);
            }
            assembler.bind(resume);
        }

        /// The block's instructions, decoded, reused by each thread's translations.
        thread_local std::vector<translate::DecodedInstruction> Decoded;
    }

    Result<std::optional<Assembled>> Translator::AssembleCall(guest::Address entry, const Options& options) const
    {
        Assembled assembled{ .Translation = { .Entry = entry, .HostStart = 0, .HostSize = 0, .IndirectStart = 0, .Instructions = { { 0u, entry } }, .Spans = {}, .ReturnChecks = {}, .PatchPoints = {}, .Successors = {}, .SuccessorsQueued = false, .Bypass = false }, .Code = std::make_unique<CodeHolder>(), .IndirectCheck = 0, .BoundCall = true, .From = options, .T1 = {}, .StashedStores = 0, .RebuiltLoads = 0, .MergedStackMoves = 0, .Decoded = {}, .BeforeT1 = {} };
        CodeHolder& code = *assembled.Code;
        code.init(runtime.environment());
        EncodingErrors errors;
        errors.Current = entry;
        code.set_error_handler(&errors);
        {
            x86::Assembler assembler(&code);
            assembled.Translation.Changes.push_back({ TranslationStage::Binding, entry, entry, {} });
            // What is bound does not read the guest's flags, and the call stub keeps them.
            const std::optional<std::size_t> check = EmitIndirectEntry(assembler, entry, false);
            if (!check)
            {
                return Fail(ErrorCode::Unsupported, std::format("the indirect entry of the call at {:#x} does not fit", entry));
            }
            assembled.IndirectCheck = *check;
            assembler.mov(x86::dword_ptr(Context, static_cast<std::int32_t>(offsetof(execute::ThreadContext, EIP))), entry);
            // To the call stub that keeps what the host functions there need; all of it where
            // they were unbound meanwhile, as the dispatcher then finds.
            const execute::BindingChain* chain = bindings.Find(entry);
            const guest::BindingTraits traits = chain ? chain->GetTraits() : guest::BindingTraits{};
            assembler.jmp(imm(callStubs[execute::StubTable::GetCallIndex(traits)]));
            assembled.Translation.InstructionBytes = static_cast<std::uint32_t>(assembler.offset() - IndirectEntrySize);
        }
        code.reset_error_handler();
        if (errors.Failed)
        {
            return Fail(ErrorCode::Unsupported, std::format("cannot encode the call at {:#x}: {}", entry, errors.Message));
        }
        return assembled;
    }

    Result<std::optional<Block>> Translator::Translate(guest::Address entry, const Options& options) const
    {
        Result<std::optional<Assembled>> assembled = Assemble(entry, options);
        if (!assembled)
        {
            return std::unexpected(std::move(assembled.error()));
        }
        if (!*assembled)
        {
            return std::nullopt;
        }
        return Place(std::move(**assembled));
    }

    Result<std::optional<Assembled>> Translator::Assemble(guest::Address entry, const Options& options) const
    {
        if (!options.Bypass && bindings.Contains(entry))
        {
            return AssembleCall(entry, options);
        }
        if (image.GetReadableBytes(entry) == 0)
        {
            return std::nullopt;
        }
        BeginWalks(options.Generation);
        std::vector<translate::DecodedInstruction>& decoded = Decoded;
        const BlockEnd end = Decode(entry, decoded);
        // The rules take their instructions before anything is planned, so that the plans
        // leave those to them.
        const translate::RuleTable::Reading reading(ruleTable);
        std::vector<Ruling> rulings;
        if (!options.Debug && !reading.GetRules().empty())
        {
            rulings = ApplyRules(decoded, reading.GetRules());
        }
        // Magnum T1: the block's i386 rewritten into better i386. The rules' instructions are
        // frozen, but those before them may change in number, so the rulings are found
        // again by address.
        magnum::T1Result t1;
        std::vector<DecodedInstruction> beforeT1;
        if (options.T1 && !magnum::GetT1Passes().empty())
        {
            if (activeDump.load(std::memory_order_relaxed))
            {
                beforeT1 = decoded;
            }
            std::vector<guest::Address> ruledAt;
            ruledAt.reserve(rulings.size());
            for (const Ruling& ruling : rulings)
            {
                ruledAt.push_back(decoded[ruling.Index].Address);
            }
            t1 = magnum::RunT1(decoded, magnum::GetT1Passes());
            std::uint32_t from = 0;
            for (std::size_t i = 0; i < rulings.size(); i++)
            {
                while (decoded[from].Address != ruledAt[i])
                {
                    from++;
                }
                rulings[i].Index = from;
            }
            if (t1.Changes == 0)
            {
                beforeT1.clear();
            }
        }
        return Lower(entry, options, decoded, end, rulings, std::move(t1), std::move(beforeT1));
    }

    Result<std::optional<Assembled>> Translator::Lower(guest::Address entry, const Options& options, const std::vector<DecodedInstruction>& decoded, BlockEnd end, std::span<const Ruling> rulings, magnum::T1Result t1, std::vector<DecodedInstruction> beforeT1) const
    {
        // Magnum T2: how the host lowers the block's i386 better.
        std::vector<StackForwarding::Action> plan;
        if (options.T2)
        {
            plan = StackForwarding::Plan(decoded);
        }
        const std::vector<WritePlan> marks = WritePlan::Plan(decoded);

        Assembled assembled{ .Translation = { .Entry = entry, .HostStart = 0, .HostSize = 0, .IndirectStart = 0, .Instructions = {}, .Spans = {}, .ReturnChecks = {}, .PatchPoints = {}, .Successors = {}, .SuccessorsQueued = false, .Bypass = options.Bypass }, .Code = std::make_unique<CodeHolder>(), .IndirectCheck = 0, .BoundCall = false, .From = options, .T1 = {}, .StashedStores = 0, .RebuiltLoads = 0, .MergedStackMoves = 0, .Decoded = {}, .BeforeT1 = {} };
        CodeHolder& code = *assembled.Code;
        code.init(runtime.environment());
        EncodingErrors errors;
        errors.Current = entry;
        code.set_error_handler(&errors);
        x86::Assembler assembler(&code);
        Block& block = assembled.Translation;
        block.T1 = options.T1;
        block.T2 = options.T2;
        block.Debug = options.Debug;
        BlockBuilder builder(assembler, exitStub, based, features, recordSpans.load(std::memory_order_relaxed) ? &block.Spans : nullptr, block.ReturnChecks, block.Successors, block.Changes);
        builder.SetStackMerging(options.T2);
        const std::optional<std::size_t> check = EmitIndirectEntry(assembler, entry, options.Debug || AreFlagsLiveAtEntry(decoded));
        if (!check)
        {
            return Fail(ErrorCode::Unsupported, std::format("the indirect entry of {:#x} does not fit", entry));
        }

        // A five-byte no-op, which a hook's jump replaces whole.
        static constexpr std::uint8_t PatchPointBytes[PatchPointSize] = { 0x0F, 0x1F, 0x44, 0x00, 0x00 };
        const auto begin = [&](guest::Address address, bool watched, std::optional<guest::Address> hookedNext, const translate::DecodedInstruction* debugInstruction = nullptr)
        {
            errors.Current = address;
            const auto offset = static_cast<std::uint32_t>(assembler.offset() - IndirectEntrySize);
            block.Instructions.emplace_back(offset, address);
            if (hookedNext)
            {
                EmitHook(assembler, hookStub, address, *hookedNext, debugInstruction);
            }
            if (watched)
            {
                block.PatchPoints.emplace_back(static_cast<std::uint32_t>(assembler.offset() - IndirectEntrySize), address);
                assembler.embed(PatchPointBytes, sizeof(PatchPointBytes));
            }
        };
        bool ended = false;
        auto ruling = rulings.begin();
        for (std::uint32_t index = 0; index < decoded.size() && !ended; index++)
        {
            const translate::DecodedInstruction& instruction = decoded[index];
            const std::optional<guest::Address> hookedNext = (options.Debug || instruction.Hooked) ? std::optional<guest::Address>(instruction.Address + instruction.Instruction.length) : std::nullopt;
            if (instruction.Rewritten)
            {
                block.Changes.push_back({ TranslationStage::T1, instruction.Address, instruction.Address, nullptr });
            }
            const bool ruled = ruling != rulings.end() && ruling->Index == index;
            if (hookedNext || instruction.Watched || ruled)
            {
                // Hooks and watches see ESP, and rules address it, in R9.
                builder.FlushStack();
            }
            if (!ruled)
            {
                builder.PrepareStack(instruction);
            }
            begin(instruction.Address, instruction.Watched, hookedNext, options.Debug ? &instruction : nullptr);
            if (instruction.Hooked)
            {
                const auto prefix = assembler.offset() - IndirectEntrySize - block.Instructions.back().first;
                const auto hookSize = prefix - (instruction.Watched ? sizeof(PatchPointBytes) : 0);
                auto& mark = block.Changes.emplace_back(TranslationStage::Hook, instruction.Address, instruction.Address);
                mark.HostBytes = static_cast<std::uint8_t>(hookSize);
            }
            if (instruction.Watched)
            {
                auto& mark = block.Changes.emplace_back(TranslationStage::Watch, instruction.Address, instruction.Address);
                mark.HostBytes = sizeof(PatchPointBytes);
            }
            if (ruled)
            {
                // The rule's translation, or else its instructions as they are.
                const translate::BlockRuleContext context(decoded, index, based, *this);
                const std::uint32_t count = ruling->Count;
                const std::optional<Outcome> outcome = builder.ApplyRule(*ruling->Rule, context, decoded, index, count);
                const auto* applied = ruling->Name;
                ++ruling;
                if (outcome)
                {
                    block.Changes.push_back({ TranslationStage::Rule, instruction.Address, decoded[index + count - 1].Address, applied });
                    ended = *outcome == Outcome::EndBlock;
                    index += count - 1;
                    continue;
                }
                builder.PrepareStack(instruction);
            }
            const StackForwarding::Action* rewrite = plan.empty() ? nullptr : &plan[index];
            const bool flagsLiveAfter = options.Debug || (instruction.Instruction.meta.category == ZYDIS_CATEGORY_CALL && AreFlagsLiveAtEntry(std::span(decoded).subspan(index + 1)));
            ended = builder.Translate(instruction.Instruction, instruction.Operands.data(), instruction.Address, index, rewrite, marks[index], flagsLiveAfter) == Outcome::EndBlock;
        }
        if (!ended)
        {
            builder.FlushStack();
            if (end.Undecodable)
            {
                begin(end.Address, watches.Contains(end.Address), std::nullopt);
                builder.Stop(guest::StopReason::UndecodableInstruction, end.Address);
            }
            else
            {
                builder.LinkableExit(end.Address);
            }
        }
        block.InstructionBytes = builder.Finish();
        code.reset_error_handler();
        if (errors.Failed)
        {
            return Fail(ErrorCode::Unsupported, std::format("cannot encode the translation of {:#x}: {}", errors.At, errors.Message));
        }
        assembled.IndirectCheck = *check;
        assembled.T1 = std::move(t1);
        assembled.StashedStores = builder.GetStashedStores();
        assembled.RebuiltLoads = builder.GetRebuiltLoads();
        assembled.MergedStackMoves = builder.GetMergedStackMoves();
        if (activeDump.load(std::memory_order_relaxed))
        {
            assembled.Decoded = decoded;
            assembled.BeforeT1 = std::move(beforeT1);
        }
        return assembled;
    }

    void Translator::Inspect(const Block& block, std::vector<guest::TranslationChange>& changes, guest::TranslationView* baseline) const
    {
        static_assert(MaxBlockInstructions * ZYDIS_MAX_INSTRUCTION_LENGTH <= UINT16_MAX);
        changes.reserve(block.Changes.size());
        bool rewritten = false;
        for (const auto& mark : block.Changes)
        {
            rewritten |= mark.Stage == TranslationStage::T1;
            changes.push_back({ mark.Stage, mark.First, mark.Last(), mark.Name ? *mark.Name : std::string{}, mark.HostBytes });
        }
        if (!rewritten && !baseline)
        {
            return;
        }

        // A private decode also works while the caller is inside a translation callback.
        std::vector<DecodedInstruction> source;
        const auto end = Decode(block.Entry, source);
        if (source.empty())
        {
            return;
        }
        for (auto& instruction : source)
        {
            instruction.Hooked = false;
            instruction.Watched = false;
        }
        if (rewritten)
        {
            auto optimized = source;
            magnum::RunT1(optimized, magnum::GetT1Passes());
            // Only accept changes present in the original emission. Never ask a mod to
            // match or emit again, even when it is still installed.
            for (auto& change : changes)
            {
                if (change.Stage != TranslationStage::T1)
                {
                    continue;
                }
                const auto replacement = std::ranges::find(optimized, change.First, &DecodedInstruction::Address);
                const auto input = std::ranges::find(source, change.First, &DecodedInstruction::Address);
                if (replacement == optimized.end() || !replacement->Rewritten || input == source.end())
                {
                    return;
                }
                change.Detail = ReplacementText(*replacement);
                *input = *replacement;
            }
        }
        if (!baseline)
        {
            return;
        }
        if (block.Debug)
        {
            // Only a comparison needs the exact extent of each probe. Measure with
            // the same emitter, including short and long displacements into the table.
            CodeHolder probes;
            probes.init(runtime.environment());
            x86::Assembler assembler(&probes);
            for (const auto& instruction : source)
            {
                const auto at = instruction.Address;
                if (std::ranges::any_of(block.Changes, [at](const auto& mark)
                {
                    return mark.First == at && mark.Stage == TranslationStage::Hook;
                }))
                {
                    continue;
                }
                const auto start = assembler.offset();
                EmitHook(assembler, hookStub, at, at + instruction.Instruction.length, &instruction);
                const auto watch = std::ranges::find(changes, at, &guest::TranslationChange::First);
                changes.insert(watch, { TranslationStage::Probe, at, at, {}, static_cast<std::uint8_t>(assembler.offset() - start) });
            }
        }
        BeginWalks(std::nullopt);
        auto plain = Lower(block.Entry, {}, source, end, {}, {}, {});
        if (!plain || !*plain)
        {
            return;
        }
        // Resolve the private buffer as if it occupied the selected block's address.
        // This only adjusts displacements. No JIT allocation, linking or publication.
        auto& code = *(**plain).Code;
        if (code.flatten() != asmjit::Error::kOk || code.resolve_cross_section_fixups() != asmjit::Error::kOk ||
            code.relocate_to_base(block.HostStart - IndirectEntrySize) != asmjit::Error::kOk)
        {
            return;
        }
        const auto* section = code.text_section();
        const auto bytes = (**plain).Translation.InstructionBytes;
        if (section->buffer_size() < IndirectEntrySize + bytes)
        {
            return;
        }
        baseline->Host = block.HostStart;
        baseline->Code.assign(section->data() + IndirectEntrySize, section->data() + IndirectEntrySize + bytes);
        baseline->Instructions = std::move((**plain).Translation.Instructions);
        baseline->T1 = block.T1;
    }

    Result<Block> Translator::Place(Assembled assembled) const
    {
        Block& block = assembled.Translation;
        const guest::Address entry = block.Entry;
        const Options& options = assembled.From;
        CodeHolder& code = *assembled.Code;
        void* host = nullptr;
        if (asmjit::Error error = runtime._add(&host, &code); error != asmjit::Error::kOk)
        {
            return Fail(ErrorCode::OutOfMemory, std::format("cannot place the translation of {:#x}: AsmJit error {}", entry, std::uint32_t(error)));
        }
        block.HostStart = reinterpret_cast<std::uintptr_t>(host) + IndirectEntrySize;
        block.IndirectStart = reinterpret_cast<std::uintptr_t>(host) + assembled.IndirectCheck;
        block.HostSize = code.code_size() - IndirectEntrySize;
        const char* stage = options.Ahead ? "Translate ahead" : "Translate";
        if (assembled.BoundCall)
        {
            log.Print(LogCategory::Translation, "{} 0x{:08X} → {:#x}, the call of a bound function", stage, entry, block.HostStart);
            return std::move(block);
        }
        const magnum::T1Result& t1 = assembled.T1;
        const std::uint64_t stashed = assembled.StashedStores;
        const std::uint64_t rebuilt = assembled.RebuiltLoads;
        const std::uint64_t merged = assembled.MergedStackMoves;
        log.Print(LogCategory::Translation, "{} 0x{:08X} → {:#x}, {} instructions, {} bytes", stage, entry, block.HostStart, block.Instructions.size(), block.HostSize);
        if (t1.Changes != 0 && log.IsEnabled(LogCategory::Optimization))
        {
            std::string passes;
            for (const auto& [name, changes] : t1.ByPass)
            {
                passes += std::format("{}{} {}", passes.empty() ? "" : ", ", name, changes);
            }
            log.Print(LogCategory::Optimization, "Magnum T1 0x{:08X}: {} instructions changed in {} rounds ({})", entry, t1.Changes, t1.Rounds, passes);
        }
        if (stashed != 0 || rebuilt != 0 || merged != 0)
        {
            log.Print(LogCategory::Optimization, "Magnum T2 0x{:08X}: stores stashed {}, loads rebuilt {}, stack moves merged {}", entry, stashed, rebuilt, merged);
        }
        magnum::CountRewrites(t1.Changes, stashed, rebuilt, merged);
        if (!assembled.Decoded.empty())
        {
            DumpBlock(block, assembled.Decoded, assembled.BeforeT1, reinterpret_cast<std::uintptr_t>(host), code.code_size());
        }
        return std::move(block);
    }

}

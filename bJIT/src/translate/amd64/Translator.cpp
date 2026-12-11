#include "translate/Translator.hpp"

#include "bil/Flags.hpp"
#include "bil/Printer.hpp"
#include "execute/BindingTable.hpp"
#include "execute/ThreadContext.hpp"
#include "lift/i386/GuestLayout.hpp"
#include "lower/Expansion.hpp"
#include "lower/Lowering.hpp"
#include "lower/Printer.hpp"
#include "lower/Sinking.hpp"
#include "lower/amd64/Encoder.hpp"
#include "lower/amd64/Form.hpp"
#include "lower/amd64/Host.hpp"
#include "magnum/Counters.hpp"
#include "magnum/StackForwarding.hpp"
#include "support/Log.hpp"
#include "support/Throughput.hpp"
#include "translate/BlockLinker.hpp"
#include "translate/EncodingErrors.hpp"
#include "translate/InstructionHookTable.hpp"
#include "translate/MarkPlan.hpp"
#include "translate/RuleContext.hpp"
#include "translate/RuleTable.hpp"
#include "translate/TranslationDump.hpp"
#include "translate/WatchTable.hpp"
#include "translate/amd64/EmittedInstruction.hpp"
#include "translate/amd64/WriteMarks.hpp"
#include "translate/amd64/X87Translation.hpp"
#include "xbe/ImageMapping.hpp"

#include <bjit/Execution.hpp>

#include <asmjit/x86.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <expected>
#include <format>
#include <numeric>
#include <optional>
#include <span>
#include <string>
#include <vector>

// The amd64 translation. Translated code keeps the guest's registers in the host's 32-bit
// registers, but for ESP, which is in R9. 32-bit operations zero-extend, and stack
// operations move 4 bytes. R15 holds the ThreadContext; R10 and R8 are what stores mark
// the pages they write with, see amd64/WriteMarks.hpp; XMM8 holds the guest's ST(0), see
// amd64/X87Translation.hpp; R11, R13, R14 and XMM9 to XMM11 are scratch, and XMM12 to XMM15
// hold Magnum's stashes within a block. RSP is the host's: a guest call is a host call too,
// and a return a host return, see ExecutionStubTable.
//
// With identity addressing, memory operands use 32-bit address size, and R12 is scratch
// too. With based addressing, R12 holds the guest's base, R9 is the guest's ESP plus the
// base, and memory operands add the base to the guest's 32-bit address: see rebase.
namespace bjit
{
    namespace
    {
        using namespace asmjit;

        constexpr x86::Gp s_Context = x86::r15;
        constexpr ZydisRegister s_Scratch = ZYDIS_REGISTER_R14D;
        constexpr ZydisRegister s_Address = ZYDIS_REGISTER_R13D;
        // With based addressing.
        constexpr ZydisRegister s_Base = ZYDIS_REGISTER_R12;
        // A displacement this short off a register is taken as a field of what the register
        // points to, never as an address the register offsets, so that adding them does not
        // wrap around 4 GB. Guest addresses are all above it.
        constexpr std::int64_t s_ShortDisplacement = 0x10000;

        // A lowered marker's plan of each of MarkPlan::Kind's.
        constexpr std::array<lower::Marker::Marking, 3> MarkingTable = { lower::Marker::Marking::Own, lower::Marker::Marking::Later, lower::Marker::Marking::Span };

        // The displacement of the guest memory the instruction stores to, which MarkPlan
        // gives a span's First as: its first written memory operand's.
        std::int32_t storedDisplacement(const DecodedInstruction& decoded)
        {
            for (std::uint8_t i = 0; i < decoded.Instruction.operand_count; i++)
            {
                const ZydisDecodedOperand& operand = decoded.Operands[i];
                if (operand.type == ZYDIS_OPERAND_TYPE_MEMORY && operand.mem.type == ZYDIS_MEMOP_TYPE_MEM && (operand.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE) != 0)
                {
                    return static_cast<std::int32_t>(operand.mem.disp.value);
                }
            }
            return 0;
        }

        constexpr ZyanU64 s_SegmentPrefixes = ZYDIS_ATTRIB_HAS_SEGMENT | ZYDIS_ATTRIB_HAS_SEGMENT_CS | ZYDIS_ATTRIB_HAS_SEGMENT_SS | ZYDIS_ATTRIB_HAS_SEGMENT_DS | ZYDIS_ATTRIB_HAS_SEGMENT_ES | ZYDIS_ATTRIB_HAS_SEGMENT_FS | ZYDIS_ATTRIB_HAS_SEGMENT_GS;

        x86::Mem contextField(std::size_t offset)
        {
            return x86::dword_ptr(s_Context, static_cast<std::int32_t>(offset));
        }

        bool isGPR32(ZydisRegister reg)
        {
            return reg >= ZYDIS_REGISTER_EAX && reg <= ZYDIS_REGISTER_EDI;
        }

        ZydisRegister widened(ZydisRegister reg)
        {
            return ZydisRegisterGetLargestEnclosing(ZYDIS_MACHINE_MODE_LONG_64, reg);
        }

        bool isGPR64(ZydisRegister reg)
        {
            return ZydisRegisterGetClass(reg) == ZYDIS_REGCLASS_GPR64;
        }

        bool isHighByte(ZydisRegister reg)
        {
            return reg == ZYDIS_REGISTER_AH || reg == ZYDIS_REGISTER_CH || reg == ZYDIS_REGISTER_DH || reg == ZYDIS_REGISTER_BH;
        }

        bool isExtended(ZydisRegister reg)
        {
            return reg >= ZYDIS_REGISTER_R8 && reg <= ZYDIS_REGISTER_R15;
        }

        // Whether the stack pointer is written in any of its sizes.
        bool writesStackPointer(const ZydisDecodedOperand& operand)
        {
            return operand.type == ZYDIS_OPERAND_TYPE_REGISTER && (operand.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE) != 0 && widened(operand.reg.value) == ZYDIS_REGISTER_RSP;
        }

        // The host register a guest register is in: its own, but ESP's, which is R9's low
        // half.
        x86::Gp hostGPR32(ZydisRegister reg)
        {
            return reg == ZYDIS_REGISTER_ESP ? x86::r9d : x86::gpd(static_cast<std::uint32_t>(reg - ZYDIS_REGISTER_EAX));
        }

        // Puts the guest's stack pointer where translated code keeps it, in R9: as a
        // register in its sizes, and as a memory operand's base, whose low half is ESP.
        void renameStackPointer(ZydisEncoderRequest& encoderRequest)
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

        ZydisEncoderOperand registerOperand(ZydisRegister reg)
        {
            ZydisEncoderOperand operand{};
            operand.type = ZYDIS_OPERAND_TYPE_REGISTER;
            operand.reg.value = reg;
            return operand;
        }

        ZydisEncoderOperand immediateOperand(std::int64_t value)
        {
            ZydisEncoderOperand operand{};
            operand.type = ZYDIS_OPERAND_TYPE_IMMEDIATE;
            operand.imm.s = value;
            return operand;
        }

        ZydisEncoderRequest request(ZydisMnemonic mnemonic, std::initializer_list<ZydisEncoderOperand> operands)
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

        using magnum::StackForwarding;

        enum class Outcome
        {
            Continue,
            EndBlock
        };

        // Emits the translation of one block.
        class BlockBuilder final : public amd64translation::InstructionSite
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
            // call, whether the flags a return comes back with may be read, and for an x87
            // instruction, whether those it leaves may be.
            Outcome translate(const ZydisDecodedInstruction& instruction, const ZydisDecodedOperand* operands, Address address, std::uint32_t index, const StackForwarding::Action* rewrite, const MarkPlan& marks, bool flagsLiveAfter)
            {
                m_Instruction = &instruction;
                m_Operands = operands;
                m_Address = address;
                m_Next = address + instruction.length;
                m_Index = index;
                m_Rewrite = rewrite;
                m_Marks = marks;
                m_FlagsLiveAfter = flagsLiveAfter;

                // Guests run at ring 0 and write back the CPU's caches before a device reads
                // what they wrote, but the host's memory is already what any reader sees.
                if (instruction.mnemonic == ZYDIS_MNEMONIC_WBINVD)
                {
                    return Outcome::Continue;
                }
                if (instruction.mnemonic == ZYDIS_MNEMONIC_RDTSC)
                {
                    return readTimeStampCounter();
                }
                if ((instruction.attributes & ZYDIS_ATTRIB_IS_PRIVILEGED) != 0 || instruction.meta.branch_type == ZYDIS_BRANCH_TYPE_FAR)
                {
                    return unsupported();
                }
                if (amd64translation::isX87(instruction))
                {
                    m_EnteredMMX = false;
                    return amd64translation::translateX87(*this) ? Outcome::Continue : unsupported();
                }
                if (amd64translation::isMMX(instruction, operands))
                {
                    return amd64translation::translateMMX(*this, m_EnteredMMX) ? Outcome::Continue : unsupported();
                }
                m_EnteredMMX = false;
                switch (instruction.meta.category)
                {
                case ZYDIS_CATEGORY_COND_BR:
                    return conditionalBranch();
                case ZYDIS_CATEGORY_UNCOND_BR:
                    return jump();
                case ZYDIS_CATEGORY_CALL:
                    return call();
                case ZYDIS_CATEGORY_RET:
                    return ret();
                case ZYDIS_CATEGORY_INTERRUPT:
                case ZYDIS_CATEGORY_SYSCALL:
                case ZYDIS_CATEGORY_SYSTEM:
                    return unsupported();
                default:
                    break;
                }
                switch (instruction.mnemonic)
                {
                case ZYDIS_MNEMONIC_PUSH:
                    return push();
                case ZYDIS_MNEMONIC_POP:
                    return pop();
                case ZYDIS_MNEMONIC_PUSHFD:
                    return pushFlags();
                case ZYDIS_MNEMONIC_POPFD:
                    return popFlags();
                case ZYDIS_MNEMONIC_PUSHAD:
                    return pushAll();
                case ZYDIS_MNEMONIC_POPAD:
                    return popAll();
                case ZYDIS_MNEMONIC_LEAVE:
                    return leave();
                case ZYDIS_MNEMONIC_ENTER:
                case ZYDIS_MNEMONIC_PUSHF:
                case ZYDIS_MNEMONIC_POPF:
                case ZYDIS_MNEMONIC_PUSHA:
                case ZYDIS_MNEMONIC_POPA:
                    return unsupported();
                default:
                    return rewritten();
                }
            }

            std::uint32_t stashedStores() const noexcept
            {
                return m_StashedStores;
            }

            // Where finish placed the rules' data, after all the code.
            std::size_t dataStart() const noexcept
            {
                return m_DataStart;
            }

            std::uint32_t rebuiltLoads() const noexcept
            {
                return m_RebuiltLoads;
            }

            // Host code ran, which may have used the guest's x87: an MMX instruction makes TOP
            // 0 again.
            void hostRan() noexcept
            {
                m_EnteredMMX = false;
            }

            // For translation rules, see TranslationEmitter, and the x87 and MMX translations,
            // see amd64translation::InstructionSite.

            x86::Assembler& assembler() noexcept override
            {
                return m_Assembler;
            }

            const ZydisDecodedInstruction& instruction() const noexcept override
            {
                return *m_Instruction;
            }

            const ZydisDecodedOperand& operand(std::uint32_t index) const noexcept override
            {
                return m_Operands[index];
            }

            x86::Gp guestRegister(ZydisRegister reg) const override
            {
                return hostGPR32(reg);
            }

            bool flagsLiveAfter() const noexcept override
            {
                return m_FlagsLiveAfter;
            }

            const HostFeatures& features() const noexcept override
            {
                return m_Features;
            }

            bool stored(const ZydisDecodedOperand& operand) override
            {
                if (operand.mem.base == ZYDIS_REGISTER_ESP)
                {
                    return true;
                }
                switch (m_Marks.Mark)
                {
                case MarkPlan::Kind::Own:
                    return markWritten(operand);
                case MarkPlan::Kind::Later:
                    return true;
                case MarkPlan::Kind::Span:
                    break;
                }
                const Writes written = writes();
                return written.Operand >= 0 && span(CodePart::WriteMarks, [&]
                {
                    return markSpan(written);
                });
            }

            // The rule's popX87.
            void popX87(std::uint32_t count)
            {
                amd64translation::popX87(m_Assembler, count);
            }

            bool based() const noexcept
            {
                return m_Based;
            }

            // The rule's amd64 translation of count instructions of block from index, which
            // ends the block where the rule did, or where the last instruction does and the
            // rule did not; none, having emitted nothing, where the rule has none.
            std::optional<Outcome> ruled(const TranslationRule& rule, const TranslationContext& context, std::span<const DecodedInstruction> block, std::uint32_t index, std::uint32_t count);

            std::optional<x86::Mem> memoryOf(const ZydisDecodedOperand& operand) override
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
                if ((base != ZYDIS_REGISTER_NONE && !isGPR32(base)) || (index != ZYDIS_REGISTER_NONE && !isGPR32(index)))
                {
                    return std::nullopt;
                }
                const auto displacement = static_cast<std::int32_t>(operand.mem.disp.value);
                const auto shift = static_cast<std::uint32_t>(std::countr_zero(static_cast<std::uint32_t>(std::max<std::uint8_t>(operand.mem.scale, 1))));
                x86::Mem memory;
                if (m_Based)
                {
                    const bool shortDisplacement = displacement > -s_ShortDisplacement && displacement < s_ShortDisplacement;
                    if (index == ZYDIS_REGISTER_NONE && base == ZYDIS_REGISTER_ESP)
                    {
                        memory = x86::ptr(x86::r9, displacement);
                    }
                    else if (index == ZYDIS_REGISTER_NONE && base != ZYDIS_REGISTER_NONE && shortDisplacement)
                    {
                        memory = x86::ptr(x86::r12, hostGPR32(base).r64(), 0, displacement);
                    }
                    else if (index == ZYDIS_REGISTER_NONE && base == ZYDIS_REGISTER_NONE && displacement >= 0)
                    {
                        memory = x86::ptr(x86::r12, displacement);
                    }
                    else if (!addressInto(operand))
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
                    memory = x86::ptr(hostGPR32(base), hostGPR32(index), shift, displacement);
                }
                else if (base != ZYDIS_REGISTER_NONE)
                {
                    memory = x86::ptr(hostGPR32(base), displacement);
                }
                else if (!addressInto(operand))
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

            bool markWritten(const ZydisDecodedOperand& operand)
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
                return span(CodePart::WriteMarks, [&]
                {
                    if (!preparePage(encoderMemory(operand, operand.mem.disp.value), size))
                    {
                        return false;
                    }
                    markPages(size);
                    return true;
                });
            }

            x86::Mem constant(std::span<const std::byte> bytes, std::uint32_t alignment) override
            {
                const Label label = m_Assembler.new_label();
                m_Constants.push_back({ label, { bytes.begin(), bytes.end() }, std::max<std::uint32_t>(alignment, 1) });
                return x86::ptr(label);
            }

            // Returns as RET release does.
            void returnFrom(std::uint16_t release)
            {
                m_Assembler.mov(x86::r14d, stackSlot(0));
                moveStack(4 + release);
                m_Assembler.ret();
            }

            // Leaves the block for the dispatcher, which goes on at address.
            void exitTo(Address address)
            {
                m_Assembler.mov(contextField(offsetof(ThreadContext, EIP)), address);
                m_Assembler.jmp(imm(m_ExitStub));
            }

            // Goes on to the block at address: through the dispatcher until it links the jump
            // to that block. See BlockLinker.
            void linkableExit(Address address)
            {
                alignLinkable();
                Label jump = m_Assembler.new_label();
                m_Assembler.bind(jump);
                // JMP rel32 to the code right after it, until linked.
                m_Assembler.embed_uint8(0xE9);
                m_Assembler.embed_uint32(0);
                m_Assembler.mov(contextField(offsetof(ThreadContext, EIP)), address);
                m_Assembler.lea(x86::r14, x86::ptr(jump));
                m_Assembler.mov(x86::qword_ptr(s_Context, static_cast<std::int32_t>(offsetof(ThreadContext, ExitLink))), x86::r14);
                m_Assembler.jmp(imm(m_ExitStub));
            }

            void stop(StopReason reason, Address address)
            {
                m_Assembler.mov(contextField(offsetof(ThreadContext, Stop)), static_cast<std::uint32_t>(reason));
                exitTo(address);
            }

            // Emits the code the block runs only on its uncommon paths, after all the rest, so
            // that the common ones fall through.
            void finish()
            {
                for (const ColdPath& cold : m_Cold)
                {
                    m_Assembler.bind(cold.Entry);
                    switch (cold.Kind)
                    {
                    case ColdKind::UnlinkedCall:
                        // The return frame the call pushed is dropped with the others.
                        m_Assembler.mov(contextField(offsetof(ThreadContext, EIP)), cold.Target);
                        m_Assembler.lea(x86::r14, x86::ptr(cold.Site));
                        m_Assembler.mov(x86::qword_ptr(s_Context, static_cast<std::int32_t>(offsetof(ThreadContext, ExitLink))), x86::r14);
                        m_Assembler.jmp(imm(m_ExitStub));
                        break;
                    case ColdKind::ReturnMissKeepingFlags:
                        m_Assembler.mov(x86::rcx, x86::r13);
                        indirectExit();
                        break;
                    case ColdKind::ReturnMiss:
                        indirectExit();
                        break;
                    }
                }
                m_Cold.clear();
                // The rules' data, after all the code.
                m_DataStart = m_Assembler.offset();
                for (const Constant& constant : m_Constants)
                {
                    m_Assembler.align(AlignMode::kData, constant.Alignment);
                    m_Assembler.bind(constant.At);
                    m_Assembler.embed(constant.Bytes.data(), constant.Bytes.size());
                }
                m_Constants.clear();
            }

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

            Label cold(ColdKind kind, Address target = 0, Label site = {})
            {
                Label label = m_Assembler.new_label();
                m_Cold.push_back({ label, kind, target, site });
                return label;
            }

            // Pads so that the displacement of a linkable jump emitted next, after its opcode,
            // is aligned, so that one store replaces it.
            void alignLinkable()
            {
                while ((m_Assembler.offset() + 1) % 4 != 0)
                {
                    m_Assembler.embed_uint8(0x90);
                }
            }

            // The dispatcher keeps the counter at the Xbox CPU's rate, and goes on past it.
            Outcome readTimeStampCounter()
            {
                m_Assembler.mov(contextField(offsetof(ThreadContext, Service)), static_cast<std::uint32_t>(ServiceRequest::ReadTimeStampCounter));
                exitTo(m_Next);
                return Outcome::EndBlock;
            }

            Outcome unsupported()
            {
                stop(StopReason::UnsupportedInstruction, m_Address);
                return Outcome::EndBlock;
            }

        public:
            // Goes on to the guest address in R14D: to the indirect entry the table has for it,
            // which checks that it is the target's, or to the table's miss code, which leaves
            // for the dispatcher. See BlockLinker.
            void indirectExit()
            {
                const SpanScope scope(*this, CodePart::IndirectLookup);
                m_Assembler.mov(x86::r11, x86::qword_ptr(s_Context, static_cast<std::int32_t>(offsetof(ThreadContext, IndirectTable))));
                m_Assembler.movzx(x86::r13d, x86::r14w);
                static_assert(BlockLinker::IndirectIndexBits == 16);
                m_Assembler.jmp(x86::qword_ptr(x86::r11, x86::r13, 3));
            }

        private:
            bool emit(ZydisEncoderRequest& encoderRequest)
            {
                std::array<std::uint8_t, ZYDIS_MAX_INSTRUCTION_LENGTH> bytes;
                ZyanUSize length = bytes.size();
                renameStackPointer(encoderRequest);
                // 32-bit addressing, but for operands rebase made 64-bit.
                for (std::uint8_t i = 0; i < encoderRequest.operand_count; i++)
                {
                    const ZydisEncoderOperand& operand = encoderRequest.operands[i];
                    if (operand.type == ZYDIS_OPERAND_TYPE_MEMORY)
                    {
                        const bool wide = isGPR64(operand.mem.base) || isGPR64(operand.mem.index);
                        encoderRequest.address_size_hint = wide ? ZYDIS_ADDRESS_SIZE_HINT_64 : ZYDIS_ADDRESS_SIZE_HINT_32;
                    }
                }
                if (!ZYAN_SUCCESS(ZydisEncoderEncodeInstruction(&encoderRequest, bytes.data(), &length)))
                {
                    return false;
                }
                // Emitted code has no x87 or MMX instruction: the translation fails.
                if (amd64translation::isX87OrMMX(std::span<const std::uint8_t>(bytes.data(), length)))
                {
                    m_Assembler.report_error(asmjit::Error::kInvalidInstruction, "an x87 or MMX instruction: emitted code has none");
                    return false;
                }
                m_Assembler.embed(bytes.data(), length);
                return true;
            }

            // The original instruction as an encoder request for 64-bit mode, with its memory
            // operand made addressable there. Fails for segments other than the flat ones and FS.
            bool originalRequest(ZydisEncoderRequest& out)
            {
                if (!ZYAN_SUCCESS(ZydisEncoderDecodedInstructionToEncoderRequest(m_Instruction, m_Operands, m_Instruction->operand_count_visible, &out)))
                {
                    return false;
                }
                out.machine_mode = ZYDIS_MACHINE_MODE_LONG_64;
                out.prefixes &= ~s_SegmentPrefixes;

                for (std::uint8_t i = 0; i < m_Instruction->operand_count; i++)
                {
                    const ZydisDecodedOperand& operand = m_Operands[i];
                    if (operand.type != ZYDIS_OPERAND_TYPE_MEMORY || operand.mem.type != ZYDIS_MEMOP_TYPE_MEM)
                    {
                        continue;
                    }
                    if (operand.mem.segment == ZYDIS_REGISTER_GS || (operand.mem.segment == ZYDIS_REGISTER_FS && operand.visibility != ZYDIS_OPERAND_VISIBILITY_EXPLICIT))
                    {
                        return false;
                    }
                    if (operand.mem.segment == ZYDIS_REGISTER_FS && !relocateFS(out.operands[i]))
                    {
                        return false;
                    }
                }
                return true;
            }

            // The guest's FS is the thread's KPCR. The host's FS belongs to the host, so an
            // FS-relative operand becomes an absolute one: R13D = KPCR + offset.
            bool relocateFS(ZydisEncoderOperand& memory)
            {
                ZydisEncoderRequest lea = request(ZYDIS_MNEMONIC_LEA, { registerOperand(s_Address), memory });
                lea.operands[1].mem.size = 4;
                if (!emit(lea))
                {
                    return false;
                }
                // LEA keeps the guest's flags intact.
                m_Assembler.mov(x86::r14d, contextField(offsetof(ThreadContext, KPCR)));
                m_Assembler.lea(x86::r13d, x86::ptr(x86::r13d, x86::r14d));
                memory.mem.base = s_Address;
                memory.mem.index = ZYDIS_REGISTER_NONE;
                memory.mem.scale = 0;
                memory.mem.displacement = 0;
                return true;
            }

            // With based addressing, makes operand, if it is a memory access, one that reaches
            // the guest's memory: the guest's base plus its 32-bit address. The
            // address is computed into R13D where it may wrap around 4 GB, and LEA's operand,
            // which accesses nothing, keeps 32 bits. Emits what that needs, so it comes right
            // before the instruction, where the registers it uses have their values.
            // decoded is the instruction's operand it was made from.
            bool rebase(ZydisEncoderOperand& operand, const ZydisDecodedOperand& decoded)
            {
                if (!m_Based || operand.type != ZYDIS_OPERAND_TYPE_MEMORY || decoded.mem.type != ZYDIS_MEMOP_TYPE_MEM)
                {
                    return true;
                }
                auto& memory = operand.mem;
                const bool shortDisplacement = memory.displacement > -s_ShortDisplacement && memory.displacement < s_ShortDisplacement;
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
                        memory.index = widened(memory.base);
                        memory.scale = 1;
                        memory.base = s_Base;
                        return true;
                    }
                    if (memory.base == ZYDIS_REGISTER_NONE && memory.displacement >= 0 && memory.displacement <= INT32_MAX)
                    {
                        memory.base = s_Base;
                        return true;
                    }
                }
                ZydisEncoderRequest lea = request(ZYDIS_MNEMONIC_LEA, { registerOperand(s_Address), operand });
                lea.operands[1].mem.size = 4;
                if (!emit(lea))
                {
                    return false;
                }
                memory.base = s_Base;
                memory.index = widened(s_Address);
                memory.scale = 1;
                memory.displacement = 0;
                return true;
            }

            bool rebaseAll(ZydisEncoderRequest& out)
            {
                for (std::uint8_t i = 0; i < out.operand_count; i++)
                {
                    if (!rebase(out.operands[i], m_Operands[i]))
                    {
                        return false;
                    }
                }
                return true;
            }

            // The stack pointer as translated code addresses the guest's stack with it: ESP,
            // zero-extended, or with based addressing, ESP plus the base. Stack addresses
            // never wrap around 4 GB.
            static x86::Gp stackPointer()
            {
                return x86::r9;
            }

            x86::Mem stackSlot(std::int32_t displacement) const
            {
                return x86::dword_ptr(stackPointer(), displacement);
            }

            // Moves ESP; LEA keeps the guest's flags intact.
            void moveStack(std::int32_t delta)
            {
                m_Assembler.lea(m_Based ? x86::r9 : x86::r9d, x86::ptr(x86::r9, delta));
            }

            // Sets ESP to the guest address in value.
            void setStack(x86::Gp value)
            {
                if (m_Based)
                {
                    m_Assembler.lea(x86::r9, x86::ptr(x86::r12, value.r64()));
                }
                else
                {
                    m_Assembler.mov(x86::r9d, value);
                }
            }

            // Loads the instruction's first operand into the scratch register.
            bool loadFirstOperand(ZydisRegister destination)
            {
                const ZydisDecodedOperand& operand = m_Operands[0];
                if (operand.type == ZYDIS_OPERAND_TYPE_IMMEDIATE)
                {
                    ZydisEncoderRequest mov = request(ZYDIS_MNEMONIC_MOV, { registerOperand(destination), immediateOperand(static_cast<std::int32_t>(operand.imm.value.s)) });
                    return emit(mov);
                }
                if (operand.type == ZYDIS_OPERAND_TYPE_REGISTER)
                {
                    if (!isGPR32(operand.reg.value))
                    {
                        return false;
                    }
                    ZydisEncoderRequest mov = request(ZYDIS_MNEMONIC_MOV, { registerOperand(destination), registerOperand(operand.reg.value) });
                    return emit(mov);
                }
                ZydisEncoderRequest original;
                if (!originalRequest(original))
                {
                    return false;
                }
                ZydisEncoderRequest mov = request(ZYDIS_MNEMONIC_MOV, { registerOperand(destination), original.operands[0] });
                return rebase(mov.operands[1], operand) && emit(mov);
            }

            Outcome pushValue(x86::Gp value)
            {
                moveStack(-4);
                m_Assembler.mov(stackSlot(0), value);
                return Outcome::Continue;
            }

            Outcome push()
            {
                if (m_Instruction->operand_width != 32)
                {
                    return unsupported();
                }
                // A register other than ESP, or an immediate, is stored as it is; anything else
                // is evaluated before ESP changes.
                const ZydisDecodedOperand& operand = m_Operands[0];
                if (operand.type == ZYDIS_OPERAND_TYPE_REGISTER && isGPR32(operand.reg.value) && operand.reg.value != ZYDIS_REGISTER_ESP)
                {
                    return pushValue(hostGPR32(operand.reg.value));
                }
                if (operand.type == ZYDIS_OPERAND_TYPE_IMMEDIATE)
                {
                    moveStack(-4);
                    m_Assembler.mov(stackSlot(0), static_cast<std::int32_t>(operand.imm.value.s));
                    return Outcome::Continue;
                }
                if (!loadFirstOperand(s_Scratch))
                {
                    return unsupported();
                }
                return pushValue(x86::r14d);
            }

            Outcome pop()
            {
                if (m_Instruction->operand_width != 32)
                {
                    return unsupported();
                }
                const ZydisDecodedOperand& operand = m_Operands[0];
                if (operand.type == ZYDIS_OPERAND_TYPE_REGISTER)
                {
                    if (!isGPR32(operand.reg.value))
                    {
                        return unsupported();
                    }
                    if (operand.reg.value == ZYDIS_REGISTER_ESP)
                    {
                        m_Assembler.mov(x86::r14d, stackSlot(0));
                        setStack(x86::r14d);
                    }
                    else
                    {
                        m_Assembler.mov(hostGPR32(operand.reg.value), stackSlot(0));
                        moveStack(4);
                    }
                    return Outcome::Continue;
                }
                // A memory destination is addressed with the incremented ESP.
                ZydisEncoderRequest original;
                if (!originalRequest(original))
                {
                    return unsupported();
                }
                m_Assembler.mov(x86::r14d, stackSlot(0));
                moveStack(4);
                const bool marked = operand.mem.base != ZYDIS_REGISTER_ESP;
                if (marked && !preparePage(original.operands[0], 4))
                {
                    return unsupported();
                }
                ZydisEncoderRequest store = request(ZYDIS_MNEMONIC_MOV, { original.operands[0], registerOperand(s_Scratch) });
                if (!rebase(store.operands[0], operand) || !emit(store))
                {
                    return unsupported();
                }
                if (marked)
                {
                    markPages(4);
                }
                return Outcome::Continue;
            }

            Outcome pushFlags()
            {
                m_Assembler.pushfq();
                m_Assembler.pop(x86::r14);
                return pushValue(x86::r14d);
            }

            Outcome popFlags()
            {
                m_Assembler.mov(x86::r14d, stackSlot(0));
                moveStack(4);
                m_Assembler.push(x86::r14);
                m_Assembler.popfq();
                return Outcome::Continue;
            }

            // EAX, ECX, EDX, EBX, the original ESP, EBP, ESI, EDI, from the top down.
            Outcome pushAll()
            {
                moveStack(-32);
                for (std::uint32_t i = 0; i < 8; i++)
                {
                    const x86::Mem slot = stackSlot(std::int32_t(28 - i * 4));
                    if (i == 4)
                    {
                        m_Assembler.lea(x86::r14d, x86::ptr(stackPointer(), 32));
                        m_Assembler.mov(slot, x86::r14d);
                    }
                    else
                    {
                        m_Assembler.mov(slot, x86::gpd(i));
                    }
                }
                return Outcome::Continue;
            }

            Outcome popAll()
            {
                for (std::uint32_t i = 0; i < 8; i++)
                {
                    if (i != 4)
                    {
                        m_Assembler.mov(x86::gpd(i), stackSlot(std::int32_t(28 - i * 4)));
                    }
                }
                moveStack(32);
                return Outcome::Continue;
            }

            Outcome leave()
            {
                setStack(x86::ebp);
                m_Assembler.mov(x86::ebp, stackSlot(0));
                moveStack(4);
                return Outcome::Continue;
            }

            std::optional<Address> branchTarget() const
            {
                ZyanU64 target = 0;
                if (m_Operands[0].type != ZYDIS_OPERAND_TYPE_IMMEDIATE || !ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(m_Instruction, &m_Operands[0], m_Address, &target)))
                {
                    return std::nullopt;
                }
                return static_cast<Address>(target);
            }

            Outcome conditionalBranch()
            {
                const std::optional<Address> target = branchTarget();
                if (!target)
                {
                    return unsupported();
                }
                Label taken = m_Assembler.new_label();
                switch (m_Instruction->mnemonic)
                {
                case ZYDIS_MNEMONIC_JECXZ:
                    m_Assembler.jecxz(x86::ecx, taken);
                    break;
                case ZYDIS_MNEMONIC_LOOP:
                case ZYDIS_MNEMONIC_LOOPE:
                case ZYDIS_MNEMONIC_LOOPNE: {
                    if (m_Instruction->address_width != 32)
                    {
                        return unsupported();
                    }
                    // LOOP leaves the flags alone, so the count goes through LEA and JECXZ.
                    Label done = m_Assembler.new_label();
                    m_Assembler.lea(x86::ecx, x86::ptr(x86::ecx, -1));
                    m_Assembler.jecxz(x86::ecx, done);
                    if (m_Instruction->mnemonic == ZYDIS_MNEMONIC_LOOPE)
                    {
                        m_Assembler.jz(taken);
                    }
                    else if (m_Instruction->mnemonic == ZYDIS_MNEMONIC_LOOPNE)
                    {
                        m_Assembler.jnz(taken);
                    }
                    else
                    {
                        m_Assembler.jmp(taken);
                    }
                    m_Assembler.bind(done);
                    break;
                }
                default:
                    if (m_Instruction->mnemonic == ZYDIS_MNEMONIC_JCXZ)
                    {
                        return unsupported();
                    }
                    // Jcc encodes its condition in the low opcode bits, as AsmJit numbers them.
                    m_Assembler.j(static_cast<x86::CondCode>(m_Instruction->opcode & 0x0F), taken);
                    break;
                }
                linkableExit(m_Next);
                m_Assembler.bind(taken);
                linkableExit(*target);
                return Outcome::EndBlock;
            }

            Outcome jump()
            {
                if (const std::optional<Address> target = branchTarget())
                {
                    linkableExit(*target);
                    return Outcome::EndBlock;
                }
                if (!loadFirstOperand(s_Scratch))
                {
                    return unsupported();
                }
                indirectExit();
                return Outcome::EndBlock;
            }

            // A host call too, so that the guest's return is a host return, which the
            // processor predicts. The block goes on after it, where the return lands: see
            // returnCheck. A direct call is linkable, as a jump is, though its unlinked path
            // is cold; an indirect one calls what the table has for its target.
            Outcome call()
            {
                const std::optional<Address> target = branchTarget();
                // An indirect target is evaluated before the return address is pushed.
                if (!target && !loadFirstOperand(s_Scratch))
                {
                    return unsupported();
                }
                moveStack(-4);
                m_Assembler.mov(stackSlot(0), m_Next);
                callPushed(target);
                return Outcome::Continue;
            }

            // The rest of a call, once its return address is pushed: to target, or to the
            // guest address in R14D where there is none. Its return goes on at m_Next.
            void callPushed(std::optional<Address> target)
            {
                // A call to the next instruction, which pops its own address rather than
                // returning, only pushes it.
                if (target == m_Next)
                {
                    return;
                }
                if (target)
                {
                    alignLinkable();
                    Label site = m_Assembler.new_label();
                    m_Assembler.bind(site);
                    // CALL rel32, to the unlinked path until linked.
                    m_Assembler.call(cold(ColdKind::UnlinkedCall, *target, site));
                }
                else
                {
                    const SpanScope scope(*this, CodePart::IndirectLookup);
                    m_Assembler.mov(x86::r11, x86::qword_ptr(s_Context, static_cast<std::int32_t>(offsetof(ThreadContext, IndirectTable))));
                    m_Assembler.movzx(x86::r13d, x86::r14w);
                    static_assert(BlockLinker::IndirectIndexBits == 16);
                    m_Assembler.call(x86::qword_ptr(x86::r11, x86::r13, 3));
                }
                returnCheck();
            }

            // Where a call returns, with the guest address the return came back to in R14D:
            // on in the block where it is the one after the call, else to what the table has
            // for it. Where the flags may be read after the call, the check leaves them as
            // they are, borrowing RCX, at the cost of a taken branch.
            void returnCheck()
            {
                const SpanScope scope(*this, CodePart::ReturnCheck);
                // The checked value's offset in its instruction, after REX, opcode and ModRM.
                constexpr std::size_t ValueOffset = 3;
                const auto pad = [&]
                {
                    while ((m_Assembler.offset() + ValueOffset) % 4 != 0)
                    {
                        m_Assembler.embed_uint8(0x90);
                    }
                };
                const auto record = [&](std::uint32_t retired)
                {
                    m_ReturnChecks.push_back({ static_cast<std::uint32_t>(m_Assembler.offset() + ValueOffset - IndirectEntrySize), retired });
                };
                // No guest code lies at the address a retired check accepts.
                constexpr std::uint32_t Nowhere = 0xFFFFFFFF;
                if (m_FlagsLiveAfter)
                {
                    m_Assembler.mov(x86::r13, x86::rcx);
                    pad();
                    record(0u - Nowhere);
                    // LEA ECX, [R14 + disp32]: ECX is zero where R14D is m_Next.
                    static constexpr std::uint8_t Lea[] = { 0x41, 0x8D, 0x8E };
                    m_Assembler.embed(Lea, sizeof(Lea));
                    m_Assembler.embed_uint32(0u - m_Next);
                    Label hit = m_Assembler.new_label();
                    m_Assembler.short_().jecxz(x86::ecx, hit);
                    m_Assembler.jmp(cold(ColdKind::ReturnMissKeepingFlags));
                    m_Assembler.bind(hit);
                    m_Assembler.mov(x86::rcx, x86::r13);
                    return;
                }
                pad();
                record(Nowhere);
                // CMP R14D, imm32.
                static constexpr std::uint8_t Cmp[] = { 0x41, 0x81, 0xFE };
                m_Assembler.embed(Cmp, sizeof(Cmp));
                m_Assembler.embed_uint32(m_Next);
                m_Assembler.jne(cold(ColdKind::ReturnMiss));
            }

            // Returns as the host does, to the return check of the call that made the return
            // frame, or to the sentinel, with the return address in R14D.
            Outcome ret()
            {
                returnFrom(m_Instruction->operand_count_visible > 0 ? static_cast<std::uint16_t>(m_Operands[0].imm.value.u) : std::uint16_t{ 0 });
                return Outcome::EndBlock;
            }

            // A guest memory operand for the encoder, with displacement.
            static ZydisEncoderOperand encoderMemory(const ZydisDecodedOperand& operand, std::int64_t displacement)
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

            // R13D = the guest's 32-bit address of operand, wrapping as the guest's does.
            bool addressInto(const ZydisDecodedOperand& operand)
            {
                ZydisEncoderRequest lea = request(ZYDIS_MNEMONIC_LEA, { registerOperand(s_Address), encoderMemory(operand, operand.mem.disp.value) });
                return emit(lea);
            }

            // The instruction with what Magnum planned for it.
            Outcome rewritten()
            {
                if (m_Rewrite && m_Rewrite->Kind == StackForwarding::Rewrite::Rebuild && rebuildLoad())
                {
                    return Outcome::Continue;
                }
                const Outcome outcome = reencode();
                if (outcome == Outcome::Continue && m_Rewrite && m_Rewrite->Kind == StackForwarding::Rewrite::Stash)
                {
                    stashStore();
                }
                return outcome;
            }

            static x86::Vec stashRegister(std::int32_t stash)
            {
                return x86::xmm(static_cast<std::uint32_t>(StackForwarding::FirstStash + stash));
            }

            static x86::Vec guestXMM(ZydisRegister reg)
            {
                return x86::xmm(static_cast<std::uint32_t>(reg - ZYDIS_REGISTER_XMM0));
            }

            // Copies the value the store just wrote into its stash register. Moves between
            // registers leave the guest's flags alone.
            void stashStore()
            {
                const x86::Vec stash = stashRegister(m_Rewrite->Stash);
                const ZydisDecodedOperand& source = m_Operands[1];
                if (source.type == ZYDIS_OPERAND_TYPE_IMMEDIATE)
                {
                    m_Assembler.mov(x86::r14d, static_cast<std::uint32_t>(source.imm.value.u));
                    m_Assembler.movd(stash, x86::r14d);
                }
                else if (isGPR32(source.reg.value))
                {
                    m_Assembler.movd(stash, hostGPR32(source.reg.value));
                }
                else
                {
                    m_Assembler.movaps(stash, guestXMM(source.reg.value));
                }
                m_StashedBy[m_Rewrite->Stash] = m_Index;
                m_Stashed[m_Rewrite->Stash] = true;
                m_StashedStores++;
            }

            // Builds the 16-byte load from the stash registers and 4-byte loads of the other
            // lanes, which the host forwards from any store: lanes 0 and 1 are interleaved
            // into the destination, lanes 2 and 3 into XMM10, which then fills its high
            // half. Fails, before emitting anything, unless this translation stashed every
            // lane the plan takes from a stash register.
            bool rebuildLoad()
            {
                for (std::uint8_t lane = 0; lane < StackForwarding::LaneCount; lane++)
                {
                    const std::int8_t stash = m_Rewrite->Lanes[lane];
                    if (stash != StackForwarding::FromMemory && (!m_Stashed[stash] || m_StashedBy[stash] != m_Rewrite->StashedBy[lane]))
                    {
                        return false;
                    }
                }
                const x86::Vec destination = guestXMM(m_Operands[0].reg.value);
                const auto displacement = static_cast<std::int32_t>(m_Operands[1].mem.disp.value);
                // Lane's value: its stash register, or temporary loaded from memory.
                const auto lane = [&](std::uint8_t index, x86::Vec temporary)
                {
                    const std::int8_t stash = m_Rewrite->Lanes[index];
                    if (stash != StackForwarding::FromMemory)
                    {
                        return stashRegister(stash);
                    }
                    m_Assembler.movss(temporary, stackSlot(displacement + index * 4));
                    return temporary;
                };
                const auto first = [&](std::uint8_t index, x86::Vec target)
                {
                    const std::int8_t stash = m_Rewrite->Lanes[index];
                    if (stash != StackForwarding::FromMemory)
                    {
                        m_Assembler.movaps(target, stashRegister(stash));
                    }
                    else
                    {
                        m_Assembler.movss(target, stackSlot(displacement + index * 4));
                    }
                };
                first(0, destination);
                m_Assembler.unpcklps(destination, lane(1, x86::xmm9));
                first(2, x86::xmm10);
                m_Assembler.unpcklps(x86::xmm10, lane(3, x86::xmm11));
                m_Assembler.movlhps(destination, x86::xmm10);
                m_RebuiltLoads++;
                return true;
            }

            Outcome reencode()
            {
                ZydisEncoderRequest encoderRequest;
                if (!originalRequest(encoderRequest))
                {
                    return unsupported();
                }
                const Writes written = writes();
                const bool own = m_Marks.Mark == MarkPlan::Kind::Own || written.Operand < 0;
                if (own && !span(CodePart::WriteMarks, [&]
                {
                    return prepareMarks(written, encoderRequest);
                }))
                {
                    return unsupported();
                }
                Outcome outcome = Outcome::Continue;
                if (m_Based)
                {
                    outcome = reencodeBased(encoderRequest);
                }
                else
                {
                    std::optional<x86::Gp> borrowed;
                    if (!borrowAddress(encoderRequest, borrowed) || !emit(encoderRequest))
                    {
                        outcome = unsupported();
                    }
                    else if (borrowed)
                    {
                        m_Assembler.mov(*borrowed, x86::r14);
                    }
                }
                if (outcome == Outcome::Continue && own)
                {
                    const SpanScope scope(*this, CodePart::WriteMarks);
                    finishMarks(written);
                }
                else if (outcome == Outcome::Continue && m_Marks.Mark == MarkPlan::Kind::Span && !span(CodePart::WriteMarks, [&]
                {
                    return markSpan(written);
                }))
                {
                    return unsupported();
                }
                return outcome;
            }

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

            Writes writes() const
            {
                Writes found;
                for (std::uint8_t i = 0; i < m_Instruction->operand_count; i++)
                {
                    const ZydisDecodedOperand& operand = m_Operands[i];
                    if (operand.type != ZYDIS_OPERAND_TYPE_MEMORY || operand.mem.type != ZYDIS_MEMOP_TYPE_MEM || (operand.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE) == 0 || operand.mem.base == ZYDIS_REGISTER_ESP)
                    {
                        continue;
                    }
                    found.Repeated = (m_Instruction->attributes & ZYDIS_ATTRIB_HAS_REP) != 0 && isGPR32(operand.mem.base);
                    found.Size = operand.size / 8;
                    if (i < m_Instruction->operand_count_visible && !found.Repeated)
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

            // Before the instruction, whose writes to its registers would change it: the pages
            // of its store's first and last bytes into marks::Page and marks::Last, or for a
            // repeated one, where its base starts. See amd64/WriteMarks.hpp.
            bool prepareMarks(const Writes& written, const ZydisEncoderRequest& encoderRequest)
            {
                if (written.Operand >= 0)
                {
                    return preparePage(encoderRequest.operands[written.Operand], written.Size);
                }
                if (written.Implicit != ZYDIS_REGISTER_NONE)
                {
                    if (!isGPR32(written.Implicit))
                    {
                        return false;
                    }
                    m_Assembler.mov(marks::Page, hostGPR32(written.Implicit));
                    if (!written.Repeated)
                    {
                        toPages(written.Size);
                    }
                }
                return true;
            }

            void finishMarks(const Writes& written)
            {
                if (written.Repeated)
                {
                    markRange(hostGPR32(written.Implicit), written.Size);
                }
                else if (written.any())
                {
                    markPages(written.Size);
                }
            }

            // After the last of the stores that share their marks, those of the span MarkPlan
            // gathered, through the registers they all used.
            bool markSpan(const Writes& written)
            {
                const ZydisDecodedOperand& store = m_Operands[written.Operand];
                ZydisEncoderOperand memory{};
                memory.type = ZYDIS_OPERAND_TYPE_MEMORY;
                memory.mem.base = store.mem.base;
                memory.mem.index = store.mem.index;
                memory.mem.scale = store.mem.index == ZYDIS_REGISTER_NONE ? 0 : store.mem.scale;
                memory.mem.displacement = m_Marks.First;
                if (!preparePage(memory, m_Marks.Size))
                {
                    return false;
                }
                markPages(m_Marks.Size);
                return true;
            }

            // marks::Page and marks::Last = the pages of the first and last bytes of a store
            // of size bytes to memory, a guest memory operand.
            bool preparePage(const ZydisEncoderOperand& memory, std::int32_t size)
            {
                ZydisEncoderRequest lea = request(ZYDIS_MNEMONIC_LEA, { registerOperand(ZYDIS_REGISTER_R11D), memory });
                lea.operands[1].mem.size = 4;
                if (!emit(lea))
                {
                    return false;
                }
                toPages(size);
                return true;
            }

            // From the address of a store of size bytes in marks::Page, the pages of its first
            // and last bytes; a byte store has no last. SHR changes the flags, which stay on
            // the host's stack meanwhile.
            void toPages(std::int32_t size)
            {
                const bool last = size > 1;
                if (last)
                {
                    m_Assembler.lea(marks::Last, x86::ptr(marks::Page, size - 1));
                }
                if (m_Features.BMI2)
                {
                    m_Assembler.shrx(marks::Page, marks::Page, marks::Count);
                    if (last)
                    {
                        m_Assembler.shrx(marks::Last, marks::Last, marks::Count);
                    }
                    return;
                }
                m_Assembler.pushfq();
                m_Assembler.shr(marks::Page, GuestWrites::PageShift);
                if (last)
                {
                    m_Assembler.shr(marks::Last, GuestWrites::PageShift);
                }
                m_Assembler.popfq();
            }

            // After the store: the same page twice, unless it crossed into the next.
            void markPages(std::int32_t size)
            {
                m_Assembler.mov(x86::byte_ptr(marks::Map, marks::Page.r64()), GuestWrites::Written);
                if (size > 1)
                {
                    m_Assembler.mov(x86::byte_ptr(marks::Map, marks::Last.r64()), GuestWrites::Written);
                }
            }

            // Marks the pages a repeated string instruction wrote, its base having started
            // at marks::Page and ended at end: [start, end) forwards, and backwards the
            // elements from end's next to start's. Byte marks, so that nothing past them is
            // marked. The loop is the one branch writes take, as long as the copy or fill
            // itself.
            void markRange(x86::Gp end, std::int32_t size)
            {
                Label backwards = m_Assembler.new_label();
                Label ordered = m_Assembler.new_label();
                Label next = m_Assembler.new_label();
                m_Assembler.pushfq();
                m_Assembler.mov(x86::r13d, end);
                m_Assembler.cmp(marks::Page, x86::r13d);
                m_Assembler.ja(backwards);
                m_Assembler.lea(x86::r13d, x86::ptr(x86::r13d, -1));
                m_Assembler.jmp(ordered);
                m_Assembler.bind(backwards);
                m_Assembler.lea(x86::r14d, x86::ptr(x86::r13d, size));
                m_Assembler.lea(x86::r13d, x86::ptr(marks::Page, size - 1));
                m_Assembler.mov(marks::Page, x86::r14d);
                m_Assembler.bind(ordered);
                m_Assembler.shr(marks::Page, GuestWrites::PageShift);
                m_Assembler.shr(x86::r13d, GuestWrites::PageShift);
                m_Assembler.bind(next);
                m_Assembler.mov(x86::byte_ptr(marks::Map, marks::Page.r64()), GuestWrites::Written);
                m_Assembler.inc(marks::Page);
                m_Assembler.cmp(marks::Page, x86::r13d);
                m_Assembler.jbe(next);
                m_Assembler.popfq();
            }

            // With based addressing: memory operands are rebased; an ESP the instruction
            // writes is computed in R14D and set from there; and the registers that implicit
            // memory operands such as string instructions' use get the base added for the
            // instruction, which then uses 64-bit addressing, and taken off again.
            Outcome reencodeBased(ZydisEncoderRequest& encoderRequest)
            {
                bool stackWritten = false;
                std::array<ZydisRegister, 2> implicitBases{};
                std::size_t implicitCount = 0;
                for (std::uint8_t i = 0; i < m_Instruction->operand_count; i++)
                {
                    const ZydisDecodedOperand& operand = m_Operands[i];
                    const bool visible = i < m_Instruction->operand_count_visible;
                    if (writesStackPointer(operand))
                    {
                        if (!visible || operand.reg.value != ZYDIS_REGISTER_ESP)
                        {
                            return unsupported();
                        }
                        stackWritten = true;
                    }
                    if (visible || operand.type != ZYDIS_OPERAND_TYPE_MEMORY || operand.mem.type != ZYDIS_MEMOP_TYPE_MEM)
                    {
                        continue;
                    }
                    const ZydisRegister base = operand.mem.base;
                    if (!isGPR32(base) || base == ZYDIS_REGISTER_ESP)
                    {
                        return unsupported();
                    }
                    if (std::find(implicitBases.begin(), implicitBases.begin() + implicitCount, base) == implicitBases.begin() + implicitCount)
                    {
                        if (implicitCount == implicitBases.size())
                        {
                            return unsupported();
                        }
                        implicitBases[implicitCount++] = base;
                    }
                }
                if (stackWritten)
                {
                    if (implicitCount != 0)
                    {
                        return unsupported();
                    }
                    m_Assembler.mov(x86::r14d, x86::r9d);
                    for (std::uint8_t i = 0; i < encoderRequest.operand_count; i++)
                    {
                        ZydisEncoderOperand& operand = encoderRequest.operands[i];
                        if (operand.type == ZYDIS_OPERAND_TYPE_REGISTER && operand.reg.value == ZYDIS_REGISTER_ESP)
                        {
                            operand.reg.value = s_Scratch;
                        }
                    }
                }
                if (!rebaseAll(encoderRequest))
                {
                    return unsupported();
                }
                if (borrowedAddress(encoderRequest) && (stackWritten || implicitCount != 0))
                {
                    return unsupported();
                }
                std::optional<x86::Gp> borrowed;
                if (!borrowAddress(encoderRequest, borrowed))
                {
                    return unsupported();
                }
                for (std::size_t i = 0; i < implicitCount; i++)
                {
                    const x86::Gp reg = hostGPR32(implicitBases[i]).r64();
                    m_Assembler.lea(reg, x86::ptr(reg, x86::r12));
                }
                if (implicitCount != 0)
                {
                    encoderRequest.address_size_hint = ZYDIS_ADDRESS_SIZE_HINT_64;
                }
                if (!emit(encoderRequest))
                {
                    return unsupported();
                }
                // The base's low half is zero, so the low half is the guest's address.
                for (std::size_t i = 0; i < implicitCount; i++)
                {
                    const x86::Gp reg = hostGPR32(implicitBases[i]);
                    m_Assembler.mov(reg, reg);
                }
                if (borrowed)
                {
                    m_Assembler.mov(*borrowed, x86::r14);
                }
                if (stackWritten)
                {
                    setStack(x86::r14d);
                }
                return Outcome::Continue;
            }

            // The memory operand whose address needs a REX prefix, which AH, CH, DH and BH
            // cannot be encoded along: one through R9, R12 or R13, or ESP, which becomes R9.
            ZydisEncoderOperand* borrowedAddress(ZydisEncoderRequest& encoderRequest) const
            {
                if (!usesHighByte())
                {
                    return nullptr;
                }
                for (std::uint8_t i = 0; i < encoderRequest.operand_count; i++)
                {
                    ZydisEncoderOperand& operand = encoderRequest.operands[i];
                    if (operand.type == ZYDIS_OPERAND_TYPE_MEMORY && (isExtended(operand.mem.base) || isExtended(operand.mem.index) || operand.mem.base == ZYDIS_REGISTER_ESP))
                    {
                        return &operand;
                    }
                }
                return nullptr;
            }

            // Puts borrowedAddress's address in a guest register the instruction does not
            // use, kept meanwhile in R14, for the caller to put back after the instruction.
            bool borrowAddress(ZydisEncoderRequest& encoderRequest, std::optional<x86::Gp>& borrowed)
            {
                ZydisEncoderOperand* const operand = borrowedAddress(encoderRequest);
                if (!operand)
                {
                    return true;
                }
                const std::optional<ZydisRegister> free = unusedRegister();
                if (!free)
                {
                    return false;
                }
                borrowed = hostGPR32(*free).r64();
                m_Assembler.mov(x86::r14, *borrowed);
                // The guest's 32-bit address, zero-extended, or with the base, the host's.
                ZydisEncoderRequest lea = request(ZYDIS_MNEMONIC_LEA, { registerOperand(m_Based ? widened(*free) : *free), *operand });
                lea.operands[1].mem.size = m_Based ? 8 : 4;
                if (!emit(lea))
                {
                    return false;
                }
                operand->mem.base = widened(*free);
                operand->mem.index = ZYDIS_REGISTER_NONE;
                operand->mem.scale = 0;
                operand->mem.displacement = 0;
                return true;
            }

            bool usesHighByte() const
            {
                for (std::uint8_t i = 0; i < m_Instruction->operand_count; i++)
                {
                    if (m_Operands[i].type == ZYDIS_OPERAND_TYPE_REGISTER && isHighByte(m_Operands[i].reg.value))
                    {
                        return true;
                    }
                }
                return false;
            }

            // A guest register, other than ESP, that none of the instruction's operands use.
            std::optional<ZydisRegister> unusedRegister() const
            {
                for (const ZydisRegister candidate : { ZYDIS_REGISTER_EBP, ZYDIS_REGISTER_ESI, ZYDIS_REGISTER_EDI, ZYDIS_REGISTER_EDX, ZYDIS_REGISTER_ECX, ZYDIS_REGISTER_EBX, ZYDIS_REGISTER_EAX })
                {
                    bool used = false;
                    for (std::uint8_t i = 0; i < m_Instruction->operand_count && !used; i++)
                    {
                        const ZydisDecodedOperand& operand = m_Operands[i];
                        if (operand.type == ZYDIS_OPERAND_TYPE_REGISTER)
                        {
                            used = widened(operand.reg.value) == widened(candidate);
                        }
                        else if (operand.type == ZYDIS_OPERAND_TYPE_MEMORY)
                        {
                            used = widened(operand.mem.base) == widened(candidate) || widened(operand.mem.index) == widened(candidate);
                        }
                    }
                    if (!used)
                    {
                        return candidate;
                    }
                }
                return std::nullopt;
            }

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

            x86::Assembler& m_Assembler;
            void* m_ExitStub;
            bool m_Based;
            HostFeatures m_Features;
            std::vector<CodeSpan>* m_Spans;
            std::vector<ReturnCheck>& m_ReturnChecks;
            std::vector<ColdPath> m_Cold;

            // Data a rule's code reads, placed after the block's code.
            struct Constant
            {
                Label At;
                std::vector<std::byte> Bytes;
                std::uint32_t Alignment;
            };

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
            std::size_t m_DataStart = 0;
            std::uint32_t m_RebuiltLoads = 0;
            // Whether TOP is 0 and every x87 register valid since the block's last x87
            // instruction or host code, as an MMX instruction leaves them.
            bool m_EnteredMMX = false;
        };

        // What a rule translates with: the block's builder, at the instructions it took.
        class RuleEmitter final : public TranslationEmitter
        {
        public:
            RuleEmitter(BlockBuilder& builder, const TranslationContext& context) noexcept :
                m_Builder(builder),
                m_Context(context)
            {
            }

            std::span<const DecodedInstruction> block() const noexcept override
            {
                return m_Context.block();
            }

            std::uint32_t index() const noexcept override
            {
                return m_Context.index();
            }

            bool based() const noexcept override
            {
                return m_Context.based();
            }

            bool flagsLiveAfter(std::uint32_t count) const override
            {
                return m_Context.flagsLiveAfter(count);
            }

            x86::Assembler& assembler() noexcept override
            {
                return m_Builder.assembler();
            }

            x86::Gp hostRegister(ZydisRegister reg) const override
            {
                const ZydisRegisterClass kind = ZydisRegisterGetClass(reg);
                const bool stack = widened(reg) == ZYDIS_REGISTER_RSP;
                switch (kind)
                {
                case ZYDIS_REGCLASS_GPR32:
                    return hostGPR32(reg);
                case ZYDIS_REGCLASS_GPR16:
                    return stack ? x86::r9w : x86::gpw(static_cast<std::uint32_t>(reg - ZYDIS_REGISTER_AX));
                case ZYDIS_REGCLASS_GPR8:
                    if (isHighByte(reg))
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

            std::optional<x86::Mem> memory(const ZydisDecodedOperand& operand) override
            {
                return m_Builder.memoryOf(operand);
            }

            bool markWritten(const ZydisDecodedOperand& memory) override
            {
                return m_Builder.markWritten(memory);
            }

            x86::Mem constant(std::span<const std::byte> bytes, std::uint32_t alignment) override
            {
                return m_Builder.constant(bytes, alignment);
            }

            void popX87(std::uint32_t count) override
            {
                m_Builder.popX87(count);
            }

            void jumpTo(Address address) override
            {
                m_Builder.linkableExit(address);
                m_Ended = true;
            }

            void returnFromFunction(std::uint16_t release) override
            {
                m_Builder.returnFrom(release);
                m_Ended = true;
            }

            bool ended() const noexcept
            {
                return m_Ended;
            }

        private:
            BlockBuilder& m_Builder;
            const TranslationContext& m_Context;
            bool m_Ended = false;
        };

        std::optional<Outcome> BlockBuilder::ruled(const TranslationRule& rule, const TranslationContext& context, std::span<const DecodedInstruction> block, std::uint32_t index, std::uint32_t count)
        {
            const DecodedInstruction& last = block[index + count - 1];
            m_EnteredMMX = false;
            RuleEmitter emitter(*this, context);
            {
                const SpanScope scope(*this, CodePart::Rule);
                if (!rule.translate(emitter, count))
                {
                    return std::nullopt;
                }
            }
            if (emitter.ended())
            {
                return Outcome::EndBlock;
            }
            // The last instruction ended the block, but the rule did not.
            if (endsBlock(last.Instruction))
            {
                stop(StopReason::UnsupportedInstruction, last.Address);
                return Outcome::EndBlock;
            }
            return Outcome::Continue;
        }

        // Where the check of what a translation assumes finds it otherwise: on to the
        // dispatcher at entry, as a dispatched exit, the guest's state as the translation
        // was entered with it, its status flags in the host's, which the exit stub stores.
        void emitAssumptionMismatch(x86::Assembler& assembler, Address entry, const Label& mismatch, void* exitStatusStub)
        {
            assembler.bind(mismatch);
            assembler.mov(x86::dword_ptr(s_Context, static_cast<std::int32_t>(offsetof(ThreadContext, EIP))), entry);
            assembler.jmp(imm(exitStatusStub));
        }

        // The code before the block's own, IndirectEntrySize bytes long: the indirect entry,
        // which falls through to the block's code where R14D is entry, after the code that
        // leaves through the context's IndirectMiss where it is not. Returns the entry's
        // offset, or nothing where they do not fit, which no encoding should make. Where the
        // flags the block is entered with matter, the check leaves them as they are, at the
        // cost of a taken branch and of borrowing RCX meanwhile, in R13; elsewhere it
        // compares, and leaves room before the miss for where the check of what the
        // translation assumes finds it otherwise, which it puts there where mismatch is
        // given, see emitAssumptionMismatch. Bytes not run are INT3.
        std::optional<std::size_t> emitIndirectEntry(x86::Assembler& assembler, Address entry, bool keepFlags, const Label* mismatch = nullptr, void* exitStatusStub = nullptr)
        {
            const std::size_t start = assembler.offset();
            if (mismatch != nullptr && !keepFlags)
            {
                emitAssumptionMismatch(assembler, entry, *mismatch, exitStatusStub);
            }
            const x86::Mem missTarget = x86::qword_ptr(s_Context, static_cast<std::int32_t>(offsetof(ThreadContext, IndirectMiss)));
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

        // The check of what a translation assumes the context holds where it is entered,
        // one or two values, at its start: falls through where it holds them, and goes to
        // mismatch where not, RCX as it was. Where the block's flags are unspecified as
        // it is entered (LiftedBlock::EntryFlagsUnspecified), each value compared by CMP,
        // and JNE to mismatch: what leaves before the block writes them, a fault too,
        // leaves those the check left. Where they are not, the flags as they were too: LEA takes off what is assumed from the value, or of
        // two, from the first added to eight times the second, the first being less than
        // eight, in RCX, borrowed meanwhile in R13, with R14, which is zero only where
        // they are as assumed; and JRCXZ takes it. A problem where it cannot check what
        // is assumed.
        std::optional<std::string> emitAssumptionCheck(x86::Assembler& assembler, std::span<const EntryAssumption> assumed, const Label& mismatch, bool flagsKept)
        {
            const auto field = [](const EntryAssumption& assumption)
            {
                return x86::ptr(s_Context, static_cast<std::int32_t>(assumption.Offset), assumption.Size);
            };
            const auto load = [&](const x86::Gp& to, const EntryAssumption& assumption)
            {
                assumption.Size < 4 ? assembler.movzx(to, field(assumption)) : assembler.mov(to, field(assumption));
            };

            if (!flagsKept)
            {
                if (assumed.empty())
                {
                    return "no assumptions to check";
                }
                Label differs = assembler.new_label();
                Label held = assembler.new_label();
                for (std::size_t i = 0; i < assumed.size(); i++)
                {
                    if (assumed[i].Size != 1 && assumed[i].Size != 2 && assumed[i].Size != 4)
                    {
                        return std::format("an assumption of {} bytes, which the check does not take", assumed[i].Size);
                    }
                    assembler.cmp(field(assumed[i]), imm(static_cast<std::int64_t>(static_cast<std::int32_t>(assumed[i].Value))));
                    if (i + 1 == assumed.size())
                    {
                        assembler.short_().je(held);
                        break;
                    }
                    assembler.short_().jne(differs);
                }
                assembler.bind(differs);
                assembler.jmp(mismatch);
                assembler.bind(held);
                return std::nullopt;
            }

            // Compared by twos where the first is below 8: ECX, the first, plus the
            // second times 8, less what they are assumed to be, is zero only where both
            // are.
            struct Group
            {
                const EntryAssumption* First;
                const EntryAssumption* Second;
            };

            std::vector<Group> groups;
            for (std::size_t i = 0; i < assumed.size(); i++)
            {
                if (assumed[i].Value >= (1u << 28))
                {
                    return std::format("an assumption of {:#x}, which the check does not take", assumed[i].Value);
                }
                if (i + 1 < assumed.size() && assumed[i].Value < 8 && assumed[i + 1].Value < (1u << 28))
                {
                    groups.push_back({ .First = &assumed[i], .Second = &assumed[i + 1] });
                    i++;
                    continue;
                }
                groups.push_back({ .First = &assumed[i], .Second = nullptr });
            }
            if (groups.empty())
            {
                return "no assumptions to check";
            }
            assembler.mov(x86::r13, x86::rcx);
            Label differs = assembler.new_label();
            Label held = assembler.new_label();
            for (std::size_t i = 0; i < groups.size(); i++)
            {
                const Group& group = groups[i];
                load(x86::ecx, *group.First);
                if (group.Second == nullptr)
                {
                    assembler.lea(x86::ecx, x86::ptr(x86::rcx, -static_cast<std::int32_t>(group.First->Value)));
                }
                else
                {
                    load(x86::r14d, *group.Second);
                    const auto sum = static_cast<std::int64_t>(group.First->Value) + static_cast<std::int64_t>(group.Second->Value) * 8;
                    assembler.lea(x86::ecx, x86::ptr(x86::rcx, x86::r14, 3, static_cast<std::int32_t>(-sum)));
                }
                if (i + 1 == groups.size())
                {
                    assembler.short_().jecxz(x86::rcx, held);
                    break;
                }
                Label next = assembler.new_label();
                assembler.short_().jecxz(x86::rcx, next);
                assembler.short_().jmp(differs);
                assembler.bind(next);
            }
            assembler.bind(differs);
            assembler.mov(x86::rcx, x86::r13);
            assembler.jmp(mismatch);
            assembler.bind(held);
            assembler.mov(x86::rcx, x86::r13);
            return std::nullopt;
        }

        // The block's instructions, decoded, reused by each thread's translations.
        thread_local std::vector<DecodedInstruction> s_Decoded;
    }

    Result<std::optional<TranslatedBlock>> Translator::translateCall(Address entry) const
    {
        CodeHolder code;
        code.init(m_Runtime.environment());
        EncodingErrors errors;
        errors.Current = entry;
        code.set_error_handler(&errors);
        x86::Assembler assembler(&code);
        // What is bound does not read the guest's flags, and the call stub keeps them.
        const std::optional<std::size_t> check = emitIndirectEntry(assembler, entry, false);
        if (!check)
        {
            return fail(ErrorCode::Unsupported, std::format("the indirect entry of the call at {:#x} does not fit", entry));
        }
        assembler.mov(x86::dword_ptr(s_Context, static_cast<std::int32_t>(offsetof(ThreadContext, EIP))), entry);
        assembler.jmp(imm(m_CallStub));
        if (errors.Failed)
        {
            return fail(ErrorCode::Unsupported, std::format("cannot encode the call at {:#x}: {}", entry, errors.Message));
        }
        void* host = nullptr;
        if (asmjit::Error error = m_Runtime._add(&host, &code); error != asmjit::Error::kOk)
        {
            return fail(ErrorCode::OutOfMemory, std::format("cannot place the call at {:#x}: AsmJit error {}", entry, std::uint32_t(error)));
        }
        TranslatedBlock block{ .Entry = entry, .HostStart = 0, .HostSize = 0, .IndirectStart = 0, .Instructions = { { 0u, entry } }, .Spans = {}, .ReturnChecks = {}, .PatchPoints = {}, .CounterSlot = {}, .Bypass = false, .Interpreted = {}, .Operations = {}, .Lowered = false, .Accesses = {}, .Probes = {}, .Decided = {}, .Vendor = false, .Assumed = {} };
        block.HostStart = reinterpret_cast<std::uintptr_t>(host) + IndirectEntrySize;
        block.IndirectStart = reinterpret_cast<std::uintptr_t>(host) + *check;
        block.HostSize = code.code_size() - IndirectEntrySize;
        m_Log.print(LogCategory::Translation, "call 0x{:08X} → {:#x}", entry, block.HostStart);
        return block;
    }

    Result<std::optional<TranslatedBlock>> Translator::translate(Address entry, const TranslationOptions& options) const
    {
        if (!options.Bypass && m_Bindings.contains(entry))
        {
            return translateCall(entry);
        }
        if (m_Mapping.readableBytes(entry) == 0)
        {
            return std::nullopt;
        }
        const Throughput::Clock::time_point started = Throughput::Clock::now();
        Throughput::Stages stages(TranslationStage::Decode);
        std::vector<DecodedInstruction>& decoded = s_Decoded;
        const BlockEnd end = decode(entry, decoded);
        stages.next(TranslationStage::Reencode);
        // The rules take their instructions before anything is planned, so that the plans
        // leave those to them.
        const RuleTable::Reading reading(m_Rules);
        std::vector<Ruling> rulings;
        if (!reading.rules().empty())
        {
            rulings = rule(decoded, reading.rules());
        }
        std::vector<StackForwarding::Action> plan;
        if (options.Optimize)
        {
            plan = StackForwarding::plan(decoded);
        }
        const std::vector<MarkPlan> marks = MarkPlan::plan(decoded);

        CodeHolder code;
        code.init(m_Runtime.environment());
        EncodingErrors errors;
        errors.Current = entry;
        code.set_error_handler(&errors);
        x86::Assembler assembler(&code);
        TranslatedBlock block{ .Entry = entry, .HostStart = 0, .HostSize = 0, .IndirectStart = 0, .Instructions = {}, .Spans = {}, .ReturnChecks = {}, .PatchPoints = {}, .CounterSlot = {}, .Bypass = options.Bypass, .Interpreted = {}, .Operations = {}, .Lowered = false, .Accesses = {}, .Probes = {}, .Decided = {}, .Vendor = false, .Assumed = {} };
        BlockBuilder builder(assembler, m_ExitStub, m_Based, m_Features, m_RecordSpans.load(std::memory_order_relaxed) ? &block.Spans : nullptr, block.ReturnChecks);
        const std::optional<std::size_t> check = emitIndirectEntry(assembler, entry, flagsLiveAtEntry(decoded));
        if (!check)
        {
            return fail(ErrorCode::Unsupported, std::format("the indirect entry of {:#x} does not fit", entry));
        }

        if (options.Counter)
        {
            // One more entry, without the flags: load, LEA and store.
            const x86::Mem counter = x86::dword_ptr(marks::Map, options.Counter->Displacement);
            assembler.mov(x86::r13d, counter);
            assembler.lea(x86::r13d, x86::ptr(x86::r13, 1));
            assembler.mov(counter, x86::r13d);
            block.CounterSlot = options.Counter->Slot;
        }
        // A five-byte no-op, which a hook's jump replaces whole.
        static constexpr std::uint8_t s_PatchPoint[PatchPointSize] = { 0x0F, 0x1F, 0x44, 0x00, 0x00 };
        const auto begin = [&](Address address, bool watched, std::optional<Address> hookedNext)
        {
            errors.Current = address;
            if (watched || hookedNext)
            {
                builder.hostRan();
            }
            const auto offset = static_cast<std::uint32_t>(assembler.offset() - IndirectEntrySize);
            block.Instructions.emplace_back(offset, address);
            if (hookedNext)
            {
                // To the hook stub, with where the hooks are and where to come back; stores and
                // LEA leave the flags alone.
                Label resume = assembler.new_label();
                assembler.mov(x86::dword_ptr(s_Context, static_cast<std::int32_t>(offsetof(ThreadContext, EIP))), address);
                assembler.mov(x86::dword_ptr(s_Context, static_cast<std::int32_t>(offsetof(ThreadContext, HookNext))), *hookedNext);
                assembler.lea(x86::r14, x86::ptr(resume));
                assembler.mov(x86::qword_ptr(s_Context, static_cast<std::int32_t>(offsetof(ThreadContext, HookResume))), x86::r14);
                assembler.jmp(imm(m_HookStub));
                assembler.bind(resume);
            }
            if (watched)
            {
                block.PatchPoints.emplace_back(static_cast<std::uint32_t>(assembler.offset() - IndirectEntrySize), address);
                assembler.embed(s_PatchPoint, sizeof(s_PatchPoint));
            }
        };
        bool ended = false;
        auto ruling = rulings.begin();
        for (std::uint32_t index = 0; index < decoded.size() && !ended; index++)
        {
            const DecodedInstruction& instruction = decoded[index];
            const std::optional<Address> hookedNext = instruction.Hooked ? std::optional<Address>(instruction.Address + instruction.Instruction.length) : std::nullopt;
            begin(instruction.Address, instruction.Watched, hookedNext);
            if (ruling != rulings.end() && ruling->Index == index)
            {
                // The rule's amd64 translation, or else its instructions as they are.
                const RuleContext context(decoded, index, m_Based, *this);
                const std::uint32_t count = ruling->Count;
                const std::optional<Outcome> outcome = builder.ruled(*ruling->Rule, context, decoded, index, count);
                ++ruling;
                if (outcome)
                {
                    ended = *outcome == Outcome::EndBlock;
                    index += count - 1;
                    continue;
                }
            }
            const StackForwarding::Action* rewrite = plan.empty() ? nullptr : &plan[index];
            const bool flagsLiveAfter = (instruction.Instruction.meta.category == ZYDIS_CATEGORY_CALL || amd64translation::isX87(instruction.Instruction)) && flagsLiveAtEntry(std::span(decoded).subspan(index + 1));
            ended = builder.translate(instruction.Instruction, instruction.Operands.data(), instruction.Address, index, rewrite, marks[index], flagsLiveAfter) == Outcome::EndBlock;
        }
        if (!ended)
        {
            if (end.Undecodable)
            {
                begin(end.Address, m_Watches.contains(end.Address), std::nullopt);
                builder.stop(StopReason::UndecodableInstruction, end.Address);
            }
            else
            {
                builder.linkableExit(end.Address);
            }
        }
        builder.finish();
        if (errors.Failed)
        {
            return fail(ErrorCode::Unsupported, std::format("cannot encode the translation of {:#x}: {}", errors.At, errors.Message));
        }

        stages.next(TranslationStage::Place);
        void* host = nullptr;
        if (asmjit::Error error = m_Runtime._add(&host, &code); error != asmjit::Error::kOk)
        {
            return fail(ErrorCode::OutOfMemory, std::format("cannot place the translation of {:#x}: AsmJit error {}", entry, std::uint32_t(error)));
        }
        stages.stop();
        block.HostStart = reinterpret_cast<std::uintptr_t>(host) + IndirectEntrySize;
        block.IndirectStart = reinterpret_cast<std::uintptr_t>(host) + *check;
        block.HostSize = code.code_size() - IndirectEntrySize;
        block.DataSize = static_cast<std::uint32_t>(code.code_size() - builder.dataStart());
        const std::uint64_t stashed = builder.stashedStores();
        const std::uint64_t rebuilt = builder.rebuiltLoads();
        if (options.Again)
        {
            m_Log.print(LogCategory::Optimization, "retranslated 0x{:08X} → {:#x}, {} instructions, {} bytes, stores stashed {}, loads rebuilt {}", entry, block.HostStart, block.Instructions.size(), block.HostSize, stashed, rebuilt);
        }
        else
        {
            m_Log.print(LogCategory::Translation, "0x{:08X} → {:#x}, {} instructions, {} bytes", entry, block.HostStart, block.Instructions.size(), block.HostSize);
            if (stashed != 0 || rebuilt != 0)
            {
                m_Log.print(LogCategory::Optimization, "inline 0x{:08X}, stores stashed {}, loads rebuilt {}", entry, stashed, rebuilt);
            }
        }
        if (stashed != 0 || rebuilt != 0)
        {
            magnum::countRewrites(stashed, rebuilt);
        }
        dump(block, decoded, {}, {}, reinterpret_cast<std::uintptr_t>(host), code.code_size(), options.Again);
        Throughput::finish(started, guestBytes(decoded), m_Log);
        return block;
    }

    Result<std::optional<TranslatedBlock>> Translator::lower(Address entry, bool bypass, SurveyedLowering* survey, std::optional<X87State> shape) const
    {
        if (!bypass && m_Bindings.contains(entry))
        {
            return translateCall(entry);
        }
        if (m_Mapping.readableBytes(entry) == 0)
        {
            return std::nullopt;
        }
        // A hooked instruction stays in its block: bIL has a barrier at it, and its marker
        // has the code go to the hook stub.
        const Throughput::Clock::time_point started = Throughput::Clock::now();
        std::vector<DecodedInstruction>& decoded = s_Decoded;
        {
            const Throughput::Stages decoding(TranslationStage::Decode);
            static_cast<void>(decode(entry, decoded, false));
        }

        // The translation goes on after a call as the direct translator's does: each of the
        // bIL blocks its calls end is lowered on its own, and the code of the next follows
        // where the call returns, see lower::amd64::encode.
        struct Segment
        {
            Address Entry = 0;
            std::size_t First = 0;
            std::uint32_t Count = 0;
            LiftedBlock Lifted;
            std::vector<lower::Marker> Markers;
            std::optional<bil::Block> Expanded;
            std::optional<bil::PreparedBlock> Reprepared;
            std::optional<lower::Lowering> Lowering;
            std::optional<Address> Continuation;

            const bil::Block& lowered() const
            {
                return Expanded ? *Expanded : Lifted.Code;
            }
        };

        // The x87's state assumed where the first segment is entered, and each later
        // one, predicted, where its call returns. Not where the dispatcher has the thread go to a
        // bound address's own code, which a check that leaves for it would not find again;
        // nor without a stub that stores the status flags, which only lowered code has.
        if ((m_Optimizations & static_cast<LoweringOptimizations>(LoweringOptimization::Shape)) == 0 || bypass || m_ExitStatusStub == nullptr)
        {
            shape.reset();
        }
        else if (shape)
        {
            const std::scoped_lock locked(m_UnassumedLock);
            if (m_Unassumed.contains(entry))
            {
                shape.reset();
            }
        }

        std::deque<Segment> segments;
        const bool continues = (m_Optimizations & static_cast<LoweringOptimizations>(LoweringOptimization::Calls)) != 0;
        const bool dumped = dumping();
        std::size_t first = 0;
        for (;;)
        {
            Segment& segment = segments.emplace_back();
            segment.Entry = first == 0 ? entry : decoded[first].Address;
            segment.First = first;
            const std::span<DecodedInstruction> rest = std::span(decoded).subspan(first);
            const auto mark = [&](std::uint32_t count)
            {
                segment.Markers.clear();
                segment.Markers.reserve(std::max<std::size_t>(count, 1));
                for (const DecodedInstruction& instruction : rest.first(count))
                {
                    segment.Markers.push_back({ .At = instruction.Address, .Next = instruction.next(), .Hooked = instruction.Hooked, .Watched = instruction.Watched });
                }
                if (segment.Markers.empty())
                {
                    // What does not decode stops the thread there; a watch still finds its
                    // place.
                    segment.Markers.push_back({ .At = segment.Entry, .Next = segment.Entry, .Hooked = false, .Watched = m_Watches.contains(segment.Entry) });
                }
            };
            // With the operations from the stack's top expanded, for the passes to follow
            // what they are made of.
            auto lifted = liftDecoded(segment.Entry, rest, magnum::StackOperations::Expanded, shape);
            if (!lifted)
            {
                return std::unexpected(std::move(lifted.error()));
            }
            mark(lifted->InstructionCount);
            segment.Lifted = std::move(*lifted);
            segment.Count = segment.Lifted.InstructionCount;
            // On after a call whose return is the next instruction the direct translator
            // took, as its code goes on there.
            const std::size_t next = first + segment.Count;
            const std::vector<bil::Operation>& operations = segment.Lifted.Code.Operations;
            const bool called = !operations.empty() && (operations.back().Code == bil::Opcode::Call || operations.back().Code == bil::Opcode::CallIndirect);
            if (!continues || !called || segment.Count == 0 || next >= decoded.size() || operations.back().Auxiliary != decoded[next].Address)
            {
                break;
            }
            segment.Continuation = decoded[next].Address;
            first = next;
            // Where the call returns, the x87's state it was made with, changed by what
            // the function called does to it, where its code tells that: each value it
            // leaves pushed, as a float it returns, a register more that holds one; each
            // it takes off, one less; the control word as it was, where no code of it
            // writes that. Nothing checks it there: the translation is invalidated with
            // the code that tells it, see x87EffectOf.
            if (shape)
            {
                const bil::Block& code = segment.Lifted.Code;
                const std::optional<std::uint64_t> top = magnum::stateAtExit(code, lift::slots::FPUTop, shape->Top);
                const std::optional<std::uint64_t> tags = magnum::stateAtExit(code, lift::slots::FPUTags, shape->Tags);
                const std::optional<std::uint64_t> control = magnum::stateAtExit(code, lift::slots::FPUControl, shape->Control);
                std::vector<std::pair<Address, Address>> read;
                const std::optional<X87Effect> effect = operations.back().Code == bil::Opcode::Call ? x87EffectOf(static_cast<Address>(operations.back().Immediate), read) : std::nullopt;
                shape.reset();
                if (top && tags && effect && effect->Count >= -8 && effect->Count <= 8)
                {
                    auto at = static_cast<std::uint32_t>(*top);
                    auto held = static_cast<std::uint32_t>(*tags);
                    for (std::int32_t i = 0; i < effect->Count; i++)
                    {
                        at = (at - 1) & 7;
                        held |= 1u << at;
                    }
                    for (std::int32_t i = 0; i < -effect->Count; i++)
                    {
                        held &= ~(1u << at);
                        at = (at + 1) & 7;
                    }
                    shape = X87State{ .Top = at, .Tags = static_cast<std::uint8_t>(held), .Control = control && effect->ControlKept ? std::optional(static_cast<std::uint16_t>(*control)) : std::nullopt };
                    segment.Lifted.Decided.insert(segment.Lifted.Decided.end(), read.begin(), read.end());
                }
            }
        }
        const std::span<const DecodedInstruction> instructions = std::span(decoded).first(segments.back().First + segments.back().Count);

        // The stores' marks planned as the direct translator's are, over all the
        // segments: a span may end in a later one than its first store's.
        const bool marksPlanned = (m_Optimizations & static_cast<LoweringOptimizations>(LoweringOptimization::Marks)) != 0;
        const auto plan = [&](bool planned)
        {
            const std::vector<MarkPlan> plans = planned ? MarkPlan::plan(instructions) : std::vector<MarkPlan>();
            for (Segment& segment : segments)
            {
                for (std::size_t at = 0; at < segment.Markers.size() && segment.Count != 0; at++)
                {
                    lower::Marker& marker = segment.Markers[at];
                    marker.Marks = lower::Marker::Marking::Unplanned;
                    if (!planned)
                    {
                        continue;
                    }
                    const MarkPlan& chosen = plans[segment.First + at];
                    marker.Marks = MarkingTable[static_cast<std::size_t>(chosen.Mark)];
                    marker.SpanFirst = chosen.Mark == MarkPlan::Kind::Span ? chosen.First - storedDisplacement(instructions[segment.First + at]) : 0;
                    marker.SpanSize = chosen.Size;
                }
            }
        };
        // Each segment lowered, with its bIL expanded where the lowering expands
        // operations, and prepared again, for the generic forms of what its expansions
        // made: the interpreter's stays as it was.
        const auto lowerSegments = [&]() -> std::expected<void, lower::Failure>
        {
            for (Segment& segment : segments)
            {
                Throughput::Stages timing(TranslationStage::Expand);
                segment.Expanded = lower::expand(segment.Lifted.Code, lower::amd64::host(m_Based), m_Expansion);
                if ((m_Optimizations & static_cast<LoweringOptimizations>(LoweringOptimization::Schedule)) != 0)
                {
                    timing.next(TranslationStage::Schedule);
                    if (auto sunk = lower::sink(segment.lowered(), segment.Markers))
                    {
                        segment.Expanded = std::move(*sunk);
                    }
                }
                segment.Reprepared.reset();
                if (segment.Expanded)
                {
                    timing.next(TranslationStage::Prepare);
                    auto prepared = bil::Interpreter::prepare(*segment.Expanded);
                    if (!prepared)
                    {
                        return std::unexpected(lower::Failure{ .Stage = "prepare", .Operation = lower::NoOperation, .Form = {}, .Reason = std::format("the block at {:#x}, expanded, is not valid bIL: {}\n{}", segment.Entry, prepared.error().Message, bil::print(*segment.Expanded)) });
                    }
                    segment.Reprepared = std::move(*prepared);
                }
                const bil::PreparedBlock& loweredPrepared = segment.Reprepared ? *segment.Reprepared : segment.Lifted.Prepared;
                timing.stop();
                auto lowering = lower::lower({ .Code = segment.lowered(), .Prepared = loweredPrepared, .Target = lower::amd64::host(m_Based) }, segment.Markers, lower::amd64::forms(), lower::amd64::encodable(m_Optimizations, m_Based), m_Log, m_Check, dumped);
                if (!lowering)
                {
                    lower::Failure failure = std::move(lowering.error());
                    failure.Reason = std::format("0x{:08X}: {}", segment.Entry, failure.Reason);
                    return std::unexpected(std::move(failure));
                }
                segment.Lowering = std::move(*lowering);
            }
            return {};
        };
        plan(marksPlanned);
        auto lowered = lowerSegments();
        if (!lowered && marksPlanned && lowered.error().Stage == lower::UnplannedMarks)
        {
            plan(false);
            lowered = lowerSegments();
        }
        if (!lowered)
        {
            const lower::Failure& failure = lowered.error();
            const std::string operation = failure.Operation == lower::NoOperation ? std::string() : std::format(", operation {}", failure.Operation);
            m_Log.print(LogCategory::Lowering, "{} 0x{:08X}: failed{}: {}", failure.Stage, entry, operation, failure.Reason);
            return fail(ErrorCode::Unsupported, std::format("cannot lower the block at {:#x}: {}{}: {}", entry, failure.Stage, operation, failure.Reason));
        }

        Throughput::Stages timing(TranslationStage::Encode);
        CodeHolder code;
        code.init(m_Runtime.environment());
        EncodingErrors errors;
        errors.Current = entry;
        code.set_error_handler(&errors);
        x86::Assembler assembler(&code);
        // The check leaves the flags as they are where code entered here may read them
        // before it writes them, as the direct translator's does.
        const bool flagsLive = flagsLiveAtEntry(instructions);
        std::vector<EntryAssumption>& assumed = segments.front().Lifted.Assumed;
        Label mismatch = assembler.new_label();
        const std::optional<std::size_t> check = emitIndirectEntry(assembler, entry, flagsLive, assumed.empty() ? nullptr : &mismatch, m_ExitStatusStub);
        if (!check)
        {
            return fail(ErrorCode::Unsupported, std::format("the indirect entry of {:#x} does not fit", entry));
        }
        if (!assumed.empty())
        {
            if (const std::optional<std::string> problem = emitAssumptionCheck(assembler, assumed, mismatch, !segments.front().Lifted.EntryFlagsUnspecified))
            {
                return fail(ErrorCode::Unsupported, std::format("cannot check what the block at {:#x} assumes: {}", entry, *problem));
            }
        }
        std::vector<lower::amd64::EncodedSegment> encoded;
        encoded.reserve(segments.size());
        // Where the translation ends in a call whose return goes on at code that writes the
        // flags before it reads them, the return's check may change them. One that goes on
        // in the translation has them as its code there does.
        std::vector<std::pair<Address, Address>> decided;
        for (std::size_t index = 0; index < segments.size(); index++)
        {
            const Segment& segment = segments[index];
            decided.insert(decided.end(), segment.Lifted.Decided.begin(), segment.Lifted.Decided.end());
            bool returnFlagsDead = false;
            if (segment.Continuation)
            {
                returnFlagsDead = !flagsLiveAtEntry(std::span(decoded).subspan(segment.First + segment.Count));
            }
            else
            {
                for (const lower::Instruction& instruction : segment.Lowering->Code.Instructions)
                {
                    if (instruction.Kind == lower::InstructionKind::Exit && (instruction.Exit == lower::ExitCode::Call || instruction.Exit == lower::ExitCode::CallIndirect))
                    {
                        if (const std::optional<Address> written = flagsWrittenFrom(instruction.Returns))
                        {
                            decided.emplace_back(instruction.Returns, *written);
                            returnFlagsDead = true;
                        }
                    }
                }
            }
            encoded.push_back({ .Code = &*segment.Lowering, .Environment = { .LeaveStub = m_LeaveStub, .LeaveStatusStub = m_LeaveStatusStub, .ExitStub = m_ExitStub, .ExitStatusStub = m_ExitStatusStub, .HookStub = m_HookStub, .Based = m_Based, .StatusBytes = (m_Optimizations & static_cast<LoweringOptimizations>(LoweringOptimization::Status)) != 0, .ReturnFlagsDead = returnFlagsDead, .Frames = (m_Optimizations & static_cast<LoweringOptimizations>(LoweringOptimization::Frames)) != 0, .Offsets = survey != nullptr, .Continuation = segment.Continuation } });
        }
        lower::amd64::Encoding encoding;
        // Offsets from where the block's code starts, HostStart, the entry check included.
        if (std::optional<lower::Failure> failure = lower::amd64::encode(assembler, encoded, encoding, IndirectEntrySize))
        {
            const std::string operation = failure->Operation == lower::NoOperation ? std::string() : std::format(", operation {}", failure->Operation);
            m_Log.print(LogCategory::Lowering, "{} 0x{:08X}: failed{}: {}", failure->Stage, entry, operation, failure->Reason);
            return fail(ErrorCode::Unsupported, std::format("cannot lower the block at {:#x}: {}{}: {}", entry, failure->Stage, operation, failure->Reason));
        }
        // Where the indirect entry has no room for it, after the code.
        if (!assumed.empty() && flagsLive)
        {
            emitAssumptionMismatch(assembler, entry, mismatch, m_ExitStatusStub);
        }
        if (errors.Failed)
        {
            return fail(ErrorCode::Unsupported, std::format("cannot encode the lowering of {:#x}: {}", entry, errors.Message));
        }

        timing.next(TranslationStage::Place);
        void* host = nullptr;
        if (asmjit::Error error = m_Runtime._add(&host, &code); error != asmjit::Error::kOk)
        {
            return fail(ErrorCode::OutOfMemory, std::format("cannot place the lowering of {:#x}: AsmJit error {}", entry, std::uint32_t(error)));
        }
        timing.stop();
        bool vendor = false;
        for (const Segment& segment : segments)
        {
            vendor = vendor || segment.Lowering->Vendor;
        }
        TranslatedBlock block{ .Entry = entry, .HostStart = 0, .HostSize = 0, .IndirectStart = 0, .Instructions = std::move(encoding.Instructions), .Spans = {}, .ReturnChecks = std::move(encoding.ReturnChecks), .PatchPoints = std::move(encoding.PatchPoints), .CounterSlot = {}, .Bypass = bypass, .Interpreted = {}, .Operations = std::move(encoding.Operations), .Lowered = true, .Accesses = std::move(encoding.Accesses), .Probes = std::move(encoding.Probes), .Decided = std::move(decided), .Vendor = vendor, .Assumed = std::move(assumed) };
        block.HostStart = reinterpret_cast<std::uintptr_t>(host) + IndirectEntrySize;
        block.IndirectStart = reinterpret_cast<std::uintptr_t>(host) + *check;
        block.HostSize = code.code_size() - IndirectEntrySize;
        // What asmjit places after the instructions, which are .text's buffer.
        block.DataSize = static_cast<std::uint32_t>(code.code_size() - code.text_section()->buffer_size());
        m_Log.print(LogCategory::Translation, "lowered 0x{:08X} → {:#x}, {} instructions, {} segments, {} bytes", entry, block.HostStart, block.Instructions.size(), segments.size(), block.HostSize);
        if (dumped)
        {
            std::vector<DumpedSegment> dumpedSegments;
            std::vector<DumpedStage> stages;
            for (Segment& segment : segments)
            {
                dumpedSegments.push_back({ .Lifted = std::move(*segment.Lifted.Unoptimized), .Optimized = segment.Lifted.Code });
                for (lower::StageText& stage : segment.Lowering->Stages)
                {
                    stages.push_back({ .Name = segments.size() == 1 ? std::string(stage.Stage) : std::format("{} 0x{:08X}", stage.Stage, segment.Entry), .Text = std::move(stage.Text) });
                }
            }
            dump(block, instructions, std::move(dumpedSegments), std::move(stages), reinterpret_cast<std::uintptr_t>(host), code.code_size(), false);
        }
        Throughput::finish(started, guestBytes(instructions), m_Log);
        if (survey != nullptr)
        {
            survey->Bytes = static_cast<std::uint32_t>(block.HostSize + (block.HostStart - block.IndirectStart));
            survey->EntryBytes = static_cast<std::uint32_t>(block.HostStart - block.IndirectStart);
            survey->FrameBytes = encoding.FrameBytes;
            survey->LeaveBytes = encoding.LeaveBytes;
            std::size_t from = 0;
            for (const Segment& segment : segments)
            {
                const std::size_t count = segment.Lowering->Code.Instructions.size();
                if (encoding.Offsets.size() >= from + count && encoding.Ends.size() >= from + count)
                {
                    surveyLowering(*survey, segment.lowered(), *segment.Lowering, std::span(encoding.Offsets).subspan(from, count), std::span(encoding.Ends).subspan(from, count));
                }
                from += count;
            }
            // The code kept off the way the block goes on is after the last instruction's,
            // and counted with it, as the direct translator's survey counts its own.
            const auto last = std::ranges::find_if(survey->HostInstructions.rbegin(), survey->HostInstructions.rend(), [](const SurveyedHostInstruction& host)
            {
                return host.Operation != NoSurveyedOperation;
            });
            if (last != survey->HostInstructions.rend())
            {
                last->Bytes += std::accumulate(encoding.OffWayBytes.begin(), encoding.OffWayBytes.end(), std::uint32_t{ 0 });
            }
        }
        return block;
    }

    void Translator::surveyLowering(SurveyedLowering& survey, const bil::Block& code, const lower::Lowering& lowering, std::span<const std::uint32_t> starts, std::span<const std::uint32_t> ends) const
    {
        survey.Vendor = survey.Vendor || lowering.Vendor;
        const auto base = static_cast<std::uint32_t>(survey.Operations.size());
        for (std::uint32_t index = 0; index < code.Operations.size(); index++)
        {
            const lower::Form* form = index < lowering.Forms.size() ? lowering.Forms[index] : nullptr;
            survey.Operations.push_back({ .Text = bil::printOperation(code, index), .Form = form != nullptr ? form->Name : std::string_view(), .Source = code.Operations[index].Source });
        }
        const lower::Host& host = lower::amd64::host(m_Based);
        for (std::uint32_t index = 0; index < starts.size(); index++)
        {
            const std::uint32_t operation = lowering.Code.Instructions[index].Operation;
            survey.HostInstructions.push_back({ .Text = lower::printInstruction(lowering.Code, host, index, &code), .Bytes = ends[index] - starts[index], .Operation = operation == lower::NoOperation ? NoSurveyedOperation : base + operation });
        }
    }
}

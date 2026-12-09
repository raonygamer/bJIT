#include "translate/Translator.hpp"

#include "bil/Interpreter.hpp"
#include "execute/BindingTable.hpp"
#include "execute/ThreadContext.hpp"
#include "execute/amd64/FloatState.hpp"
#include "lift/i386/GuestLayout.hpp"
#include "lift/i386/Lifter.hpp"
#include "lift/i386/StringIdiom.hpp"
#include "lower/amd64/BlockEmitter.hpp"
#include "lower/amd64/BlockSelector.hpp"
#include "lower/amd64/InstructionLowering.hpp"
#include "lower/amd64/Selector.hpp"
#include "magnum/BlockPass.hpp"
#include "magnum/Counters.hpp"
#include "magnum/StackForwarding.hpp"
#include "support/Log.hpp"
#include "translate/BlockLinker.hpp"
#include "translate/EncodingErrors.hpp"
#include "translate/InstructionHookTable.hpp"
#include "translate/MarkPlan.hpp"
#include "translate/RuleContext.hpp"
#include "translate/RuleTable.hpp"
#include "translate/TranslationDump.hpp"
#include "translate/WatchTable.hpp"
#include "translate/amd64/WriteMarks.hpp"
#include "xbe/ImageMapping.hpp"

#include <bjit/Execution.hpp>
#include <bjit/Magnum.hpp>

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

// The x86-64 translation. Translated code keeps the guest's registers in the host's 32-bit
// registers, but for ESP, which is in R9. 32-bit operations zero-extend, and stack
// operations move 4 bytes. R15 holds the ThreadContext; R10 and R8 are what stores mark
// the pages they write with, see amd64/WriteMarks.hpp; R11, R13, R14 and XMM8 to XMM11 are
// scratch, and XMM12 to XMM15 hold Magnum's stashes within a block. RSP is the host's: a
// guest call is a host call too, and a return a host return, see ExecutionStubTable.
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
                m_ReturnChecks(returnChecks),
                m_Checked(executionMode() == ExecutionMode::Lowered && coherenceReference() != CoherenceReference::None)
            {
            }

            // rewrite is what Magnum planned for the instruction, the block's index'th, or
            // null; marks, how its store marks the pages it writes. flagsLiveAfter is, for a
            // call, whether the flags a return comes back with may be read.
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

            std::uint32_t rebuiltLoads() const noexcept
            {
                return m_RebuiltLoads;
            }

            // For translation rules: see TranslationEmitter.

            x86::Assembler& assembler() noexcept
            {
                return m_Assembler;
            }

            const HostFeatures& features() const noexcept
            {
                return m_Features;
            }

            bool based() const noexcept
            {
                return m_Based;
            }

            // Translates count instructions of block from index with rule. Ends the block
            // where the rule did, or where the last instruction does and the rule did not.
            // The rule's x86-64 translation of count instructions of block from index; none,
            // having emitted nothing, where it has none.
            std::optional<Outcome> ruled(const TranslationRule& rule, const TranslationContext& context, std::span<const DecodedInstruction> block, std::uint32_t index, std::uint32_t count);

            std::optional<x86::Mem> memoryOf(const ZydisDecodedOperand& operand)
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

            x86::Mem constant(std::span<const std::byte> bytes, std::uint32_t alignment)
            {
                const Label label = m_Assembler.new_label();
                m_Constants.push_back({ label, { bytes.begin(), bytes.end() }, std::max<std::uint32_t>(alignment, 1) });
                return x86::ptr(label);
            }

            // Returns as RET release does.
            void returnFrom(std::uint16_t release)
            {
                storeHostFloat();
                m_Assembler.mov(x86::r14d, stackSlot(0));
                moveStack(4 + release);
                m_Assembler.ret();
            }

            // Leaves the block for the dispatcher, which goes on at address.
            void exitTo(Address address)
            {
                storeHostFloat();
                m_Assembler.mov(contextField(offsetof(ThreadContext, EIP)), address);
                m_Assembler.jmp(imm(m_ExitStub));
            }

            // Goes on to the block at address: through the dispatcher until it links the jump
            // to that block. See BlockLinker.
            void linkableExit(Address address)
            {
                storeHostFloat();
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
                storeHostFloat();
                if (m_Checked)
                {
                    m_Assembler.jmp(x86::qword_ptr(s_Context, static_cast<std::int32_t>(offsetof(ThreadContext, IndirectMiss))));
                    return;
                }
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
                callPushed(target, m_Next, m_FlagsLiveAfter);
                return Outcome::Continue;
            }

        public:
            // The rest of a call, once its return address is pushed: to target, or to the
            // guest address in R14D where there is none. Its return goes on at next, where
            // flagsLiveAfter says whether the flags may be read.
            void callPushed(std::optional<Address> target, Address next, bool flagsLiveAfter)
            {
                m_Next = next;
                m_FlagsLiveAfter = flagsLiveAfter;
                // A call to the next instruction, which pops its own address rather than
                // returning, only pushes it.
                if (target == m_Next)
                {
                    return;
                }
                storeHostFloat();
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
                loadHostFloat(m_HostFloat);
            }

            // In lowered blocks, around code that runs the guest's x87 or MMX instructions as
            // the host's own: puts the state use needs into the host's, and takes it back.
            void enterHostFloat(amd64::FloatUse use)
            {
                loadHostFloat(use);
                m_HostFloat = use;
            }

            // ended: whether the code before left the block, its ways out having put the
            // state back.
            void leaveHostFloat(bool ended)
            {
                if (!ended)
                {
                    storeHostFloat();
                }
                m_HostFloat = amd64::FloatUse::None;
            }

            // Returns to the guest address in R14D, as the host returns.
            void hostReturn()
            {
                storeHostFloat();
                if (m_Checked)
                {
                    m_Assembler.jmp(x86::qword_ptr(s_Context, static_cast<std::int32_t>(offsetof(ThreadContext, IndirectMiss))));
                    return;
                }
                m_Assembler.ret();
            }

            // The state use names, from the context into the host's.
            void loadHostFloat(amd64::FloatUse use)
            {
                if (use == amd64::FloatUse::X87)
                {
                    amd64::loadConditions(m_Assembler);
                }
                else if (use == amd64::FloatUse::MMX)
                {
                    amd64::loadMMX(m_Assembler);
                }
            }

            // The state the host's holds, back into the context.
            void storeHostFloat()
            {
                if (m_HostFloat == amd64::FloatUse::X87)
                {
                    amd64::storeConditions(m_Assembler);
                }
                else if (m_HostFloat == amd64::FloatUse::MMX)
                {
                    amd64::storeMMX(m_Assembler);
                }
            }

            // Goes on at taken where condition holds, at notTaken otherwise, as a Jcc does.
            void branchOn(x86::CondCode condition, Address taken, Address notTaken)
            {
                Label holds = m_Assembler.new_label();
                m_Assembler.j(condition, holds);
                linkableExit(notTaken);
                m_Assembler.bind(holds);
                linkableExit(taken);
            }

            // Goes on at zero where ECX is zero, else as branchOn, or at taken without a
            // condition. JECXZ reaches only a short way, so it jumps over a jump.
            void branchOnCount(Address zero, std::optional<x86::CondCode> condition, Address taken, Address notTaken)
            {
                Label isZero = m_Assembler.new_label();
                Label notZero = m_Assembler.new_label();
                m_Assembler.jecxz(x86::ecx, isZero);
                m_Assembler.jmp(notZero);
                m_Assembler.bind(isZero);
                linkableExit(zero);
                m_Assembler.bind(notZero);
                if (condition)
                {
                    branchOn(*condition, taken, notTaken);
                }
                else
                {
                    linkableExit(taken);
                }
            }

            // Write marks for a store of size bytes at the guest address LEA computes from
            // address: its pages before it, and their marks after it.
            void preparePagesOf(x86::Mem address, std::int32_t size)
            {
                address.set_size(4);
                m_Assembler.lea(marks::Page, address);
                toPages(size);
            }

            void markPagesOf(std::int32_t size)
            {
                markPages(size);
            }

            void prepareRangeOf(const x86::Gp& start)
            {
                m_Assembler.mov(marks::Page, start.r32());
            }

            void markRangeOf(const x86::Gp& end, std::int32_t size)
            {
                markRange(end.r32(), size);
            }

        private:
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
            // The guest's floating state the host's holds, in lowered blocks, for code that
            // runs its instructions as the host's own: put back in the context before every
            // way out, and taken again after a call.
            amd64::FloatUse m_HostFloat = amd64::FloatUse::None;
            bool m_Based;
            HostFeatures m_Features;
            std::vector<CodeSpan>* m_Spans;
            std::vector<ReturnCheck>& m_ReturnChecks;
            // Whether lowered blocks are checked against a reference: their indirect jumps
            // and returns leave through the dispatcher, which checks a block where it ends.
            bool m_Checked;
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
            std::uint32_t m_RebuiltLoads = 0;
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

        // What an instruction is lowered into: the block's builder.
        // A run of the block's instructions lowered whole: where each starts, and those it
        // runs as the per-instruction lowering runs them.
        class Segment
        {
        public:
            virtual ~Segment() = default;

            virtual void begin(std::uint32_t index) = 0;
            virtual lower::amd64::Outcome genericLowering(std::uint32_t index) = 0;
        };

        // A segment's instructions, from the block's index First on, begun and given the
        // generic lowering by the translation's own.
        template <typename Begin, typename GenericLowering>
        class InstructionSegment final : public Segment
        {
        public:
            InstructionSegment(Begin& begin, GenericLowering& genericLowering, std::uint32_t first) noexcept :
                m_Begin(begin),
                m_GenericLowering(genericLowering),
                m_First(first)
            {
            }

            void begin(std::uint32_t index) override
            {
                m_Begin(m_First + index);
            }

            lower::amd64::Outcome genericLowering(std::uint32_t index) override
            {
                return m_GenericLowering(m_First + index);
            }

        private:
            Begin& m_Begin;
            GenericLowering& m_GenericLowering;
            std::uint32_t m_First;
        };

        // Whether the instruction reads or writes C0 to C3, as it is lifted: where it is not
        // lifted, whether it may.
        bool usesConditions(const DecodedInstruction& instruction)
        {
            thread_local bil::Block s_Lifted;
            s_Lifted.Layout = &lift::guestLayout();
            s_Lifted.Start = instruction.Address;
            s_Lifted.Operations.clear();
            lift::Lifter lifter(s_Lifted);
            if (lifter.lift(std::span(&instruction, 1)) == 0)
            {
                return true;
            }
            return std::ranges::any_of(s_Lifted.Operations, [](const bil::Operation& operation)
            {
                return (operation.Code == bil::Opcode::GetState || operation.Code == bil::Opcode::SetState) && operation.Immediate >= lift::slots::C0 && operation.Immediate <= lift::slots::C3;
            });
        }

        // The guest's floating state an instruction run as the host's own reads or writes,
        // where lowered code does not keep it in the host's: the MMX registers where it names
        // one, as EMMS clears them; C0 to C3 where it is an x87 instruction, or saves or
        // restores the x87's state, that uses them.
        amd64::FloatUse floatUseOf(const DecodedInstruction& instruction)
        {
            const ZydisDecodedInstruction& decoded = instruction.Instruction;
            const auto names = [&](ZydisRegisterClass kind)
            {
                for (std::uint8_t i = 0; i < decoded.operand_count; i++)
                {
                    const ZydisDecodedOperand& operand = instruction.Operands[i];
                    if (operand.type == ZYDIS_OPERAND_TYPE_REGISTER && ZydisRegisterGetClass(operand.reg.value) == kind)
                    {
                        return true;
                    }
                }
                return false;
            };
            if (decoded.meta.isa_ext == ZYDIS_ISA_EXT_MMX || names(ZYDIS_REGCLASS_MMX))
            {
                return amd64::FloatUse::MMX;
            }
            if ((decoded.meta.isa_ext == ZYDIS_ISA_EXT_X87 || decoded.meta.isa_set == ZYDIS_ISA_SET_FXSAVE || names(ZYDIS_REGCLASS_X87)) && usesConditions(instruction))
            {
                return amd64::FloatUse::X87;
            }
            return amd64::FloatUse::None;
        }

        class LoweringTranslation final : public lower::amd64::BlockTranslation
        {
        public:
            // after: the block's instructions after this one, or after the segment's.
            LoweringTranslation(BlockBuilder& builder, const Translator& translator, std::span<const DecodedInstruction> after, Segment* segment = nullptr) noexcept :
                m_Builder(builder),
                m_Translator(translator),
                m_After(after),
                m_Segment(segment)
            {
            }

            void begin(std::uint32_t index) override
            {
                m_Segment->begin(index);
            }

            lower::amd64::Outcome genericLowering(std::uint32_t index) override
            {
                return m_Segment->genericLowering(index);
            }

            x86::Assembler& assembler() noexcept override
            {
                return m_Builder.assembler();
            }

            bool based() const noexcept override
            {
                return m_Builder.based();
            }

            bool flagsLiveAfter() const override
            {
                return m_Translator.flagsLiveAtEntry(m_After);
            }

            x86::Mem constant(std::span<const std::byte> bytes, std::uint32_t alignment) override
            {
                return m_Builder.constant(bytes, alignment);
            }

            void jump(Address target) override
            {
                m_Builder.linkableExit(target);
            }

            void exit(Address target) override
            {
                m_Builder.exitTo(target);
            }

            void branch(x86::CondCode condition, Address taken, Address notTaken) override
            {
                m_Builder.branchOn(condition, taken, notTaken);
            }

            void branchOnCount(Address zero, std::optional<x86::CondCode> condition, Address taken, Address notTaken) override
            {
                m_Builder.branchOnCount(zero, condition, taken, notTaken);
            }

            void preparePages(const x86::Mem& address, std::int32_t size) override
            {
                m_Builder.preparePagesOf(address, size);
            }

            void markPages(std::int32_t size) override
            {
                m_Builder.markPagesOf(size);
            }

            void prepareRange(const x86::Gp& start) override
            {
                m_Builder.prepareRangeOf(start);
            }

            void markRange(const x86::Gp& end, std::int32_t size) override
            {
                m_Builder.markRangeOf(end, size);
            }

            void indirect() override
            {
                m_Builder.indirectExit();
            }

            void call(std::optional<Address> target, Address next) override
            {
                m_Builder.callPushed(target, next, flagsLiveAfter());
            }

            void returnTo() override
            {
                m_Builder.hostReturn();
            }

            void stop(StopReason reason, Address address) override
            {
                m_Builder.stop(reason, address);
            }

        private:
            BlockBuilder& m_Builder;
            const Translator& m_Translator;
            std::span<const DecodedInstruction> m_After;
            Segment* m_Segment;
        };

        // The block's instruction at index lifted to bIL and lowered by patterns, or else operation by
        // operation, where the lowering takes it; nothing where it does not, for the instruction to be
        // translated as it is.
        std::optional<lower::amd64::Outcome> lowered(BlockBuilder& builder, const Translator& translator, std::span<const DecodedInstruction> block, std::uint32_t index, std::uint32_t& selected)
        {
            const DecodedInstruction& instruction = block[index];
            thread_local bil::Block s_Lifted;
            s_Lifted.Layout = &lift::guestLayout();
            s_Lifted.Start = instruction.Address;
            s_Lifted.Operations.clear();
            lift::Lifter lifter(s_Lifted);
            lifter.lift(std::span(&instruction, 1));
            if (!lower::amd64::lowerable(s_Lifted))
            {
                return std::nullopt;
            }
            LoweringTranslation translation(builder, translator, block.subspan(index + 1));
            const bool continues = !endsBlock(instruction.Instruction);
            if (const std::optional<lower::amd64::Outcome> outcome = lower::amd64::selectInstruction(translation, s_Lifted, instruction.next(), continues))
            {
                selected++;
                return outcome;
            }
            const Result<bil::PreparedBlock> prepared = bil::Interpreter::prepare(s_Lifted);
            if (!prepared)
            {
                return std::nullopt;
            }
            return lower::amd64::lowerInstruction(translation, s_Lifted, *prepared, instruction.next(), continues);
        }

        // A rule's instructions, from index, as its bIL lowered operation by operation, where it has bIL
        // the lowering takes; nothing where not.
        std::optional<Outcome> loweredRule(BlockBuilder& builder, const Translator& translator, std::span<const DecodedInstruction> block, std::uint32_t index, const lift::RuleRun& run)
        {
            thread_local bil::Block s_Ruled;
            s_Ruled.Layout = &lift::guestLayout();
            s_Ruled.Operations.clear();
            lift::Lifter lifter(s_Ruled);
            if (!lifter.liftRun(block, run) || !lower::amd64::lowerable(s_Ruled))
            {
                return std::nullopt;
            }
            const Result<bil::PreparedBlock> prepared = bil::Interpreter::prepare(s_Ruled);
            if (!prepared)
            {
                return std::nullopt;
            }
            const DecodedInstruction& last = block[index + run.Count - 1];
            LoweringTranslation translation(builder, translator, block.subspan(index + run.Count));
            const bool continues = !endsBlock(last.Instruction);
            return lower::amd64::lowerInstruction(translation, s_Ruled, *prepared, last.next(), continues) == lower::amd64::Outcome::EndBlock ? Outcome::EndBlock : Outcome::Continue;
        }

        // What a block's lowered segments came to, for its log lines.
        struct LoweringCounts
        {
            // Instructions run by the generic lowering.
            std::uint32_t Generic = 0;
            // bIL operations lifted, and left after Magnum's passes.
            std::uint32_t Lifted = 0;
            std::uint32_t Optimized = 0;
        };

        // The block's instructions from index up to the first that ends a bIL block, or up to
        // end, lifted, optimized by Magnum and lowered whole, with those the block selector
        // does not take run by segment as the per-instruction lowering runs them. count is
        // how many it took. The bIL lowered goes to dumped where it is given.
        lower::amd64::Outcome loweredSegment(BlockBuilder& builder, const Translator& translator, std::span<const DecodedInstruction> block, std::uint32_t index, std::uint32_t end, Segment& segment, std::uint32_t& count, LoweringCounts& counts, std::vector<DumpedSegment>* dumped)
        {
            const std::span<const DecodedInstruction> instructions = block.subspan(index, end - index);
            thread_local bil::Block s_Lifted;
            thread_local std::vector<Address> s_GenericLowering;
            thread_local std::vector<lower::amd64::BlockInstruction> s_Instructions;
            thread_local lower::amd64::MachineBlock s_Code;
            std::vector<Address>& genericLowering = s_GenericLowering;
            genericLowering.clear();
            const auto lift = [&]
            {
                s_Lifted.Layout = &lift::guestLayout();
                s_Lifted.Start = instructions.front().Address;
                s_Lifted.Operations.clear();
                lift::Lifter lifter(s_Lifted);
                return lifter.lift(instructions);
            };
            count = lift();
            s_Instructions.clear();
            for (std::uint32_t i = 0; i < count; i++)
            {
                const DecodedInstruction& instruction = instructions[i];
                s_Instructions.push_back({ .Source = instruction.Address, .Barrier = instruction.barrier(), .GenericLowering = false, .String = false, .Next = instruction.next() });
            }
            // The instructions the block selector has no patterns for: string instructions,
            // which it selects as a whole from their operations, and the rest run as the
            // per-instruction lowering runs them.
            for (std::uint32_t first = 0, i = 0; first < s_Lifted.Operations.size(); i++)
            {
                std::uint32_t last = first;
                while (last < s_Lifted.Operations.size() && s_Lifted.Operations[last].Source == s_Lifted.Operations[first].Source)
                {
                    last++;
                }
                const Address source = s_Lifted.Operations[first].Source;
                while (s_Instructions[i].Source != source)
                {
                    i++;
                }
                if (!lower::amd64::selectable(s_Lifted, first, last))
                {
                    const lift::EntryTest none = [](std::uint32_t, std::uint32_t)
                    {
                        return false;
                    };
                    if (lift::matchString(s_Lifted, first, last, instructions[i].next(), none))
                    {
                        s_Instructions[i].String = true;
                    }
                    else
                    {
                        genericLowering.push_back(source);
                    }
                }
                first = last;
            }
            for (;;)
            {
                for (lower::amd64::BlockInstruction& instruction : s_Instructions)
                {
                    instruction.GenericLowering = std::ranges::find(genericLowering, instruction.Source) != genericLowering.end();
                    instruction.String = instruction.String && !instruction.GenericLowering;
                }
                magnum::isolateInstructions(s_Lifted, genericLowering);
                const auto lifted = static_cast<std::uint32_t>(s_Lifted.Operations.size());
                thread_local bil::Block s_Unoptimized;
                if (dumped)
                {
                    s_Unoptimized = s_Lifted;
                }
                magnum::optimize(s_Lifted);
                std::optional<std::uint32_t> failed = lower::amd64::selectBlock(s_Lifted, s_Instructions, builder.based(), builder.features(), s_Code);
                if (!failed)
                {
                    LoweringTranslation translation(builder, translator, block.subspan(index + count), &segment);
                    const DecodedInstruction& last = instructions[count - 1];
                    const std::expected<lower::amd64::Outcome, std::uint32_t> emitted = lower::amd64::emitBlock(translation, s_Code, builder.based(), last.next(), !endsBlock(last.Instruction) || last.Instruction.meta.category == ZYDIS_CATEGORY_CALL);
                    if (emitted)
                    {
                        if (dumped)
                        {
                            dumped->push_back({ .Lifted = s_Unoptimized, .Optimized = s_Lifted, .GenericLowering = genericLowering });
                        }
                        counts.Lifted += lifted;
                        counts.Optimized += static_cast<std::uint32_t>(s_Lifted.Operations.size());
                        counts.Generic += static_cast<std::uint32_t>(std::ranges::count_if(s_Instructions, [](const lower::amd64::BlockInstruction& instruction)
                        {
                            return instruction.GenericLowering;
                        }));
                        return *emitted;
                    }
                    failed = emitted.error();
                }
                // The generic lowering for the instruction whose code the selection could not have.
                const Address address = instructions[*failed].Address;
                if (std::ranges::find(genericLowering, address) != genericLowering.end())
                {
                    for (std::uint32_t i = 0; i < count; i++)
                    {
                        genericLowering.push_back(instructions[i].Address);
                    }
                }
                else
                {
                    genericLowering.push_back(address);
                }
                lift();
            }
        }

        std::optional<Outcome> BlockBuilder::ruled(const TranslationRule& rule, const TranslationContext& context, std::span<const DecodedInstruction> block, std::uint32_t index, std::uint32_t count)
        {
            const DecodedInstruction& last = block[index + count - 1];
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

        // The code before the block's own, IndirectEntrySize bytes long: the indirect entry,
        // which falls through to the block's code where R14D is entry, after the code that
        // leaves through the context's IndirectMiss where it is not. Returns the entry's
        // offset, or nothing where they do not fit, which no encoding should make. Where the
        // flags the block is entered with matter, the check leaves them as they are, at the
        // cost of a taken branch and of borrowing RCX meanwhile, in R13; elsewhere it
        // compares. Bytes not run are INT3.
        std::optional<std::size_t> emitIndirectEntry(x86::Assembler& assembler, Address entry, bool keepFlags)
        {
            const std::size_t start = assembler.offset();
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
        TranslatedBlock block{ .Entry = entry, .HostStart = 0, .HostSize = 0, .IndirectStart = 0, .Instructions = { { 0u, entry } }, .Spans = {}, .ReturnChecks = {}, .PatchPoints = {}, .CounterSlot = {}, .Bypass = false, .Interpreted = {} };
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
        std::vector<DecodedInstruction>& decoded = s_Decoded;
        const BlockEnd end = decode(entry, decoded);
        // The rules take their instructions before anything is planned, so that the plans
        // leave those to them.
        const RuleTable::Reading reading(m_Rules);
        std::vector<Ruling> rulings;
        if (!reading.rules().empty())
        {
            rulings = rule(decoded, reading.rules());
        }
        const bool lowering = loweringForced();
        std::vector<StackForwarding::Action> plan;
        if (options.Optimize && !lowering)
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
        TranslatedBlock block{ .Entry = entry, .HostStart = 0, .HostSize = 0, .IndirectStart = 0, .Instructions = {}, .Spans = {}, .ReturnChecks = {}, .PatchPoints = {}, .CounterSlot = {}, .Bypass = options.Bypass, .Interpreted = {} };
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
        std::vector<DumpedSegment> segments;
        std::vector<DumpedSegment>* dumped = dumping() ? &segments : nullptr;
        bool ended = false;
        std::uint32_t loweredCount = 0;
        std::uint32_t selectedCount = 0;
        LoweringCounts counts;
        auto ruling = rulings.begin();
        // Instruction index begun, and run as the per-instruction lowering runs it.
        auto beginAt = [&](std::uint32_t index)
        {
            const DecodedInstruction& instruction = decoded[index];
            const std::optional<Address> hookedNext = instruction.Hooked ? std::optional<Address>(instruction.Address + instruction.Instruction.length) : std::nullopt;
            begin(instruction.Address, instruction.Watched, hookedNext);
        };
        // Runs an instruction of a lowered segment as the per-instruction lowering runs it, or
        // as it is, the guest's floating state it uses in the host's meanwhile.
        auto genericLoweringAt = [&](std::uint32_t index)
        {
            const DecodedInstruction& instruction = decoded[index];
            const bool flagsLiveAfter = instruction.Instruction.meta.category == ZYDIS_CATEGORY_CALL && flagsLiveAtEntry(std::span(decoded).subspan(index + 1));
            builder.enterHostFloat(floatUseOf(instruction));
            std::optional<lower::amd64::Outcome> outcome = lowered(builder, *this, decoded, index, selectedCount);
            if (!outcome)
            {
                outcome = builder.translate(instruction.Instruction, instruction.Operands.data(), instruction.Address, index, nullptr, marks[index], flagsLiveAfter) == Outcome::EndBlock ? lower::amd64::Outcome::EndBlock : lower::amd64::Outcome::Continue;
            }
            builder.leaveHostFloat(*outcome == lower::amd64::Outcome::EndBlock);
            return *outcome;
        };
        for (std::uint32_t index = 0; index < decoded.size() && !ended; index++)
        {
            const DecodedInstruction& instruction = decoded[index];
            if (lowering && (ruling == rulings.end() || ruling->Index != index))
            {
                const std::uint32_t segmentEnd = ruling != rulings.end() ? ruling->Index : static_cast<std::uint32_t>(decoded.size());
                InstructionSegment segment(beginAt, genericLoweringAt, index);
                std::uint32_t count = 0;
                ended = loweredSegment(builder, *this, decoded, index, segmentEnd, segment, count, counts, dumped) == lower::amd64::Outcome::EndBlock;
                index += count - 1;
                loweredCount += count;
                continue;
            }
            beginAt(index);
            // In lowered blocks, a rule's code, and the instruction run as it is where the rule
            // declines, find the guest's x87 state in the host's.
            if (lowering)
            {
                builder.enterHostFloat(amd64::FloatUse::X87);
            }
            if (ruling != rulings.end() && ruling->Index == index)
            {
                // The rule's x86-64 translation, or else its bIL's, lowered operation by operation; or else
                // its instructions as they are.
                const RuleContext context(decoded, index, m_Based, *this);
                const std::uint32_t count = ruling->Count;
                std::optional<Outcome> outcome = builder.ruled(*ruling->Rule, context, decoded, index, count);
                if (!outcome)
                {
                    outcome = loweredRule(builder, *this, decoded, index, { .Index = index, .Count = count, .Rule = ruling->Rule, .Context = &context });
                }
                ++ruling;
                if (outcome)
                {
                    ended = *outcome == Outcome::EndBlock;
                    builder.leaveHostFloat(ended);
                    index += count - 1;
                    continue;
                }
            }
            const StackForwarding::Action* rewrite = plan.empty() ? nullptr : &plan[index];
            const bool flagsLiveAfter = instruction.Instruction.meta.category == ZYDIS_CATEGORY_CALL && flagsLiveAtEntry(std::span(decoded).subspan(index + 1));
            ended = builder.translate(instruction.Instruction, instruction.Operands.data(), instruction.Address, index, rewrite, marks[index], flagsLiveAfter) == Outcome::EndBlock;
            builder.leaveHostFloat(ended);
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

        void* host = nullptr;
        if (asmjit::Error error = m_Runtime._add(&host, &code); error != asmjit::Error::kOk)
        {
            return fail(ErrorCode::OutOfMemory, std::format("cannot place the translation of {:#x}: AsmJit error {}", entry, std::uint32_t(error)));
        }
        block.HostStart = reinterpret_cast<std::uintptr_t>(host) + IndirectEntrySize;
        block.IndirectStart = reinterpret_cast<std::uintptr_t>(host) + *check;
        block.HostSize = code.code_size() - IndirectEntrySize;
        const std::uint64_t stashed = builder.stashedStores();
        const std::uint64_t rebuilt = builder.rebuiltLoads();
        if (options.Again)
        {
            m_Log.print(LogCategory::Optimization, "retranslated 0x{:08X} → {:#x}, {} instructions, {} bytes, stores stashed {}, loads rebuilt {}", entry, block.HostStart, block.Instructions.size(), block.HostSize, stashed, rebuilt);
        }
        else
        {
            m_Log.print(LogCategory::Translation, "0x{:08X} → {:#x}, {} instructions, {} bytes", entry, block.HostStart, block.Instructions.size(), block.HostSize);
            if (lowering)
            {
                m_Log.print(LogCategory::Translation, "lifted 0x{:08X}: {} instructions, {} operations", entry, loweredCount, counts.Lifted);
                m_Log.print(LogCategory::Optimization, "0x{:08X}: {} operations, {} after", entry, counts.Lifted, counts.Optimized);
                m_Log.print(LogCategory::Translation, "lowered 0x{:08X}: {} of {} instructions, {} generic, {} of those by patterns", entry, loweredCount, block.Instructions.size(), counts.Generic, selectedCount);
            }
            if (stashed != 0 || rebuilt != 0)
            {
                m_Log.print(LogCategory::Optimization, "inline 0x{:08X}, stores stashed {}, loads rebuilt {}", entry, stashed, rebuilt);
            }
        }
        if (stashed != 0 || rebuilt != 0)
        {
            magnum::countRewrites(stashed, rebuilt);
        }
        dump(block, decoded, std::move(segments), reinterpret_cast<std::uintptr_t>(host), code.code_size(), options.Again);
        return block;
    }

}

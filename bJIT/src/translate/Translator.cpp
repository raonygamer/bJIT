#include "translate/Translator.hpp"

#include "execute/HostBindings.hpp"
#include "execute/ThreadContext.hpp"
#include "translate/BlockLinker.hpp"
#include "translate/InstructionWatches.hpp"
#include "xbe/ImageMapping.hpp"

#include <asmjit/x86.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <format>

namespace bjit
{
    namespace
    {
        using namespace asmjit;

        constexpr std::uint32_t s_MaxBlockInstructions = 64;

        constexpr x86::Gp s_Context = x86::r15;
        constexpr ZydisRegister s_Scratch = ZYDIS_REGISTER_R14D;
        constexpr ZydisRegister s_Address = ZYDIS_REGISTER_R13D;

        constexpr ZyanU64 s_SegmentPrefixes = ZYDIS_ATTRIB_HAS_SEGMENT | ZYDIS_ATTRIB_HAS_SEGMENT_CS | ZYDIS_ATTRIB_HAS_SEGMENT_SS | ZYDIS_ATTRIB_HAS_SEGMENT_DS | ZYDIS_ATTRIB_HAS_SEGMENT_ES | ZYDIS_ATTRIB_HAS_SEGMENT_FS | ZYDIS_ATTRIB_HAS_SEGMENT_GS;

        x86::Mem contextField(std::size_t offset)
        {
            return x86::dword_ptr(s_Context, static_cast<std::int32_t>(offset));
        }

        bool isGPR32(ZydisRegister reg)
        {
            return reg >= ZYDIS_REGISTER_EAX && reg <= ZYDIS_REGISTER_EDI;
        }

        x86::Gp hostGPR32(ZydisRegister reg)
        {
            return x86::gpd(static_cast<std::uint32_t>(reg - ZYDIS_REGISTER_EAX));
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

        enum class Outcome
        {
            Continue,
            EndBlock
        };

        // Emits the translation of one block.
        class BlockBuilder
        {
        public:
            BlockBuilder(x86::Assembler& assembler, void* exitStub) :
                m_Assembler(assembler),
                m_ExitStub(exitStub)
            {
            }

            Outcome translate(const ZydisDecodedInstruction& instruction, const ZydisDecodedOperand* operands, Address address)
            {
                m_Instruction = &instruction;
                m_Operands = operands;
                m_Address = address;
                m_Next = address + instruction.length;

                // Titles run at ring 0 and write back the CPU's caches before a device reads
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
                    return reencode();
                }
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
                // The displacement, after the opcode, is aligned so that one store replaces it.
                while ((m_Assembler.offset() + 1) % 4 != 0)
                {
                    m_Assembler.embed_uint8(0x90);
                }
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

        private:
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

            // Goes on to the title address in R14D: to the block the indirect branch table
            // has for it, or to the table's miss code, which leaves for the dispatcher. The
            // check of the block's header uses SSE registers the title does not have, so that
            // the title's flags stay as they are.
            void indirectExit()
            {
                const auto field = [](std::size_t offset)
                {
                    return x86::qword_ptr(s_Context, static_cast<std::int32_t>(offset));
                };
                m_Assembler.mov(x86::r12, field(offsetof(ThreadContext, IndirectTable)));
                m_Assembler.movzx(x86::r13d, x86::r14w);
                static_assert(BlockLinker::IndirectIndexBits == 16);
                m_Assembler.mov(x86::r13, x86::qword_ptr(x86::r12, x86::r13, 3));
                m_Assembler.mov(x86::r12d, x86::dword_ptr(x86::r13, -static_cast<std::int32_t>(BlockHeaderSize)));
                m_Assembler.movd(x86::xmm8, x86::r14d);
                m_Assembler.movd(x86::xmm9, x86::r12d);
                m_Assembler.pcmpeqd(x86::xmm9, x86::xmm8);
                m_Assembler.pshufd(x86::xmm9, x86::xmm9, 0);
                m_Assembler.movq(x86::xmm10, x86::r13);
                m_Assembler.movq(x86::xmm11, field(offsetof(ThreadContext, IndirectMiss)));
                m_Assembler.pand(x86::xmm10, x86::xmm9);
                m_Assembler.pandn(x86::xmm9, x86::xmm11);
                m_Assembler.por(x86::xmm9, x86::xmm10);
                m_Assembler.movq(x86::r13, x86::xmm9);
                m_Assembler.jmp(x86::r13);
            }

            bool emit(ZydisEncoderRequest& encoderRequest)
            {
                std::array<std::uint8_t, ZYDIS_MAX_INSTRUCTION_LENGTH> bytes;
                ZyanUSize length = bytes.size();
                for (std::uint8_t i = 0; i < encoderRequest.operand_count; i++)
                {
                    if (encoderRequest.operands[i].type == ZYDIS_OPERAND_TYPE_MEMORY)
                    {
                        encoderRequest.address_size_hint = ZYDIS_ADDRESS_SIZE_HINT_32;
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

            // The title's FS is the thread's KPCR. The host's FS belongs to the host, so an
            // FS-relative operand becomes an absolute one: R13D = KPCR + offset.
            bool relocateFS(ZydisEncoderOperand& memory)
            {
                ZydisEncoderRequest lea = request(ZYDIS_MNEMONIC_LEA, { registerOperand(s_Address), memory });
                lea.operands[1].mem.size = 4;
                if (!emit(lea))
                {
                    return false;
                }
                // LEA keeps the title's flags intact.
                m_Assembler.mov(x86::r14d, contextField(offsetof(ThreadContext, KPCR)));
                m_Assembler.lea(x86::r13d, x86::ptr(x86::r13d, x86::r14d));
                memory.mem.base = s_Address;
                memory.mem.index = ZYDIS_REGISTER_NONE;
                memory.mem.scale = 0;
                memory.mem.displacement = 0;
                return true;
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
                return emit(mov);
            }

            Outcome pushValue(x86::Gp value)
            {
                m_Assembler.lea(x86::esp, x86::ptr(x86::esp, -4));
                m_Assembler.mov(x86::dword_ptr(x86::esp), value);
                return Outcome::Continue;
            }

            Outcome push()
            {
                // The operand is evaluated before ESP changes.
                if (m_Instruction->operand_width != 32 || !loadFirstOperand(s_Scratch))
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
                    m_Assembler.mov(x86::r14d, x86::dword_ptr(x86::esp));
                    m_Assembler.lea(x86::esp, x86::ptr(x86::esp, 4));
                    m_Assembler.mov(hostGPR32(operand.reg.value), x86::r14d);
                    return Outcome::Continue;
                }
                // A memory destination is addressed with the incremented ESP.
                ZydisEncoderRequest original;
                if (!originalRequest(original))
                {
                    return unsupported();
                }
                m_Assembler.mov(x86::r14d, x86::dword_ptr(x86::esp));
                m_Assembler.lea(x86::esp, x86::ptr(x86::esp, 4));
                ZydisEncoderRequest store = request(ZYDIS_MNEMONIC_MOV, { original.operands[0], registerOperand(s_Scratch) });
                return emit(store) ? Outcome::Continue : unsupported();
            }

            Outcome pushFlags()
            {
                m_Assembler.pushfq();
                m_Assembler.pop(x86::r14);
                return pushValue(x86::r14d);
            }

            Outcome popFlags()
            {
                m_Assembler.mov(x86::r14d, x86::dword_ptr(x86::esp));
                m_Assembler.lea(x86::esp, x86::ptr(x86::esp, 4));
                m_Assembler.push(x86::r14);
                m_Assembler.popfq();
                return Outcome::Continue;
            }

            // EAX, ECX, EDX, EBX, the original ESP, EBP, ESI, EDI, from the top down.
            Outcome pushAll()
            {
                m_Assembler.lea(x86::esp, x86::ptr(x86::esp, -32));
                for (std::uint32_t i = 0; i < 8; i++)
                {
                    const x86::Mem slot = x86::dword_ptr(x86::esp, std::int32_t(28 - i * 4));
                    if (i == 4)
                    {
                        m_Assembler.lea(x86::r14d, x86::ptr(x86::esp, 32));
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
                        m_Assembler.mov(x86::gpd(i), x86::dword_ptr(x86::esp, std::int32_t(28 - i * 4)));
                    }
                }
                m_Assembler.lea(x86::esp, x86::ptr(x86::esp, 32));
                return Outcome::Continue;
            }

            Outcome leave()
            {
                m_Assembler.mov(x86::esp, x86::ebp);
                m_Assembler.mov(x86::ebp, x86::dword_ptr(x86::esp));
                m_Assembler.lea(x86::esp, x86::ptr(x86::esp, 4));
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

            Outcome call()
            {
                const std::optional<Address> target = branchTarget();
                // An indirect target is evaluated before the return address is pushed.
                if (!target && !loadFirstOperand(s_Scratch))
                {
                    return unsupported();
                }
                m_Assembler.lea(x86::esp, x86::ptr(x86::esp, -4));
                m_Assembler.mov(x86::dword_ptr(x86::esp), m_Next);
                if (target)
                {
                    linkableExit(*target);
                }
                else
                {
                    indirectExit();
                }
                return Outcome::EndBlock;
            }

            Outcome ret()
            {
                std::int32_t release = 4;
                if (m_Instruction->operand_count_visible > 0)
                {
                    release += static_cast<std::int32_t>(m_Operands[0].imm.value.u);
                }
                m_Assembler.mov(x86::r14d, x86::dword_ptr(x86::esp));
                m_Assembler.lea(x86::esp, x86::ptr(x86::esp, release));
                indirectExit();
                return Outcome::EndBlock;
            }

            Outcome reencode()
            {
                ZydisEncoderRequest encoderRequest;
                if (!originalRequest(encoderRequest) || !emit(encoderRequest))
                {
                    return unsupported();
                }
                return Outcome::Continue;
            }

            x86::Assembler& m_Assembler;
            void* m_ExitStub;
            const ZydisDecodedInstruction* m_Instruction = nullptr;
            const ZydisDecodedOperand* m_Operands = nullptr;
            Address m_Address = 0;
            Address m_Next = 0;
        };
    }

    Translator::Translator(const ZydisDecoder& decoder, JitRuntime& runtime, const ImageMapping& mapping, const HostBindings& bindings, const InstructionWatches& watches, void* exitStub) :
        m_Decoder(decoder),
        m_Runtime(runtime),
        m_Mapping(mapping),
        m_Bindings(bindings),
        m_Watches(watches),
        m_ExitStub(exitStub)
    {
        ZydisFormatterInit(&m_Formatter, ZYDIS_FORMATTER_STYLE_INTEL);
    }

    Result<std::optional<TranslatedBlock>> Translator::translate(Address entry) const
    {
        if (m_Mapping.readableBytes(entry) == 0)
        {
            return std::nullopt;
        }

        CodeHolder code;
        code.init(m_Runtime.environment());
        x86::Assembler assembler(&code);
        BlockBuilder builder(assembler, m_ExitStub);
        // The header that indirect branches check.
        assembler.embed_uint32(entry);
        assembler.embed_uint32(0);

        TranslatedBlock block{ .Entry = entry, .HostStart = 0, .HostSize = 0, .Instructions = {}, .PatchPoints = {} };
        Address address = entry;
        for (std::uint32_t count = 0;; count++)
        {
            const std::size_t readable = m_Mapping.readableBytes(address);
            if (count == s_MaxBlockInstructions || readable == 0 || (count != 0 && m_Bindings.contains(address)))
            {
                builder.linkableExit(address);
                break;
            }
            const auto offset = static_cast<std::uint32_t>(assembler.offset() - BlockHeaderSize);
            block.Instructions.emplace_back(offset, address);
            if (m_Watches.contains(address))
            {
                // A five-byte no-op, which a hook's jump replaces whole.
                static constexpr std::uint8_t s_PatchPoint[PatchPointSize] = { 0x0F, 0x1F, 0x44, 0x00, 0x00 };
                assembler.embed(s_PatchPoint, sizeof(s_PatchPoint));
                block.PatchPoints.emplace_back(offset, address);
            }

            ZydisDecodedInstruction instruction;
            ZydisDecodedOperand operands[ZYDIS_MAX_OPERAND_COUNT];
            if (!ZYAN_SUCCESS(ZydisDecoderDecodeFull(&m_Decoder, toPointer<const void>(address), std::min<std::size_t>(readable, ZYDIS_MAX_INSTRUCTION_LENGTH), &instruction, operands)))
            {
                builder.stop(StopReason::UndecodableInstruction, address);
                break;
            }
            if (builder.translate(instruction, operands, address) == Outcome::EndBlock)
            {
                break;
            }
            address += instruction.length;
        }

        void* host = nullptr;
        if (asmjit::Error error = m_Runtime._add(&host, &code); error != asmjit::Error::kOk)
        {
            return fail(ErrorCode::OutOfMemory, std::format("cannot place the translation of {:#x}: AsmJit error {}", entry, std::uint32_t(error)));
        }
        block.HostStart = reinterpret_cast<std::uintptr_t>(host) + BlockHeaderSize;
        block.HostSize = code.code_size() - BlockHeaderSize;
        return block;
    }

    void Translator::discard(std::uintptr_t hostStart) const noexcept
    {
        m_Runtime.release(reinterpret_cast<void*>(hostStart - BlockHeaderSize));
    }

    std::string Translator::describe(Address address) const
    {
        const std::size_t readable = m_Mapping.readableBytes(address);
        ZydisDecodedInstruction instruction;
        ZydisDecodedOperand operands[ZYDIS_MAX_OPERAND_COUNT];
        if (readable == 0 || !ZYAN_SUCCESS(ZydisDecoderDecodeFull(&m_Decoder, toPointer<const void>(address), std::min<std::size_t>(readable, ZYDIS_MAX_INSTRUCTION_LENGTH), &instruction, operands)))
        {
            return {};
        }
        char text[256];
        if (!ZYAN_SUCCESS(ZydisFormatterFormatInstruction(&m_Formatter, &instruction, operands, instruction.operand_count_visible, text, sizeof(text), address, nullptr)))
        {
            return {};
        }
        return text;
    }
}

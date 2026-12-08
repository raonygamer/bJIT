#include "translate/amd64/HostForm.hpp"

#include "lift/i386/TitleLayout.hpp"

#include <asmjit/x86.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <span>

namespace bjit
{
    namespace
    {
        using namespace asmjit;
        using lower::amd64::HostInstruction;
        using lower::amd64::HostOperand;
        using lower::amd64::NoSlot;
        namespace slots = lift::slots;

        // The instruction sets whose state translated code keeps in the host's registers.
        constexpr ZydisISAExt HostedSetTable[] = { ZYDIS_ISA_EXT_X87, ZYDIS_ISA_EXT_MMX, ZYDIS_ISA_EXT_SSE };

        // Registers an instruction of those may name implicitly: their state, and the flags,
        // which its cpu flags say it reads or writes.
        constexpr ZydisRegister ImplicitTable[] = { ZYDIS_REGISTER_X87CONTROL, ZYDIS_REGISTER_X87STATUS, ZYDIS_REGISTER_X87TAG, ZYDIS_REGISTER_MXCSR };

        // The status flags, as Zydis names them, and their slots.
        struct FlagForm
        {
            ZydisAccessedFlagsMask Flag;
            std::uint32_t Slot;
        };

        constexpr FlagForm FlagTable[] = {
            { ZYDIS_CPUFLAG_CF, slots::CF },
            { ZYDIS_CPUFLAG_PF, slots::PF },
            { ZYDIS_CPUFLAG_AF, slots::AF },
            { ZYDIS_CPUFLAG_ZF, slots::ZF },
            { ZYDIS_CPUFLAG_SF, slots::SF },
            { ZYDIS_CPUFLAG_OF, slots::OF },
        };

        constexpr ZydisAccessedFlagsMask StatusFlags = ZYDIS_CPUFLAG_CF | ZYDIS_CPUFLAG_PF | ZYDIS_CPUFLAG_AF | ZYDIS_CPUFLAG_ZF | ZYDIS_CPUFLAG_SF | ZYDIS_CPUFLAG_OF;

        std::uint64_t slotsOf(ZydisAccessedFlagsMask flags)
        {
            std::uint64_t named = 0;
            for (const FlagForm& form : FlagTable)
            {
                named |= (flags & form.Flag) != 0 ? std::uint64_t{ 1 } << form.Slot : 0;
            }
            return named;
        }

        // A string instruction's operands: its element at ESI or EDI, or the accumulator.
        enum class StringOperand : std::uint8_t
        {
            None,
            Source,
            Destination,
            Accumulator
        };

        struct StringForm
        {
            ZydisMnemonic Mnemonic;
            InstId Id;
            StringOperand First;
            StringOperand Second;
            // It writes the accumulator, and memory.
            bool Loads;
            bool Stores;
        };

        constexpr StringForm StringFormTable[] = {
            { ZYDIS_MNEMONIC_MOVSB, x86::Inst::kIdMovs, StringOperand::Destination, StringOperand::Source, false, true },
            { ZYDIS_MNEMONIC_MOVSW, x86::Inst::kIdMovs, StringOperand::Destination, StringOperand::Source, false, true },
            { ZYDIS_MNEMONIC_MOVSD, x86::Inst::kIdMovs, StringOperand::Destination, StringOperand::Source, false, true },
            { ZYDIS_MNEMONIC_STOSB, x86::Inst::kIdStos, StringOperand::Destination, StringOperand::Accumulator, false, true },
            { ZYDIS_MNEMONIC_STOSW, x86::Inst::kIdStos, StringOperand::Destination, StringOperand::Accumulator, false, true },
            { ZYDIS_MNEMONIC_STOSD, x86::Inst::kIdStos, StringOperand::Destination, StringOperand::Accumulator, false, true },
            { ZYDIS_MNEMONIC_LODSB, x86::Inst::kIdLods, StringOperand::Accumulator, StringOperand::Source, true, false },
            { ZYDIS_MNEMONIC_LODSW, x86::Inst::kIdLods, StringOperand::Accumulator, StringOperand::Source, true, false },
            { ZYDIS_MNEMONIC_LODSD, x86::Inst::kIdLods, StringOperand::Accumulator, StringOperand::Source, true, false },
            { ZYDIS_MNEMONIC_CMPSB, x86::Inst::kIdCmps, StringOperand::Source, StringOperand::Destination, false, false },
            { ZYDIS_MNEMONIC_CMPSW, x86::Inst::kIdCmps, StringOperand::Source, StringOperand::Destination, false, false },
            { ZYDIS_MNEMONIC_CMPSD, x86::Inst::kIdCmps, StringOperand::Source, StringOperand::Destination, false, false },
            { ZYDIS_MNEMONIC_SCASB, x86::Inst::kIdScas, StringOperand::Accumulator, StringOperand::Destination, false, false },
            { ZYDIS_MNEMONIC_SCASW, x86::Inst::kIdScas, StringOperand::Accumulator, StringOperand::Destination, false, false },
            { ZYDIS_MNEMONIC_SCASD, x86::Inst::kIdScas, StringOperand::Accumulator, StringOperand::Destination, false, false },
        };

        // EAX's low byte, word and doubleword, by their sizes in bytes.
        constexpr std::array<x86::Gp, 5> AccumulatorTable = { x86::Gp{}, x86::al, x86::ax, x86::Gp{}, x86::eax };

        constexpr std::uint8_t bitOf(std::uint32_t slot)
        {
            return static_cast<std::uint8_t>(1u << slot);
        }

        // A string instruction through ESI, EDI and ECX in their homes, as the host's: with
        // based addressing, through those registers plus the base. The flat segments only.
        std::optional<HostInstruction> stringForm(const DecodedInstruction& decoded, bool based)
        {
            const ZydisDecodedInstruction& instruction = decoded.Instruction;
            const auto form = std::ranges::find(StringFormTable, instruction.mnemonic, &StringForm::Mnemonic);
            if (form == std::end(StringFormTable) || instruction.address_width != 32)
            {
                return std::nullopt;
            }
            for (std::uint8_t i = 0; i < instruction.operand_count; i++)
            {
                const ZydisDecodedOperand& operand = decoded.Operands[i];
                if (operand.type == ZYDIS_OPERAND_TYPE_MEMORY && (operand.mem.segment == ZYDIS_REGISTER_FS || operand.mem.segment == ZYDIS_REGISTER_GS))
                {
                    return std::nullopt;
                }
            }
            const std::uint32_t size = instruction.operand_width / 8;
            HostInstruction host;
            host.Id = form->Id;
            host.Repeated = (instruction.attributes & (ZYDIS_ATTRIB_HAS_REP | ZYDIS_ATTRIB_HAS_REPE | ZYDIS_ATTRIB_HAS_REPNE)) != 0;
            if ((instruction.attributes & ZYDIS_ATTRIB_HAS_REPNE) != 0)
            {
                host.Options = InstOptions::kX86_Repne;
            }
            else if (host.Repeated)
            {
                host.Options = InstOptions::kX86_Rep;
            }
            host.Stores = form->Stores;
            host.ElementSize = size;
            host.Next = decoded.next();
            for (const StringOperand which : { form->First, form->Second })
            {
                HostOperand& operand = host.Operands[host.Count++];
                if (which == StringOperand::Accumulator)
                {
                    operand.Fixed = AccumulatorTable[size];
                    host.HomeReads |= form->Loads ? 0 : bitOf(slots::EAX);
                    host.HomeWrites |= form->Loads ? bitOf(slots::EAX) : 0;
                    continue;
                }
                const std::uint32_t slot = which == StringOperand::Source ? slots::ESI : slots::EDI;
                const x86::Gp reg = x86::gpd(slot);
                operand.Fixed = x86::ptr(based ? reg.r64() : reg, 0, size);
                host.HomeReads |= bitOf(slot);
                host.HomeWrites |= bitOf(slot);
                host.Rebased |= bitOf(slot);
            }
            if (host.Repeated)
            {
                host.HomeReads |= bitOf(slots::ECX);
                host.HomeWrites |= bitOf(slots::ECX);
            }
            const ZydisAccessedFlags* flags = instruction.cpu_flags;
            host.FlagsWritten = flags != nullptr ? slotsOf(flags->modified | flags->set_0 | flags->set_1 | flags->undefined) : 0;
            BaseInst checked(host.Id, host.Options);
            if (host.Repeated)
            {
                checked = BaseInst(host.Id, host.Options, based ? x86::rcx : x86::ecx);
            }
            const std::array<Operand, 2> operands = { host.Operands[0].Fixed, host.Operands[1].Fixed };
            if (InstAPI::validate(Arch::kX64, checked, operands.data(), operands.size()) != asmjit::Error::kOk)
            {
                return std::nullopt;
            }
            return host;
        }

        // A general register the instruction names: its slot and width. EAX to EDI, their
        // low words and AL to BL.
        bool titleRegister(ZydisRegister reg, HostOperand& operand)
        {
            const auto id = static_cast<std::uint32_t>(ZydisRegisterGetId(reg));
            const ZydisRegisterClass kind = ZydisRegisterGetClass(reg);
            constexpr std::pair<ZydisRegisterClass, std::uint8_t> WidthTable[] = { { ZYDIS_REGCLASS_GPR32, 32 }, { ZYDIS_REGCLASS_GPR16, 16 }, { ZYDIS_REGCLASS_GPR8, 8 } };
            const auto width = std::ranges::find(WidthTable, kind, &std::pair<ZydisRegisterClass, std::uint8_t>::first);
            if (width == std::end(WidthTable) || (kind == ZYDIS_REGCLASS_GPR8 && id >= 4))
            {
                return false;
            }
            operand.What = HostOperand::Kind::TitleRegister;
            operand.Slot = static_cast<std::uint8_t>(id);
            operand.Width = width->second;
            return true;
        }

        // A memory operand through the flat segments, of 32-bit general registers.
        bool titleMemory(const ZydisDecodedOperand& decoded, HostOperand& operand)
        {
            const auto& memory = decoded.mem;
            if (memory.type != ZYDIS_MEMOP_TYPE_MEM || memory.segment == ZYDIS_REGISTER_FS || memory.segment == ZYDIS_REGISTER_GS)
            {
                return false;
            }
            const auto slotOf = [](ZydisRegister reg) -> std::optional<std::uint8_t>
            {
                if (reg == ZYDIS_REGISTER_NONE)
                {
                    return NoSlot;
                }
                if (ZydisRegisterGetClass(reg) != ZYDIS_REGCLASS_GPR32)
                {
                    return std::nullopt;
                }
                return static_cast<std::uint8_t>(ZydisRegisterGetId(reg));
            };
            const std::optional<std::uint8_t> base = slotOf(memory.base);
            const std::optional<std::uint8_t> index = slotOf(memory.index);
            if (!base || !index || decoded.size == 0)
            {
                return false;
            }
            operand.What = HostOperand::Kind::Memory;
            operand.Base = *base;
            operand.Index = *index;
            operand.Shift = static_cast<std::uint8_t>(memory.scale > 1 ? std::countr_zero(memory.scale) : 0);
            operand.Displacement = static_cast<std::uint32_t>(memory.disp.value);
            operand.Size = decoded.size / 8;
            return true;
        }

        // Whether reg is x87, MMX or SSE state the host's registers hold: XMM0 to XMM7, the
        // i386's.
        bool isStateRegister(ZydisRegister reg)
        {
            const ZydisRegisterClass kind = ZydisRegisterGetClass(reg);
            return kind == ZYDIS_REGCLASS_X87 || kind == ZYDIS_REGCLASS_MMX || (kind == ZYDIS_REGCLASS_XMM && ZydisRegisterGetId(reg) < 8);
        }

        // The host's general registers as Zydis names them, by size and number: the byte
        // registers from AL, SPL and R8B on.
        ZydisRegister hostRegister(const x86::Gp& reg)
        {
            constexpr std::array<ZydisRegister, 9> FirstTable = { ZYDIS_REGISTER_NONE, ZYDIS_REGISTER_NONE, ZYDIS_REGISTER_AX, ZYDIS_REGISTER_NONE, ZYDIS_REGISTER_EAX, ZYDIS_REGISTER_NONE, ZYDIS_REGISTER_NONE, ZYDIS_REGISTER_NONE, ZYDIS_REGISTER_RAX };
            const std::uint32_t id = reg.id();
            if (reg.size() != 1)
            {
                return static_cast<ZydisRegister>(FirstTable[reg.size()] + id);
            }
            if (id < 4)
            {
                return static_cast<ZydisRegister>(ZYDIS_REGISTER_AL + id);
            }
            return static_cast<ZydisRegister>(id < 8 ? ZYDIS_REGISTER_SPL + (id - 4) : ZYDIS_REGISTER_R8B + (id - 8));
        }

        bool isGPR64(ZydisRegister reg)
        {
            return ZydisRegisterGetClass(reg) == ZYDIS_REGCLASS_GPR64;
        }

        // decoded as a 64-bit mode request, its visible general registers and memory
        // operands those in operands, where they are such.
        bool hostRequest(const DecodedInstruction& decoded, std::span<const Operand> operands, ZydisEncoderRequest& request)
        {
            const ZydisDecodedInstruction& instruction = decoded.Instruction;
            if (!ZYAN_SUCCESS(ZydisEncoderDecodedInstructionToEncoderRequest(&instruction, decoded.Operands.data(), instruction.operand_count_visible, &request)))
            {
                return false;
            }
            request.machine_mode = ZYDIS_MACHINE_MODE_LONG_64;
            request.prefixes &= ~(ZYDIS_ATTRIB_HAS_SEGMENT_CS | ZYDIS_ATTRIB_HAS_SEGMENT_SS | ZYDIS_ATTRIB_HAS_SEGMENT_DS | ZYDIS_ATTRIB_HAS_SEGMENT_ES);
            request.address_size_hint = ZYDIS_ADDRESS_SIZE_HINT_NONE;
            for (std::size_t i = 0; i < operands.size() && i < request.operand_count; i++)
            {
                ZydisEncoderOperand& operand = request.operands[i];
                const Operand& host = operands[i];
                if (host.is_reg() && host.as<Reg>().is_gp() && operand.type == ZYDIS_OPERAND_TYPE_REGISTER)
                {
                    operand.reg.value = hostRegister(host.as<x86::Gp>());
                }
                else if (host.is_mem() && operand.type == ZYDIS_OPERAND_TYPE_MEMORY)
                {
                    const x86::Mem& memory = host.as<x86::Mem>();
                    const auto gp = [](RegType type, std::uint32_t id)
                    {
                        return hostRegister(type == RegType::kGp64 ? x86::Gp::make_r64(id) : x86::Gp::make_r32(id));
                    };
                    operand.mem.base = memory.has_base_reg() ? gp(memory.base_type(), memory.base_id()) : ZYDIS_REGISTER_NONE;
                    operand.mem.index = memory.has_index_reg() ? gp(memory.index_type(), memory.index_id()) : ZYDIS_REGISTER_NONE;
                    operand.mem.scale = memory.has_index_reg() ? static_cast<ZyanU8>(1u << memory.shift()) : 0;
                    operand.mem.displacement = memory.offset();
                    const bool wide = isGPR64(operand.mem.base) || isGPR64(operand.mem.index);
                    request.address_size_hint = wide ? ZYDIS_ADDRESS_SIZE_HINT_64 : ZYDIS_ADDRESS_SIZE_HINT_32;
                }
            }
            return true;
        }

        bool encode(const DecodedInstruction& decoded, std::span<const Operand> operands, std::array<std::uint8_t, ZYDIS_MAX_INSTRUCTION_LENGTH>& bytes, ZyanUSize& length)
        {
            ZydisEncoderRequest request{};
            length = bytes.size();
            return hostRequest(decoded, operands, request) && ZYAN_SUCCESS(ZydisEncoderEncodeInstruction(&request, bytes.data(), &length));
        }

        // What an operand is, to check that the instruction encodes with any register the
        // block's code may have: R8's, which need REX, for the title's registers, and
        // memory through R12 and R8.
        Operand sample(const HostOperand& operand)
        {
            constexpr std::array<x86::Gp, 5> SampleTable = { x86::Gp{}, x86::r8b, x86::r8w, x86::Gp{}, x86::r8d };
            if (operand.What == HostOperand::Kind::TitleRegister)
            {
                return SampleTable[operand.Width / 8];
            }
            if (operand.What == HostOperand::Kind::Memory)
            {
                return x86::ptr(x86::r12, x86::r8, 0, 0x12345, operand.Size);
            }
            return operand.Fixed;
        }

        bool encodes(const DecodedInstruction& decoded, const HostInstruction& host)
        {
            std::array<Operand, 4> operands{};
            for (std::uint32_t i = 0; i < host.Count; i++)
            {
                operands[i] = sample(host.Operands[i]);
            }
            std::array<std::uint8_t, ZYDIS_MAX_INSTRUCTION_LENGTH> bytes;
            ZyanUSize length = 0;
            return encode(decoded, std::span(operands.data(), host.Count), bytes, length);
        }

        // An x87, MMX or SSE instruction, as its own encoding with the block's registers and
        // memory.
        std::optional<HostInstruction> stateForm(const DecodedInstruction& decoded)
        {
            const ZydisDecodedInstruction& instruction = decoded.Instruction;
            if (std::ranges::find(HostedSetTable, instruction.meta.isa_ext) == std::end(HostedSetTable) || instruction.meta.branch_type != ZYDIS_BRANCH_TYPE_NONE || instruction.operand_count_visible > 4)
            {
                return std::nullopt;
            }
            HostInstruction host;
            for (std::uint8_t i = 0; i < instruction.operand_count; i++)
            {
                const ZydisDecodedOperand& decodedOperand = decoded.Operands[i];
                const bool visible = i < instruction.operand_count_visible;
                const bool reads = (decodedOperand.actions & ZYDIS_OPERAND_ACTION_MASK_READ) != 0;
                const bool writes = (decodedOperand.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE) != 0;
                const bool reg = decodedOperand.type == ZYDIS_OPERAND_TYPE_REGISTER;
                if (!visible)
                {
                    // Its x87 stack, control and status, and MXCSR, which stay the host's,
                    // and the flags, which its cpu flags name.
                    const bool held = reg && (isStateRegister(decodedOperand.reg.value) || ZydisRegisterGetClass(decodedOperand.reg.value) == ZYDIS_REGCLASS_FLAGS || std::ranges::find(ImplicitTable, decodedOperand.reg.value) != std::end(ImplicitTable));
                    if (!held)
                    {
                        return std::nullopt;
                    }
                    continue;
                }
                HostOperand& operand = host.Operands[host.Count++];
                operand.Reads = reads;
                operand.Writes = writes;
                bool taken = decodedOperand.type == ZYDIS_OPERAND_TYPE_IMMEDIATE || (reg && isStateRegister(decodedOperand.reg.value));
                if (reg && !taken)
                {
                    taken = titleRegister(decodedOperand.reg.value, operand) && !(writes && operand.Slot == slots::ESP);
                }
                else if (decodedOperand.type == ZYDIS_OPERAND_TYPE_MEMORY)
                {
                    taken = titleMemory(decodedOperand, operand);
                }
                if (!taken)
                {
                    return std::nullopt;
                }
            }
            if (const ZydisAccessedFlags* flags = instruction.cpu_flags)
            {
                const ZydisAccessedFlagsMask written = flags->modified | flags->set_0 | flags->set_1 | flags->undefined;
                if (((flags->tested | written) & ~StatusFlags) != 0)
                {
                    return std::nullopt;
                }
                host.FlagsRead = slotsOf(flags->tested);
                host.FlagsWritten = slotsOf(written);
            }
            host.Next = decoded.next();
            if (encodes(decoded, host))
            {
                return host;
            }
            // One that takes only the accumulator, as FNSTSW AX: EAX in its home.
            for (std::uint32_t i = 0; i < host.Count; i++)
            {
                HostOperand& operand = host.Operands[i];
                if (operand.What != HostOperand::Kind::TitleRegister || operand.Slot != slots::EAX)
                {
                    continue;
                }
                operand.What = HostOperand::Kind::Fixed;
                host.HomeReads |= operand.Reads || operand.Width < 32 ? bitOf(slots::EAX) : 0;
                host.HomeWrites |= operand.Writes ? bitOf(slots::EAX) : 0;
            }
            if (!encodes(decoded, host))
            {
                return std::nullopt;
            }
            return host;
        }
    }

    std::optional<lower::amd64::HostInstruction> hostForm(const DecodedInstruction& decoded, bool based)
    {
        if (decoded.Instruction.meta.category == ZYDIS_CATEGORY_STRINGOP)
        {
            return stringForm(decoded, based);
        }
        return stateForm(decoded);
    }

    bool encodeHosted(const DecodedInstruction& decoded, std::span<const Operand> operands, x86::Assembler& assembler)
    {
        std::array<std::uint8_t, ZYDIS_MAX_INSTRUCTION_LENGTH> bytes;
        ZyanUSize length = 0;
        if (!encode(decoded, operands, bytes, length))
        {
            return false;
        }
        assembler.embed(bytes.data(), length);
        return true;
    }
}

#pragma once

#include <Zydis/Zydis.h>
#include <asmjit/x86.h>

#include <cstddef>
#include <cstdint>

// Where amd64 translated code keeps the guest's state, which the translation's parts share.
//
// The guest's registers are in the host's 32-bit registers, but for ESP, which is in R9.
// 32-bit operations zero-extend, and stack operations move 4 bytes. R15 holds the
// ThreadContext; R10 and R8 are what stores mark the pages they write with, see
// amd64/WriteMarks.hpp; R11, R13, R14 and XMM8 to XMM11 are scratch, and XMM12 to XMM15
// hold Magnum's stashes within a block. RSP is the host's: a guest call is a host call
// too, and a return a host return, see ExecutionStubTable.
//
// With identity addressing, memory operands use 32-bit address size, and R12 is scratch
// too. With based addressing, R12 holds the guest's base, R9 is the guest's ESP plus the
// base, and memory operands add the base to the guest's 32-bit address: see
// BlockBuilder::rebase.
namespace bjit::amd64translation
{
    namespace x86 = asmjit::x86;

    constexpr x86::Gp ContextRegister = x86::r15;
    constexpr ZydisRegister ScratchRegister = ZYDIS_REGISTER_R14D;
    constexpr ZydisRegister AddressRegister = ZYDIS_REGISTER_R13D;
    // With based addressing.
    constexpr ZydisRegister BaseRegister = ZYDIS_REGISTER_R12;
    // A displacement this short off a register is taken as a field of what the register
    // points to, never as an address the register offsets, so that adding them does not
    // wrap around 4 GB. Guest addresses are all above it.
    constexpr std::int64_t ShortDisplacement = 0x10000;

    inline x86::Mem contextField(std::size_t offset)
    {
        return x86::dword_ptr(ContextRegister, static_cast<std::int32_t>(offset));
    }

    inline bool isGPR32(ZydisRegister reg)
    {
        return reg >= ZYDIS_REGISTER_EAX && reg <= ZYDIS_REGISTER_EDI;
    }

    inline ZydisRegister widened(ZydisRegister reg)
    {
        return ZydisRegisterGetLargestEnclosing(ZYDIS_MACHINE_MODE_LONG_64, reg);
    }

    inline bool isGPR64(ZydisRegister reg)
    {
        return ZydisRegisterGetClass(reg) == ZYDIS_REGCLASS_GPR64;
    }

    inline bool isHighByte(ZydisRegister reg)
    {
        return reg == ZYDIS_REGISTER_AH || reg == ZYDIS_REGISTER_CH || reg == ZYDIS_REGISTER_DH || reg == ZYDIS_REGISTER_BH;
    }

    inline bool isExtended(ZydisRegister reg)
    {
        return reg >= ZYDIS_REGISTER_R8 && reg <= ZYDIS_REGISTER_R15;
    }

    // Whether the stack pointer is written in any of its sizes.
    inline bool writesStackPointer(const ZydisDecodedOperand& operand)
    {
        return operand.type == ZYDIS_OPERAND_TYPE_REGISTER && (operand.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE) != 0 && widened(operand.reg.value) == ZYDIS_REGISTER_RSP;
    }

    // The host register a guest register is in: its own, but ESP's, which is R9's low
    // half.
    inline x86::Gp hostGPR32(ZydisRegister reg)
    {
        return reg == ZYDIS_REGISTER_ESP ? x86::r9d : x86::gpd(static_cast<std::uint32_t>(reg - ZYDIS_REGISTER_EAX));
    }

    // The host register a guest XMM register is in: its own.
    inline x86::Vec guestXMM(ZydisRegister reg)
    {
        return x86::xmm(static_cast<std::uint32_t>(reg - ZYDIS_REGISTER_XMM0));
    }
}

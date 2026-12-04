#pragma once

#include <bjit/Memory.hpp>

#include <cstdint>
#include <string>

namespace bjit
{
    enum class StopReason : std::uint32_t
    {
        None,
        // The CPU raised an exception in translated code; FaultKind says which.
        Fault,
        // The instruction at EIP has no translation yet.
        UnsupportedInstruction,
        UndecodableInstruction,
        // Control reached a kernel export, which bJIT does not implement yet.
        KernelCall,
        // Control reached an address outside the title's loaded code.
        InvalidTarget,
        // The thread returned from its start routine.
        ThreadExit
    };

    enum class FaultKind : std::uint32_t
    {
        AccessViolation,
        IllegalInstruction,
        Arithmetic
    };

    // The title's registers at the point execution stopped.
    struct RegisterState
    {
        std::uint32_t EAX;
        std::uint32_t ECX;
        std::uint32_t EDX;
        std::uint32_t EBX;
        std::uint32_t ESP;
        std::uint32_t EBP;
        std::uint32_t ESI;
        std::uint32_t EDI;
        Address EIP;
        std::uint32_t EFLAGS;
    };

    struct StopInfo
    {
        StopReason Reason;
        RegisterState Registers;
        FaultKind Fault;
        // The address an access violation touched.
        Address FaultAddress;
        std::uint32_t KernelOrdinal;
        // The instruction at EIP, disassembled, when it is readable.
        std::string Instruction;
    };
}

#pragma once

#include <asmjit/x86.h>

#include <cstdint>
#include <span>

/// How generated code calls the host's C functions: the platform's calling convention, in
/// posix/HostCall.cpp (System V) and windows/HostCall.cpp (Microsoft x64).
namespace bjit::execute::amd64
{
    /// @param index The argument's index: 0 or 1.
    /// @return The register the convention passes that integer argument in.
    asmjit::x86::Gp GetHostArgument(std::uint32_t index) noexcept;

    /// Emits a call of a host function with its arguments in GetHostArgument's registers and
    /// RSP 16-byte aligned, reserving and releasing what the convention has the caller
    /// reserve for the callee.
    ///
    /// @param assembler Where the call is emitted.
    /// @param function The register that holds the function's address.
    void CallHost(asmjit::x86::Assembler& assembler, const asmjit::x86::Gp& function);

    /// @return The host ABI's callee-saved general registers apart from RSP.
    std::span<const asmjit::x86::Gp> GetSavedRegisters() noexcept;

    /// @return The first XMM register the callee keeps through XMM15, or 16 for none.
    std::uint32_t GetFirstSavedXMM() noexcept;
}

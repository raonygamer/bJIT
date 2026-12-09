#pragma once

#include <asmjit/x86.h>

#include <cstdint>
#include <span>

// How generated code calls the host's C functions: the platform's calling convention, in
// posix/HostCall.cpp (System V) and windows/HostCall.cpp (Microsoft x64).
namespace bjit::amd64
{
    // The register the convention passes integer argument index in; index is 0 or 1.
    asmjit::x86::Gp hostArgument(std::uint32_t index) noexcept;

    // Calls the function in function with its arguments in hostArgument's registers and
    // RSP 16-byte aligned, reserving and releasing what the convention has the caller
    // reserve for the callee.
    void callHost(asmjit::x86::Assembler& assembler, const asmjit::x86::Gp& function);

    // The general registers and the XMM registers, by their numbers, that a function of
    // the convention's may change: what its caller cannot expect to find after the call.
    std::span<const std::uint8_t> hostClobberedGeneral() noexcept;
    std::span<const std::uint8_t> hostClobberedVector() noexcept;
}

#include "execute/amd64/HostCall.hpp"

// System V: arguments in RDI and RSI, no space reserved for the callee.
namespace bjit::execute::amd64
{
    using namespace asmjit;

    asmjit::x86::Gp GetHostArgument(std::uint32_t index) noexcept
    {
        return index == 0 ? x86::rdi : x86::rsi;
    }

    void CallHost(asmjit::x86::Assembler& assembler, const asmjit::x86::Gp& function)
    {
        assembler.call(function);
    }

    std::span<const x86::Gp> GetSavedRegisters() noexcept
    {
        static constexpr x86::Gp Saved[] = { x86::rbx, x86::rbp, x86::r12, x86::r13, x86::r14, x86::r15 };
        return Saved;
    }

    std::uint32_t GetFirstSavedXMM() noexcept
    {
        return 16;
    }
}

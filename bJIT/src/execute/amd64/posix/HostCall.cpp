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

    bool AreUpperXMMPreserved() noexcept
    {
        return false;
    }
}

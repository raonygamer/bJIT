#include "execute/amd64/HostCall.hpp"

// System V: arguments in RDI and RSI, no space reserved for the callee.
namespace bjit::amd64
{
    using namespace asmjit;

    x86::Gp hostArgument(std::uint32_t index) noexcept
    {
        return index == 0 ? x86::rdi : x86::rsi;
    }

    void callHost(x86::Assembler& assembler, const x86::Gp& function)
    {
        assembler.call(function);
    }
}

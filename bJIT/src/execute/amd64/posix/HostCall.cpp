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

    namespace
    {
        // All but RBX, RSP, RBP and R12 to R15, and every XMM register.
        constexpr std::uint8_t s_ClobberedGeneral[] = { 0, 1, 2, 6, 7, 8, 9, 10, 11 };
        constexpr std::uint8_t s_ClobberedVector[] = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15 };
    }

    std::span<const std::uint8_t> hostClobberedGeneral() noexcept
    {
        return s_ClobberedGeneral;
    }

    std::span<const std::uint8_t> hostClobberedVector() noexcept
    {
        return s_ClobberedVector;
    }
}

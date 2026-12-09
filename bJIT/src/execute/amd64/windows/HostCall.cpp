#include "execute/amd64/HostCall.hpp"

// Microsoft x64: arguments in RCX and RDX, and 32 bytes of shadow space the caller
// reserves for the callee's.
namespace bjit::amd64
{
    using namespace asmjit;

    namespace
    {
        constexpr std::int32_t s_ShadowSpace = 32;
        // RAX, RCX, RDX and R8 to R11, and XMM0 to XMM5.
        constexpr std::uint8_t s_ClobberedGeneral[] = { 0, 1, 2, 8, 9, 10, 11 };
        constexpr std::uint8_t s_ClobberedVector[] = { 0, 1, 2, 3, 4, 5 };
    }

    std::span<const std::uint8_t> hostClobberedGeneral() noexcept
    {
        return s_ClobberedGeneral;
    }

    std::span<const std::uint8_t> hostClobberedVector() noexcept
    {
        return s_ClobberedVector;
    }

    x86::Gp hostArgument(std::uint32_t index) noexcept
    {
        return index == 0 ? x86::rcx : x86::rdx;
    }

    void callHost(x86::Assembler& assembler, const x86::Gp& function)
    {
        assembler.sub(x86::rsp, s_ShadowSpace);
        assembler.call(function);
        assembler.add(x86::rsp, s_ShadowSpace);
    }
}

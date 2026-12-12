#include "execute/amd64/HostCall.hpp"

// Microsoft x64: arguments in RCX and RDX, and 32 bytes of shadow space the caller
// reserves for the callee's.
namespace bjit::amd64
{
    using namespace asmjit;

    namespace
    {
        constexpr std::int32_t s_ShadowSpace = 32;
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

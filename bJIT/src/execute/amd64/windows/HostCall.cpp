#include "execute/amd64/HostCall.hpp"

// Microsoft x64: arguments in RCX and RDX, and 32 bytes of shadow space the caller
// reserves for the callee's.
namespace bjit::execute::amd64
{
    using namespace asmjit;

    namespace
    {
        /// The shadow space the caller reserves for the callee, in bytes.
        constexpr std::int32_t ShadowSpace = 32;
    }

    asmjit::x86::Gp GetHostArgument(std::uint32_t index) noexcept
    {
        return index == 0 ? x86::rcx : x86::rdx;
    }

    void CallHost(asmjit::x86::Assembler& assembler, const asmjit::x86::Gp& function)
    {
        assembler.sub(x86::rsp, ShadowSpace);
        assembler.call(function);
        assembler.add(x86::rsp, ShadowSpace);
    }

    std::span<const x86::Gp> GetSavedRegisters() noexcept
    {
        static constexpr x86::Gp Saved[] = { x86::rbx, x86::rbp, x86::rsi, x86::rdi, x86::r12, x86::r13, x86::r14, x86::r15 };
        return Saved;
    }

    std::uint32_t GetFirstSavedXMM() noexcept
    {
        return 6;
    }
}

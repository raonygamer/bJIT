#include <bjit/Recompiler.hpp>

#include <Zydis/Zydis.h>
#include <asmjit/core.h>

#include <stdexcept>

namespace bjit
{
    namespace
    {
        // Above the title's low image and RAM addresses, below the Xbox physical memory window.
        constexpr asmjit::VirtMem::AddressRange s_CodeRange{ 0x10000000, 0x80000000 };

        // Translated code is i386 in every build, so it must be reachable with 32-bit addresses.
        asmjit::JitAllocator::CreateParams codeAllocatorParams() noexcept
        {
            asmjit::JitAllocator::CreateParams params;
            params.options = asmjit::JitAllocatorOptions::kStrictAddressRange;
            params.address_range = s_CodeRange;
            return params;
        }
    }

    struct Recompiler::State
    {
        ZydisDecoder Decoder{};
        asmjit::JitAllocator::CreateParams AllocatorParams = codeAllocatorParams();
        asmjit::JitRuntime Runtime{ &AllocatorParams };
    };

    std::string_view version() noexcept
    {
        return BJIT_VERSION;
    }

    Recompiler::Recompiler() :
        m_State(std::make_unique<State>())
    {
        if (!ZYAN_SUCCESS(ZydisDecoderInit(&m_State->Decoder, ZYDIS_MACHINE_MODE_LEGACY_32, ZYDIS_STACK_WIDTH_32)))
        {
            throw std::runtime_error("failed to initialize the x86 decoder");
        }
    }

    Recompiler::~Recompiler() = default;
    Recompiler::Recompiler(Recompiler&&) noexcept = default;
    Recompiler& Recompiler::operator=(Recompiler&&) noexcept = default;
}

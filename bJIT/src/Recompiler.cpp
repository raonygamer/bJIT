#include <bjit/Recompiler.hpp>

#include <Zydis/Zydis.h>
#include <asmjit/core.h>

#include <stdexcept>

namespace bjit
{
    namespace
    {
        // Translated code is i386, so it executes below 4 GB. Its location is independent of the
        // title's code addresses, which dispatch maps to it, but must avoid every address the title
        // may use as is: its image and user memory below 0x80000000, the physical memory windows at
        // 0x80000000 (up to 128 MB on development kits) and 0xF0000000, and the hardware registers
        // from 0xFD000000. The gap between the windows is unused on the Xbox.
        constexpr asmjit::VirtMem::AddressRange s_CodeRange{ 0x90000000, 0xF0000000 };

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
            throw std::runtime_error("failed to initialize the i386 decoder");
        }
    }

    Recompiler::~Recompiler() = default;
    Recompiler::Recompiler(Recompiler&&) noexcept = default;
    Recompiler& Recompiler::operator=(Recompiler&&) noexcept = default;
}

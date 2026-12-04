#include <bjit/Recompiler.hpp>

#include <Zydis/Zydis.h>
#include <asmjit/core.h>

#include <cstdint>
#include <stdexcept>

namespace bjit
{
    namespace
    {
        // Where translated code lives is independent of the title's code addresses, which dispatch
        // maps to it. Only the CPU constrains it: i386 code executes below 4 GB. Memory the title
        // owns at fixed addresses is reserved beforehand, so the allocator places code around it.
        asmjit::JitAllocator::CreateParams codeAllocatorParams() noexcept
        {
            asmjit::JitAllocator::CreateParams params;
            if constexpr (sizeof(void*) > 4)
            {
                params.options = asmjit::JitAllocatorOptions::kStrictAddressRange;
                params.address_range = { 0x10000, uintptr_t(0x100000000) };
            }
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

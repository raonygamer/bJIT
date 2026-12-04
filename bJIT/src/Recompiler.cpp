#include <bjit/Recompiler.hpp>

#include <Zydis/Zydis.h>
#include <asmjit/core.h>

#include <stdexcept>

namespace bjit
{
    struct Recompiler::State
    {
        ZydisDecoder Decoder{};
        asmjit::JitRuntime Runtime;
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

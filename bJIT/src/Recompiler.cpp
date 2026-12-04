#include <bjit/Recompiler.hpp>

#include "execute/Dispatcher.hpp"
#include "execute/ExecutionStubs.hpp"
#include "execute/FaultHandler.hpp"
#include "execute/TitleThread.hpp"
#include "translate/CodeCache.hpp"
#include "translate/Translator.hpp"
#include "xbe/ImageMapping.hpp"

#include <Zydis/Zydis.h>
#include <asmjit/core.h>

#include <cstdint>
#include <optional>
#include <stdexcept>

namespace bjit
{
    namespace
    {
        constexpr std::uint64_t s_TitleSpaceEnd = 0x100000000;
        // Leaves room for bJIT's own code around the anchor within rel32 reach.
        constexpr std::uint64_t s_CodeReach = 0x60000000;

        // Translated code is x86-64, so it may live anywhere except where the title expects its
        // own memory: everything below 4 GB is the title's. Within that constraint it is placed
        // near bJIT's helpers so it can call them directly. In a process that loads bJIT below
        // 4 GB the range is still kept above it, and calls go through absolute addresses.
        asmjit::JitAllocator::CreateParams codeAllocatorParams() noexcept
        {
            const auto anchor = reinterpret_cast<std::uintptr_t>(&codeAllocatorParams);
            const std::uint64_t start = anchor > s_TitleSpaceEnd + s_CodeReach ? anchor - s_CodeReach : s_TitleSpaceEnd;
            const std::uint64_t end = anchor + s_CodeReach > start + s_CodeReach ? anchor + s_CodeReach : start + 2 * s_CodeReach;

            asmjit::JitAllocator::CreateParams params;
            params.options = asmjit::JitAllocatorOptions::kStrictAddressRange;
            params.address_range = { static_cast<std::uintptr_t>(start), static_cast<std::uintptr_t>(end) };
            return params;
        }
    }

    struct Recompiler::State
    {
        ZydisDecoder Decoder{};
        asmjit::JitAllocator::CreateParams AllocatorParams = codeAllocatorParams();
        asmjit::JitRuntime Runtime{ &AllocatorParams };
        // Declared before the mapping, which refers to it.
        std::optional<XBEImage> Image;
        std::optional<ImageMapping> Mapping;
        std::optional<ExecutionStubs> Stubs;
        CodeCache Cache;
        std::optional<Translator> BlockTranslator;
        // Kept after it stops, so that its memory stays inspectable.
        std::optional<TitleThread> MainThread;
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

    Result<void> Recompiler::loadXBE(const std::filesystem::path& path)
    {
        if (m_State->Image)
        {
            return fail(ErrorCode::AlreadyLoaded, "an image is already loaded");
        }
        auto image = XBEImage::open(path);
        if (!image)
        {
            return std::unexpected(std::move(image.error()));
        }
        return loadXBE(std::move(*image));
    }

    Result<void> Recompiler::loadXBE(XBEImage image)
    {
        if (m_State->Image)
        {
            return fail(ErrorCode::AlreadyLoaded, "an image is already loaded");
        }
        const XBEImage& loaded = m_State->Image.emplace(std::move(image));
        auto mapping = ImageMapping::map(loaded);
        if (!mapping)
        {
            m_State->Image.reset();
            return std::unexpected(std::move(mapping.error()));
        }
        m_State->Mapping.emplace(std::move(*mapping));
        return {};
    }

    Result<StopInfo> Recompiler::run()
    {
        State& state = *m_State;
        if (!state.Image)
        {
            return fail(ErrorCode::InvalidImage, "no image is loaded");
        }
        if (!state.Stubs)
        {
            auto stubs = ExecutionStubs::create(state.Runtime);
            if (!stubs)
            {
                return std::unexpected(std::move(stubs.error()));
            }
            state.Stubs.emplace(*stubs);
            state.BlockTranslator.emplace(state.Decoder, state.Runtime, *state.Mapping, state.Stubs->exitAddress());
        }

        const XBEImage& image = *state.Image;
        state.MainThread.reset();
        auto thread = TitleThread::create(image.entryPoint(), image.stackCommit(), image.baseAddress() + image.imageSize());
        if (!thread)
        {
            return std::unexpected(std::move(thread.error()));
        }
        state.MainThread.emplace(std::move(*thread));
        auto faultHandler = FaultHandler::install(state.Cache, state.Stubs->exitAddress());
        if (!faultHandler)
        {
            return std::unexpected(std::move(faultHandler.error()));
        }
        Dispatcher dispatcher(*state.BlockTranslator, state.Cache, *state.Stubs);
        return dispatcher.run(state.MainThread->context());
    }

    const XBEImage* Recompiler::image() const noexcept
    {
        return m_State->Image ? &*m_State->Image : nullptr;
    }
}

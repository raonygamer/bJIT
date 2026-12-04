#include "Check.hpp"
#include "SyntheticXBE.hpp"

#include <bjit/Recompiler.hpp>

#include <cstring>

namespace bjit::tests
{
    namespace
    {
        const TestCase s_Load("Recompiler maps an image at its own addresses", []
        {
            auto image = XBEImage::parse(SyntheticXBE::build());
            BJIT_CHECK(image);
            Recompiler recompiler;
            auto result = recompiler.loadXBE(std::move(*image));
            BJIT_CHECK(result);
            if (!result)
            {
                return;
            }
            BJIT_CHECK(recompiler.image() && recompiler.image()->entryPoint() == SyntheticXBE::TextAddress);
            // Loading decides the addressing; based addressing puts title memory 4 GB-aligned.
            BJIT_CHECK(titleAddressing() != TitleAddressing::Automatic);
            if (titleAddressing() == TitleAddressing::Based)
            {
                BJIT_CHECK(TitleSpace::base() != 0 && TitleSpace::base() % (std::uint64_t{ 1 } << 32) == 0);
            }
            else
            {
                BJIT_CHECK(TitleSpace::base() == 0);
            }
            // The headers are mapped at the base address, as titles expect.
            BJIT_CHECK(std::memcmp(toPointer<void>(SyntheticXBE::BaseAddress), "XBEH", 4) == 0);
            BJIT_CHECK(load<std::uint32_t>(SyntheticXBE::BaseAddress + 0x104) == SyntheticXBE::BaseAddress);
            BJIT_CHECK(load<std::uint8_t>(SyntheticXBE::TextAddress + 0x1F) == 0xC0);
            // .data shares a page with .text and keeps its file data, then zero fill.
            BJIT_CHECK(load<std::uint32_t>(SyntheticXBE::KernelThunkAddress) == 0x80000001);
            BJIT_CHECK(load<std::uint8_t>(SyntheticXBE::DataAddress + 0x3F) == 0xC1);
            BJIT_CHECK(load<std::uint8_t>(SyntheticXBE::DataAddress + 0x40) == 0);
            BJIT_CHECK(load<std::uint8_t>(SyntheticXBE::DataAddress + SyntheticXBE::DataVirtualSize - 1) == 0);
            store<std::uint32_t>(SyntheticXBE::DataAddress + 0x100, 0xDEADBEEF);
            BJIT_CHECK(toPointer<std::uint32_t>(SyntheticXBE::DataAddress + 0x100)[0] == 0xDEADBEEF);

            BJIT_CHECK(recompiler.loadXBE(XBEImage::parse(SyntheticXBE::build()).value()).error().Code == ErrorCode::AlreadyLoaded);
        });

        const TestCase s_Exclusive("Only one Recompiler holds the title's addresses at a time", []
        {
            Recompiler first;
            BJIT_CHECK(first.loadXBE(XBEImage::parse(SyntheticXBE::build()).value()));
            Recompiler second;
            auto result = second.loadXBE(XBEImage::parse(SyntheticXBE::build()).value());
            BJIT_CHECK(!result && result.error().Code == ErrorCode::AddressInUse);
            BJIT_CHECK(second.image() == nullptr);
        });

        const TestCase s_Release("Destroying a Recompiler releases the title's addresses", []
        {
            {
                Recompiler first;
                BJIT_CHECK(first.loadXBE(XBEImage::parse(SyntheticXBE::build()).value()));
            }
            Recompiler second;
            BJIT_CHECK(second.loadXBE(XBEImage::parse(SyntheticXBE::build()).value()));
        });
    }
}

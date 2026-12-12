#include "Check.hpp"
#include "SyntheticXBE.hpp"

#include <bjit/xbe/XBEImage.hpp>

namespace bjit::tests
{
    namespace
    {
        const TestCase s_Parse("XBEImage parses headers, sections, imports and TLS", []
        {
            auto image = XBEImage::parse(SyntheticXBE::build());
            BJIT_CHECK(image);
            if (!image)
            {
                return;
            }
            BJIT_CHECK(image->kind() == XBEKind::Retail);
            BJIT_CHECK(image->baseAddress() == SyntheticXBE::BaseAddress);
            BJIT_CHECK(image->entryPoint() == SyntheticXBE::TextAddress);
            BJIT_CHECK(image->titleID() == SyntheticXBE::TitleID);
            BJIT_CHECK(image->titleName() == u"Synthetic");
            BJIT_CHECK(image->sections().size() == 3);
            BJIT_CHECK(image->sections()[1].Name == ".data");
            BJIT_CHECK(image->sections()[2].has(XBESectionFlags::Writable));
            BJIT_CHECK(!image->sections()[2].has(XBESectionFlags::Preload));
            BJIT_CHECK(image->libraries().size() == 1 && image->libraries()[0].Name == "XAPILIB" && image->libraries()[0].Build == 5849);
            BJIT_CHECK(image->kernelImports().size() == 2);
            BJIT_CHECK(image->kernelImports()[1].Slot == SyntheticXBE::KernelThunkAddress + 4);
            BJIT_CHECK(image->kernelImports()[1].Ordinal == 49);
            BJIT_CHECK(image->tlsDirectory() && image->tlsDirectory()->ZeroFillSize == 0x20);
        });

        const TestCase s_RejectMagic("XBEImage rejects a file without the XBEH signature", []
        {
            auto file = SyntheticXBE::build();
            file[0] = std::byte('Y');
            auto image = XBEImage::parse(std::move(file));
            BJIT_CHECK(!image && image.error().Code == ErrorCode::InvalidImage);
        });

        const TestCase s_RejectTruncated("XBEImage rejects sections past the end of the file", []
        {
            auto file = SyntheticXBE::build();
            file.resize(0x1100);
            auto image = XBEImage::parse(std::move(file));
            BJIT_CHECK(!image && image.error().Code == ErrorCode::InvalidImage);
        });

        const TestCase s_RejectKeys("XBEImage rejects an entry point no key set decodes", []
        {
            auto file = SyntheticXBE::build();
            file[0x12B] = std::byte(0);
            auto image = XBEImage::parse(std::move(file));
            BJIT_CHECK(!image && image.error().Code == ErrorCode::UnsupportedImage);
        });

        const TestCase s_RejectMissingFile("XBEImage reports a missing file", []
        {
            auto image = XBEImage::open("does-not-exist.xbe");
            BJIT_CHECK(!image && image.error().Code == ErrorCode::FileNotReadable);
        });
    }
}

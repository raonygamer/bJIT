#include "Check.hpp"
#include "SyntheticXBE.hpp"

#include <bjit/xbe/File.hpp>

namespace bjit::tests
{
    namespace
    {
        const TestCase s_Parse("xbe::File parses headers, sections, imports and TLS", []
        {
            auto image = xbe::File::Parse(SyntheticXBE::build());
            BJIT_CHECK(image);
            if (!image)
            {
                return;
            }
            BJIT_CHECK(image->GetKind() == xbe::Kind::Retail);
            BJIT_CHECK(image->GetBaseAddress() == SyntheticXBE::BaseAddress);
            BJIT_CHECK(image->GetEntryPoint() == SyntheticXBE::TextAddress);
            BJIT_CHECK(image->GetTitleID() == SyntheticXBE::TitleID);
            BJIT_CHECK(image->GetTitleName() == u"Synthetic");
            BJIT_CHECK(image->GetSections().size() == 3);
            BJIT_CHECK(image->GetSections()[1].Name == ".data");
            BJIT_CHECK(image->GetSections()[2].Has(xbe::SectionFlags::Writable));
            BJIT_CHECK(!image->GetSections()[2].Has(xbe::SectionFlags::Preload));
            BJIT_CHECK(image->GetLibraries().size() == 1 && image->GetLibraries()[0].Name == "XAPILIB" && image->GetLibraries()[0].Build == 5849);
            BJIT_CHECK(image->GetKernelImports().size() == 2);
            BJIT_CHECK(image->GetKernelImports()[1].Slot == SyntheticXBE::KernelThunkAddress + 4);
            BJIT_CHECK(image->GetKernelImports()[1].Ordinal == 49);
            BJIT_CHECK(image->GetTLSDirectory() && image->GetTLSDirectory()->ZeroFillSize == 0x20);
        });

        const TestCase s_RejectMagic("xbe::File rejects a file without the XBEH signature", []
        {
            auto file = SyntheticXBE::build();
            file[0] = std::byte('Y');
            auto image = xbe::File::Parse(std::move(file));
            BJIT_CHECK(!image && image.error().Code == ErrorCode::InvalidImage);
        });

        const TestCase s_RejectTruncated("xbe::File rejects sections past the end of the file", []
        {
            auto file = SyntheticXBE::build();
            file.resize(0x1100);
            auto image = xbe::File::Parse(std::move(file));
            BJIT_CHECK(!image && image.error().Code == ErrorCode::InvalidImage);
        });

        const TestCase s_RejectKeys("xbe::File rejects an entry point no key set decodes", []
        {
            auto file = SyntheticXBE::build();
            file[0x12B] = std::byte(0);
            auto image = xbe::File::Parse(std::move(file));
            BJIT_CHECK(!image && image.error().Code == ErrorCode::UnsupportedImage);
        });

        const TestCase s_RejectMissingFile("xbe::File reports a missing file", []
        {
            auto image = xbe::File::Open("does-not-exist.xbe");
            BJIT_CHECK(!image && image.error().Code == ErrorCode::FileNotReadable);
        });
    }
}

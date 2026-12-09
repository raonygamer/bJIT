#include "Check.hpp"
#include "SyntheticXBE.hpp"

#include <bjit/Recompiler.hpp>

#include <array>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <sstream>
#include <string>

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
            // Loading decides the addressing; based addressing puts guest memory 4 GB-aligned.
            BJIT_CHECK(guestAddressing() != GuestAddressing::Automatic);
            if (guestAddressing() == GuestAddressing::Based)
            {
                BJIT_CHECK(GuestSpace::base() != 0 && GuestSpace::base() % (std::uint64_t{ 1 } << 32) == 0);
            }
            else
            {
                BJIT_CHECK(GuestSpace::base() == 0);
            }
            // The headers are mapped at the base address, as guests expect.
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

        const TestCase s_Exclusive("Only one Recompiler holds the guest's addresses at a time", []
        {
            Recompiler first;
            BJIT_CHECK(first.loadXBE(XBEImage::parse(SyntheticXBE::build()).value()));
            Recompiler second;
            auto result = second.loadXBE(XBEImage::parse(SyntheticXBE::build()).value());
            BJIT_CHECK(!result && result.error().Code == ErrorCode::AddressInUse);
            BJIT_CHECK(second.image() == nullptr);
        });

        const TestCase s_Release("Destroying a Recompiler releases the guest's addresses", []
        {
            {
                Recompiler first;
                BJIT_CHECK(first.loadXBE(XBEImage::parse(SyntheticXBE::build()).value()));
            }
            Recompiler second;
            BJIT_CHECK(second.loadXBE(XBEImage::parse(SyntheticXBE::build()).value()));
        });
        // Machine code is laid out one instruction per line, which the formatter would reflow.
        // clang-format off
        const ReencodingTestCase s_CodeMap("A Code map names instructions apart from their marks and lookups, and the stubs", []
        {
            constexpr Address Stored = SyntheticXBE::DataAddress + 0x80;
            constexpr Address Function = SyntheticXBE::TextAddress + 18;
            constexpr auto Byte = [](Address value, int shift)
            {
                return static_cast<std::uint8_t>(value >> shift);
            };
            constexpr std::array<std::uint8_t, 19> Code = {
                0xC7, 0x05, Byte(Stored, 0), Byte(Stored, 8), Byte(Stored, 16), Byte(Stored, 24), 0x01, 0x00, 0x00, 0x00, // mov dword [Stored], 1
                0xB8, Byte(Function, 0), Byte(Function, 8), Byte(Function, 16), Byte(Function, 24),                         // mov eax, Function
                0xFF, 0xD0,                                                                                                 // call eax
                0xC3,                                                                                                       // ret
                0xC3,                                                                                                       // Function: ret
            };
            // clang-format on
            const std::filesystem::path path = std::filesystem::temp_directory_path() / std::format("bjit-Code-map-{}.map", reinterpret_cast<std::uintptr_t>(&path));
            {
                Recompiler recompiler;
                BJIT_CHECK(recompiler.loadXBE(XBEImage::parse(SyntheticXBE::build(Code)).value()));
                BJIT_CHECK(recompiler.setCodeMap(path));
                const auto stop = tests::run(recompiler);
                BJIT_CHECK(stop && stop->Reason == StopReason::ThreadExit);
            }
            std::stringstream map;
            map << std::ifstream(path).rdbuf();
            std::filesystem::remove(path);
            const std::string text = map.str();
            const auto named = [&](std::string_view name)
            {
                return text.find(std::format(" {}\n", name)) != std::string::npos;
            };
            constexpr Address Entry = SyntheticXBE::TextAddress;
            BJIT_CHECK(named(std::format("guest_{:08x}", Entry)));
            BJIT_CHECK(named(std::format("guest_{:08x}.marks", Entry)));
            BJIT_CHECK(named(std::format("guest_{:08x}.indirect", Entry)));
            BJIT_CHECK(named(std::format("guest_{:08x}.lookup", Entry + 15)));
            BJIT_CHECK(named("bjit_exit"));
            BJIT_CHECK(named("bjit_sentinel"));
            BJIT_CHECK(named("bjit_indirect_miss"));
        });
    }
}

#include "Check.hpp"
#include "SyntheticXBE.hpp"

#include <bjit/guest/Machine.hpp>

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
        const TestCase s_Load("guest::Machine maps an image at its own addresses", []
        {
            auto image = xbe::File::Parse(SyntheticXBE::build());
            BJIT_CHECK(image);
            guest::Machine recompiler;
            auto result = recompiler.LoadXBE(std::move(*image));
            BJIT_CHECK(result);
            if (!result)
            {
                return;
            }
            BJIT_CHECK(recompiler.GetExecutable() && recompiler.GetExecutable()->GetEntryPoint() == SyntheticXBE::TextAddress);
            // Loading decides the addressing; based addressing puts guest memory 4 GB-aligned.
            BJIT_CHECK(guest::GetAddressing() != guest::Addressing::Automatic);
            if (guest::GetAddressing() == guest::Addressing::Based)
            {
                BJIT_CHECK(guest::GetBase() != 0 && guest::GetBase() % (std::uint64_t{ 1 } << 32) == 0);
            }
            else
            {
                BJIT_CHECK(guest::GetBase() == 0);
            }
            // The headers are mapped at the base address, as guests expect.
            BJIT_CHECK(std::memcmp(guest::ToPointer<void>(SyntheticXBE::BaseAddress), "XBEH", 4) == 0);
            BJIT_CHECK(guest::Load<std::uint32_t>(SyntheticXBE::BaseAddress + 0x104) == SyntheticXBE::BaseAddress);
            BJIT_CHECK(guest::Load<std::uint8_t>(SyntheticXBE::TextAddress + 0x1F) == 0xC0);
            // .data shares a page with .text and keeps its file data, then zero fill.
            BJIT_CHECK(guest::Load<std::uint32_t>(SyntheticXBE::KernelThunkAddress) == 0x80000001);
            BJIT_CHECK(guest::Load<std::uint8_t>(SyntheticXBE::DataAddress + 0x3F) == 0xC1);
            BJIT_CHECK(guest::Load<std::uint8_t>(SyntheticXBE::DataAddress + 0x40) == 0);
            BJIT_CHECK(guest::Load<std::uint8_t>(SyntheticXBE::DataAddress + SyntheticXBE::DataVirtualSize - 1) == 0);
            guest::Store<std::uint32_t>(SyntheticXBE::DataAddress + 0x100, 0xDEADBEEF);
            BJIT_CHECK(guest::ToPointer<std::uint32_t>(SyntheticXBE::DataAddress + 0x100)[0] == 0xDEADBEEF);

            BJIT_CHECK(recompiler.LoadXBE(xbe::File::Parse(SyntheticXBE::build()).value()).error().Code == ErrorCode::AlreadyLoaded);
        });

        const TestCase s_Exclusive("Only one guest::Machine holds the guest's addresses at a time", []
        {
            guest::Machine first;
            BJIT_CHECK(first.LoadXBE(xbe::File::Parse(SyntheticXBE::build()).value()));
            guest::Machine second;
            auto result = second.LoadXBE(xbe::File::Parse(SyntheticXBE::build()).value());
            BJIT_CHECK(!result && result.error().Code == ErrorCode::AddressInUse);
            BJIT_CHECK(second.GetExecutable() == nullptr);
        });

        const TestCase s_Release("Destroying a guest::Machine releases the guest's addresses", []
        {
            {
                guest::Machine first;
                BJIT_CHECK(first.LoadXBE(xbe::File::Parse(SyntheticXBE::build()).value()));
            }
            guest::Machine second;
            BJIT_CHECK(second.LoadXBE(xbe::File::Parse(SyntheticXBE::build()).value()));
        });
        // Machine code is laid out one instruction per line, which the formatter would reflow.
        // clang-format off
        const TestCase s_CodeMap("A Code map names instructions apart from their marks and lookups, and the stubs", []
        {
            constexpr guest::Address Stored = SyntheticXBE::DataAddress + 0x80;
            constexpr guest::Address Function = SyntheticXBE::TextAddress + 18;
            constexpr auto Byte = [](guest::Address value, int shift)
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
                guest::Machine recompiler;
                BJIT_CHECK(recompiler.LoadXBE(xbe::File::Parse(SyntheticXBE::build(Code)).value()));
                BJIT_CHECK(recompiler.SetCodeMap(path));
                const auto stop = recompiler.Run();
                BJIT_CHECK(stop && stop->Reason == guest::StopReason::ThreadExit);
            }
            std::stringstream map;
            map << std::ifstream(path).rdbuf();
            std::filesystem::remove(path);
            const std::string text = map.str();
            const auto named = [&](std::string_view name)
            {
                return text.find(std::format(" {}\n", name)) != std::string::npos;
            };
            constexpr guest::Address Entry = SyntheticXBE::TextAddress;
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

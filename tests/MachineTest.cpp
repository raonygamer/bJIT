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
#include <vector>

namespace bjit::tests
{
    namespace
    {
        const TestCase Load("guest::Machine maps an image at its own addresses", []
        {
            auto image = xbe::File::Parse(SyntheticXBE::Build());
            BJIT_CHECK(image);
            guest::Machine machine;
            auto result = machine.LoadXBE(std::move(*image));
            BJIT_CHECK(result);
            if (!result)
            {
                return;
            }
            BJIT_CHECK(machine.GetExecutable() && machine.GetExecutable()->GetEntryPoint() == SyntheticXBE::TextAddress);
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

            BJIT_CHECK(machine.LoadXBE(xbe::File::Parse(SyntheticXBE::Build()).value()).error().Code == ErrorCode::AlreadyLoaded);
        });

        const TestCase Exclusive("Only one guest::Machine holds the guest's addresses at a time", []
        {
            guest::Machine first;
            BJIT_CHECK(first.LoadXBE(xbe::File::Parse(SyntheticXBE::Build()).value()));
            guest::Machine second;
            auto result = second.LoadXBE(xbe::File::Parse(SyntheticXBE::Build()).value());
            BJIT_CHECK(!result && result.error().Code == ErrorCode::AddressInUse);
            BJIT_CHECK(second.GetExecutable() == nullptr);
        });

        const TestCase Release("Destroying a guest::Machine releases the guest's addresses", []
        {
            {
                guest::Machine first;
                BJIT_CHECK(first.LoadXBE(xbe::File::Parse(SyntheticXBE::Build()).value()));
            }
            guest::Machine second;
            BJIT_CHECK(second.LoadXBE(xbe::File::Parse(SyntheticXBE::Build()).value()));
        });
        // Machine code is laid out one instruction per line, which the formatter would reflow.
        // clang-format off
        const TestCase CodeMap("A Code map names instructions apart from their marks and lookups, and the stubs", []
        {
            constexpr guest::Address Stored = 0x40000000;
            constexpr guest::Address Global = SyntheticXBE::DataAddress + 0x80;
            constexpr guest::Address Function = SyntheticXBE::TextAddress + 28;
            constexpr auto Byte = [](guest::Address value, int shift)
            {
                return static_cast<std::uint8_t>(value >> shift);
            };
            constexpr std::array<std::uint8_t, 29> Code = {
                0xC7, 0x05, Byte(Stored, 0), Byte(Stored, 8), Byte(Stored, 16), Byte(Stored, 24), 0x01, 0x00, 0x00, 0x00, // mov dword [Stored], 1
                0xC7, 0x05, Byte(Global, 0), Byte(Global, 8), Byte(Global, 16), Byte(Global, 24), 0x02, 0x00, 0x00, 0x00, // mov dword [Global], 2
                0xB8, Byte(Function, 0), Byte(Function, 8), Byte(Function, 16), Byte(Function, 24),                         // mov eax, Function
                0xFF, 0xD0,                                                                                                 // call eax
                0xC3,                                                                                                       // ret
                0xC3,                                                                                                       // Function: ret
            };
            // clang-format on
            const std::filesystem::path path = std::filesystem::temp_directory_path() / std::format("bjit-Code-map-{}.map", reinterpret_cast<std::uintptr_t>(&path));
            bool imageMarks = true;
            {
                guest::Machine machine;
                BJIT_CHECK(machine.LoadXBE(xbe::File::Parse(SyntheticXBE::Build(Code)).value()));
                BJIT_CHECK(machine.ReserveMemoryAt(Stored, 0x10000));
                BJIT_CHECK(machine.CommitMemory(Stored, 0x10000));
                BJIT_CHECK(machine.TrackWrites(Stored, 0x10000));
                BJIT_CHECK(!machine.TrackWrites(Global, 4));
                BJIT_CHECK(machine.SetCodeMap(path));
                const auto stop = machine.Run();
                BJIT_CHECK(stop && stop->Reason == guest::StopReason::ThreadExit);
                BJIT_CHECK(guest::Load<std::uint32_t>(Global) == 2);
                std::vector<guest::AddressRange> written;
                BJIT_CHECK(machine.TakeWrites(Stored, 0x10000, written));
                BJIT_CHECK(written.size() == 1 && written.front().Start == Stored && written.front().Size == guest::PageSize);
#if defined(__aarch64__)
                const auto view = machine.InspectTranslation(SyntheticXBE::TextAddress);
                BJIT_CHECK(view);
                imageMarks = !view || !view->T2;
#endif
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
            BJIT_CHECK(named(std::format("guest_{:08x}.marks", Entry + 10)) == imageMarks);
            BJIT_CHECK(named(std::format("guest_{:08x}.indirect", Entry)));
            BJIT_CHECK(named(std::format("guest_{:08x}.lookup", Entry + 25)));
            BJIT_CHECK(named("bjit_exit"));
            BJIT_CHECK(named("bjit_sentinel"));
            BJIT_CHECK(named("bjit_indirect_miss"));
        });
    }
}

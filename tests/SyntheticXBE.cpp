#include "SyntheticXBE.hpp"

#include <algorithm>
#include <cstring>
#include <string_view>

namespace bjit::tests
{
    namespace
    {
        void put32(std::vector<std::byte>& file, std::size_t offset, std::uint32_t value)
        {
            std::memcpy(file.data() + offset, &value, sizeof(value));
        }

        void put16(std::vector<std::byte>& file, std::size_t offset, std::uint16_t value)
        {
            std::memcpy(file.data() + offset, &value, sizeof(value));
        }

        void putText(std::vector<std::byte>& file, std::size_t offset, std::string_view text)
        {
            std::memcpy(file.data() + offset, text.data(), text.size());
        }
    }

    std::vector<std::byte> SyntheticXBE::build(std::span<const std::uint8_t> code)
    {
        constexpr std::uint32_t headerSize = 0x400;
        constexpr std::uint32_t textOffset = 0x1000;
        constexpr std::uint32_t dataOffset = 0x1100;
        constexpr std::uint32_t optionalOffset = 0x1200;
        constexpr std::uint32_t certificate = 0x180;
        constexpr std::uint32_t sectionHeaders = 0x240;
        constexpr std::uint32_t names = 0x300;
        constexpr std::uint32_t libraries = 0x340;

        std::vector<std::byte> file(0x1300);
        putText(file, 0, "XBEH");
        put32(file, 0x104, BaseAddress);
        put32(file, 0x108, headerSize);
        put32(file, 0x10C, ImageSize);
        put32(file, 0x110, 0x178);
        put32(file, 0x118, BaseAddress + certificate);
        put32(file, 0x11C, 3);
        put32(file, 0x120, BaseAddress + sectionHeaders);
        put32(file, 0x128, TextAddress ^ 0xA8FC57AB);
        put32(file, 0x12C, TLSAddress);
        put32(file, 0x130, 0x10000);
        put32(file, 0x158, KernelThunkAddress ^ 0x5B6D40B6);
        put32(file, 0x160, 1);
        put32(file, 0x164, BaseAddress + libraries);

        put32(file, certificate, 0x1D0);
        put32(file, certificate + 8, TitleID);
        const std::u16string_view guest = u"Synthetic";
        std::memcpy(file.data() + certificate + 0x0C, guest.data(), guest.size() * sizeof(char16_t));

        struct Section
        {
            std::uint32_t Flags;
            guest::Address VirtualAddress;
            std::uint32_t VirtualSize;
            std::uint32_t RawOffset;
            std::uint32_t RawSize;
            std::string_view Name;
        };

        const Section sections[] = {
            { 0x06, TextAddress, TextSize, textOffset, TextSize, ".text" },
            { 0x03, DataAddress, DataVirtualSize, dataOffset, 0x40, ".data" },
            { 0x01, OptionalAddress, 0x100, optionalOffset, 0x10, "OPTIONAL" },
        };
        std::uint32_t nameOffset = names;
        for (std::size_t i = 0; i < std::size(sections); i++)
        {
            const Section& section = sections[i];
            const std::size_t header = sectionHeaders + i * 0x38;
            put32(file, header + 0x00, section.Flags);
            put32(file, header + 0x04, section.VirtualAddress);
            put32(file, header + 0x08, section.VirtualSize);
            put32(file, header + 0x0C, section.RawOffset);
            put32(file, header + 0x10, section.RawSize);
            put32(file, header + 0x14, BaseAddress + nameOffset);
            putText(file, nameOffset, section.Name);
            nameOffset += static_cast<std::uint32_t>(section.Name.size()) + 1;
            for (std::uint32_t byte = 0; byte < section.RawSize; byte++)
            {
                file[section.RawOffset + byte] = std::byte(0xC0 + i);
            }
        }

        std::memcpy(file.data() + textOffset, code.data(), std::min<std::size_t>(code.size(), TextSize));

        putText(file, libraries, "XAPILIB");
        put16(file, libraries + 8, 1);
        put16(file, libraries + 10, 0);
        put16(file, libraries + 12, 5849);

        // Kernel imports 1 and 49, then the terminator, inside .data's file data.
        const std::size_t thunk = dataOffset + (KernelThunkAddress - DataAddress);
        put32(file, thunk, 0x80000001);
        put32(file, thunk + 4, 0x80000031);
        put32(file, thunk + 8, 0);

        const std::size_t tls = dataOffset + (TLSAddress - DataAddress);
        put32(file, tls, 0x12000);
        put32(file, tls + 4, 0x12010);
        put32(file, tls + 8, 0x12020);
        put32(file, tls + 0x10, 0x20);
        return file;
    }
}

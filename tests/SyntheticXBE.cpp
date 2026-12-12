#include "SyntheticXBE.hpp"

#include <algorithm>
#include <cstring>
#include <string_view>

namespace bjit::tests
{
    namespace
    {
        /// Writes a little-endian dword into the file.
        ///
        /// @param file The file written, which has room for the dword at @p offset.
        /// @param offset Where the dword goes, from the start of the file.
        /// @param value The dword.
        void Put32(std::vector<std::byte>& file, std::size_t offset, std::uint32_t value)
        {
            std::memcpy(file.data() + offset, &value, sizeof(value));
        }

        /// Writes a little-endian word into the file.
        ///
        /// @param file The file written, which has room for the word at @p offset.
        /// @param offset Where the word goes, from the start of the file.
        /// @param value The word.
        void Put16(std::vector<std::byte>& file, std::size_t offset, std::uint16_t value)
        {
            std::memcpy(file.data() + offset, &value, sizeof(value));
        }

        /// Writes text into the file, without a terminator; the file's zeros end it.
        ///
        /// @param file The file written, which has room for the text at @p offset.
        /// @param offset Where the text goes, from the start of the file.
        /// @param text The characters written.
        void PutText(std::vector<std::byte>& file, std::size_t offset, std::string_view text)
        {
            std::memcpy(file.data() + offset, text.data(), text.size());
        }
    }

    std::vector<std::byte> SyntheticXBE::Build(std::span<const std::uint8_t> code)
    {
        constexpr std::uint32_t HeaderSize = 0x400;
        constexpr std::uint32_t TextOffset = 0x1000;
        constexpr std::uint32_t DataOffset = 0x1100;
        constexpr std::uint32_t OptionalOffset = 0x1200;
        constexpr std::uint32_t Certificate = 0x180;
        constexpr std::uint32_t SectionHeaders = 0x240;
        constexpr std::uint32_t Names = 0x300;
        constexpr std::uint32_t Libraries = 0x340;

        std::vector<std::byte> file(0x1300);
        PutText(file, 0, "XBEH");
        Put32(file, 0x104, BaseAddress);
        Put32(file, 0x108, HeaderSize);
        Put32(file, 0x10C, ImageSize);
        Put32(file, 0x110, 0x178);
        Put32(file, 0x118, BaseAddress + Certificate);
        Put32(file, 0x11C, 3);
        Put32(file, 0x120, BaseAddress + SectionHeaders);
        Put32(file, 0x128, TextAddress ^ 0xA8FC57AB);
        Put32(file, 0x12C, TLSAddress);
        Put32(file, 0x130, 0x10000);
        Put32(file, 0x158, KernelThunkAddress ^ 0x5B6D40B6);
        Put32(file, 0x160, 1);
        Put32(file, 0x164, BaseAddress + Libraries);

        Put32(file, Certificate, 0x1D0);
        Put32(file, Certificate + 8, TitleID);
        const std::u16string_view guest = u"Synthetic";
        std::memcpy(file.data() + Certificate + 0x0C, guest.data(), guest.size() * sizeof(char16_t));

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
            { 0x06, TextAddress, TextSize, TextOffset, TextSize, ".text" },
            { 0x03, DataAddress, DataVirtualSize, DataOffset, 0x40, ".data" },
            { 0x01, OptionalAddress, 0x100, OptionalOffset, 0x10, "OPTIONAL" },
        };
        std::uint32_t nameOffset = Names;
        for (std::size_t i = 0; i < std::size(sections); i++)
        {
            const Section& section = sections[i];
            const std::size_t header = SectionHeaders + i * 0x38;
            Put32(file, header + 0x00, section.Flags);
            Put32(file, header + 0x04, section.VirtualAddress);
            Put32(file, header + 0x08, section.VirtualSize);
            Put32(file, header + 0x0C, section.RawOffset);
            Put32(file, header + 0x10, section.RawSize);
            Put32(file, header + 0x14, BaseAddress + nameOffset);
            PutText(file, nameOffset, section.Name);
            nameOffset += static_cast<std::uint32_t>(section.Name.size()) + 1;
            for (std::uint32_t byte = 0; byte < section.RawSize; byte++)
            {
                file[section.RawOffset + byte] = std::byte(0xC0 + i);
            }
        }

        std::memcpy(file.data() + TextOffset, code.data(), std::min<std::size_t>(code.size(), TextSize));

        PutText(file, Libraries, "XAPILIB");
        Put16(file, Libraries + 8, 1);
        Put16(file, Libraries + 10, 0);
        Put16(file, Libraries + 12, 5849);

        // Kernel imports 1 and 49, then the terminator, inside .data's file data.
        const std::size_t thunk = DataOffset + (KernelThunkAddress - DataAddress);
        Put32(file, thunk, 0x80000001);
        Put32(file, thunk + 4, 0x80000031);
        Put32(file, thunk + 8, 0);

        const std::size_t tls = DataOffset + (TLSAddress - DataAddress);
        Put32(file, tls, 0x12000);
        Put32(file, tls + 4, 0x12010);
        Put32(file, tls + 8, 0x12020);
        Put32(file, tls + 0x10, 0x20);
        return file;
    }
}

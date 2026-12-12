#include "BenchmarkImage.hpp"

#include <cstring>
#include <string_view>

namespace bjit::benchmarks
{
    namespace
    {
        /// The size of a page, to which .text's size is rounded.
        constexpr std::uint32_t PageSize = 0x1000;

        /// Rounds a size up to whole pages.
        ///
        /// @param size The size in bytes.
        /// @return The size of the pages that hold @p size bytes.
        std::uint32_t PageAlign(std::size_t size) noexcept
        {
            return static_cast<std::uint32_t>((size + PageSize - 1) & ~std::size_t(PageSize - 1));
        }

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

    std::vector<std::byte> BenchmarkImage::Build(std::span<const std::uint8_t> code)
    {
        constexpr std::uint32_t HeaderSize = 0x400;
        constexpr std::uint32_t Certificate = 0x180;
        constexpr std::uint32_t SectionHeaders = 0x240;
        constexpr std::uint32_t Names = 0x300;
        constexpr std::uint32_t Libraries = 0x340;
        constexpr std::uint32_t TextOffset = 0x1000;
        constexpr std::uint32_t DataRawSize = 0x40;

        const std::uint32_t textSize = PageAlign(code.size() == 0 ? 1 : code.size());
        const guest::Address dataAddress = DataSection;
        const std::uint32_t dataVirtualSize = PageSize + DataSize;
        const std::uint32_t dataOffset = TextOffset + textSize;
        const guest::Address kernelThunks = dataAddress + 0x10;
        const guest::Address tls = dataAddress + 0x20;
        const std::uint32_t imageSize = dataAddress + dataVirtualSize - BaseAddress;

        std::vector<std::byte> file(dataOffset + PageSize);
        PutText(file, 0, "XBEH");
        Put32(file, 0x104, BaseAddress);
        Put32(file, 0x108, HeaderSize);
        Put32(file, 0x10C, imageSize);
        Put32(file, 0x110, 0x178);
        Put32(file, 0x118, BaseAddress + Certificate);
        Put32(file, 0x11C, 2);
        Put32(file, 0x120, BaseAddress + SectionHeaders);
        Put32(file, 0x128, TextAddress ^ 0xA8FC57AB);
        Put32(file, 0x12C, tls);
        Put32(file, 0x130, 0x10000);
        Put32(file, 0x158, kernelThunks ^ 0x5B6D40B6);
        Put32(file, 0x160, 1);
        Put32(file, 0x164, BaseAddress + Libraries);

        Put32(file, Certificate, 0x1D0);
        Put32(file, Certificate + 8, 0x4D530002);
        const std::u16string_view guest = u"bJIT benchmark";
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
            { 0x06, TextAddress, textSize, TextOffset, textSize, ".text" },
            { 0x03, dataAddress, dataVirtualSize, dataOffset, DataRawSize, ".data" },
        };
        std::uint32_t nameOffset = Names;
        for (std::size_t index = 0; index < std::size(sections); index++)
        {
            const Section& section = sections[index];
            const std::size_t header = SectionHeaders + index * 0x38;
            Put32(file, header + 0x00, section.Flags);
            Put32(file, header + 0x04, section.VirtualAddress);
            Put32(file, header + 0x08, section.VirtualSize);
            Put32(file, header + 0x0C, section.RawOffset);
            Put32(file, header + 0x10, section.RawSize);
            Put32(file, header + 0x14, BaseAddress + nameOffset);
            PutText(file, nameOffset, section.Name);
            nameOffset += static_cast<std::uint32_t>(section.Name.size()) + 1;
        }
        std::memcpy(file.data() + TextOffset, code.data(), code.size());

        PutText(file, Libraries, "XAPILIB");
        Put16(file, Libraries + 8, 1);
        Put16(file, Libraries + 12, 5849);

        // Kernel imports 1 and 49, then the terminator; the code calls neither.
        const std::size_t thunk = dataOffset + (kernelThunks - dataAddress);
        Put32(file, thunk, 0x80000001);
        Put32(file, thunk + 4, 0x80000031);
        const std::size_t directory = dataOffset + (tls - dataAddress);
        Put32(file, directory, tls + 0x10);
        Put32(file, directory + 4, tls + 0x10);
        Put32(file, directory + 8, tls + 0x18);
        return file;
    }
}

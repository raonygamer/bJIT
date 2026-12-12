#include "BenchmarkImage.hpp"

#include <cstring>
#include <string_view>

namespace bjit::benchmarks
{
    namespace
    {
        constexpr std::uint32_t PageSize = 0x1000;

        std::uint32_t pageAlign(std::size_t size) noexcept
        {
            return static_cast<std::uint32_t>((size + PageSize - 1) & ~std::size_t(PageSize - 1));
        }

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

    std::vector<std::byte> BenchmarkImage::build(std::span<const std::uint8_t> code)
    {
        constexpr std::uint32_t headerSize = 0x400;
        constexpr std::uint32_t certificate = 0x180;
        constexpr std::uint32_t sectionHeaders = 0x240;
        constexpr std::uint32_t names = 0x300;
        constexpr std::uint32_t libraries = 0x340;
        constexpr std::uint32_t textOffset = 0x1000;
        constexpr std::uint32_t dataRawSize = 0x40;

        const std::uint32_t textSize = pageAlign(code.size() == 0 ? 1 : code.size());
        const guest::Address dataAddress = DataSection;
        const std::uint32_t dataVirtualSize = PageSize + DataSize;
        const std::uint32_t dataOffset = textOffset + textSize;
        const guest::Address kernelThunks = dataAddress + 0x10;
        const guest::Address tls = dataAddress + 0x20;
        const std::uint32_t imageSize = dataAddress + dataVirtualSize - BaseAddress;

        std::vector<std::byte> file(dataOffset + PageSize);
        putText(file, 0, "XBEH");
        put32(file, 0x104, BaseAddress);
        put32(file, 0x108, headerSize);
        put32(file, 0x10C, imageSize);
        put32(file, 0x110, 0x178);
        put32(file, 0x118, BaseAddress + certificate);
        put32(file, 0x11C, 2);
        put32(file, 0x120, BaseAddress + sectionHeaders);
        put32(file, 0x128, TextAddress ^ 0xA8FC57AB);
        put32(file, 0x12C, tls);
        put32(file, 0x130, 0x10000);
        put32(file, 0x158, kernelThunks ^ 0x5B6D40B6);
        put32(file, 0x160, 1);
        put32(file, 0x164, BaseAddress + libraries);

        put32(file, certificate, 0x1D0);
        put32(file, certificate + 8, 0x4D530002);
        const std::u16string_view guest = u"bJIT benchmark";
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
            { 0x06, TextAddress, textSize, textOffset, textSize, ".text" },
            { 0x03, dataAddress, dataVirtualSize, dataOffset, dataRawSize, ".data" },
        };
        std::uint32_t nameOffset = names;
        for (std::size_t index = 0; index < std::size(sections); index++)
        {
            const Section& section = sections[index];
            const std::size_t header = sectionHeaders + index * 0x38;
            put32(file, header + 0x00, section.Flags);
            put32(file, header + 0x04, section.VirtualAddress);
            put32(file, header + 0x08, section.VirtualSize);
            put32(file, header + 0x0C, section.RawOffset);
            put32(file, header + 0x10, section.RawSize);
            put32(file, header + 0x14, BaseAddress + nameOffset);
            putText(file, nameOffset, section.Name);
            nameOffset += static_cast<std::uint32_t>(section.Name.size()) + 1;
        }
        std::memcpy(file.data() + textOffset, code.data(), code.size());

        putText(file, libraries, "XAPILIB");
        put16(file, libraries + 8, 1);
        put16(file, libraries + 12, 5849);

        // Kernel imports 1 and 49, then the terminator; the code calls neither.
        const std::size_t thunk = dataOffset + (kernelThunks - dataAddress);
        put32(file, thunk, 0x80000001);
        put32(file, thunk + 4, 0x80000031);
        const std::size_t directory = dataOffset + (tls - dataAddress);
        put32(file, directory, tls + 0x10);
        put32(file, directory + 4, tls + 0x10);
        put32(file, directory + 8, tls + 0x18);
        return file;
    }
}

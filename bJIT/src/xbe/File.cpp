#include <bjit/xbe/File.hpp>

#include "xbe/Layout.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <format>
#include <fstream>
#include <limits>

namespace bjit::xbe
{
    /// Reads a File's bytes into its description, validating every address and size.
    ///
    /// Structures are copied out of the bytes with memcpy, never read in place: the bytes
    /// have no alignment for them, and reading them as structures they were not created as
    /// is undefined. Ranges are checked in 64 bits, so that a corrupt address and size
    /// cannot wrap around 4 GB into a range that passes.
    class Parser
    {
    public:
        /// Prepares to parse.
        ///
        /// @param target The File to fill in, whose bytes are set and nothing else.
        explicit Parser(File& target) :
            file(target)
        {
        }

        /// Parses the File's bytes, step by step; each step needs the ones before.
        ///
        /// @return Nothing, or the first error a step finds, leaving the File partly
        ///         filled in.
        Result<void> Parse()
        {
            if (file.bytes.size() < sizeof(layout::ImageHeader))
            {
                return fail(ErrorCode::InvalidImage, "file is smaller than an XBE header");
            }
            std::memcpy(&header, file.bytes.data(), sizeof(header));
            if (header.Magic != layout::Magic)
            {
                return fail(ErrorCode::InvalidImage, "missing XBEH signature");
            }
            if (auto result = ParseLayout(); !result)
            {
                return result;
            }
            if (auto result = ParseSections(); !result)
            {
                return result;
            }
            if (auto result = ParseAddresses(); !result)
            {
                return result;
            }
            if (auto result = ParseCertificate(); !result)
            {
                return result;
            }
            if (auto result = ParseLibraries(); !result)
            {
                return result;
            }
            if (auto result = ParseKernelImports(); !result)
            {
                return result;
            }
            return ParseTLSDirectory();
        }

    private:
        /// Where the Xbox's user space ends: the kernel is above it.
        static constexpr guest::Address UserSpaceEnd = 0x80000000;
        /// The most sections a file may have, so that a corrupt count fails cleanly.
        static constexpr std::uint32_t MaxSections = 256;
        /// The most kernel imports a file may have, so that a table without its
        /// terminator fails cleanly.
        static constexpr std::uint32_t MaxKernelImports = 1024;

        /// Checks where the image goes and how large its headers are.
        ///
        /// @return Nothing, or InvalidImage where the image is not page-aligned and inside
        ///         user space, or its header size does not fit.
        Result<void> ParseLayout()
        {
            const std::uint64_t imageEnd = std::uint64_t(header.BaseAddress) + header.ImageSize;
            if (header.BaseAddress == 0 || header.BaseAddress % 0x1000 != 0 || imageEnd > UserSpaceEnd)
            {
                return fail(ErrorCode::InvalidImage, std::format("image range {:#x}+{:#x} is outside guest memory", header.BaseAddress, header.ImageSize));
            }
            if (header.HeaderSize < sizeof(layout::ImageHeader) || header.HeaderSize > file.bytes.size() || header.HeaderSize > header.ImageSize)
            {
                return fail(ErrorCode::InvalidImage, std::format("invalid header size {:#x}", header.HeaderSize));
            }
            file.baseAddress = header.BaseAddress;
            file.imageSize = header.ImageSize;
            file.headerSize = header.HeaderSize;
            file.stackCommit = header.StackCommit;
            return {};
        }

        /// Reads the section headers.
        ///
        /// @return Nothing, or InvalidImage where a section lies outside the image in
        ///         memory or its data outside the file.
        Result<void> ParseSections()
        {
            if (header.SectionCount == 0 || header.SectionCount > MaxSections)
            {
                return fail(ErrorCode::InvalidImage, std::format("invalid section count {}", header.SectionCount));
            }
            const std::byte* headers = GetHeaderData(header.SectionHeadersAddress, header.SectionCount * sizeof(layout::SectionHeader));
            if (!headers)
            {
                return fail(ErrorCode::InvalidImage, "section headers lie outside the image headers");
            }
            const std::uint64_t imageEnd = std::uint64_t(header.BaseAddress) + header.ImageSize;
            for (std::uint32_t i = 0; i < header.SectionCount; i++)
            {
                layout::SectionHeader sectionHeader;
                std::memcpy(&sectionHeader, headers + i * sizeof(sectionHeader), sizeof(sectionHeader));

                Section section{
                    .Name = ReadName(sectionHeader.NameAddress),
                    .VirtualAddress = sectionHeader.VirtualAddress,
                    .VirtualSize = sectionHeader.VirtualSize,
                    .RawOffset = sectionHeader.RawOffset,
                    .RawSize = sectionHeader.RawSize,
                    .Flags = sectionHeader.Flags,
                };
                if (section.VirtualAddress < header.BaseAddress + header.HeaderSize || std::uint64_t(section.VirtualAddress) + section.VirtualSize > imageEnd)
                {
                    return fail(ErrorCode::InvalidImage, std::format("section {} lies outside the image", section.Name));
                }
                if (std::uint64_t(section.RawOffset) + section.RawSize > file.bytes.size())
                {
                    return fail(ErrorCode::InvalidImage, std::format("section {} extends past the end of the file", section.Name));
                }
                // Data beyond the virtual size is not part of the section.
                section.RawSize = std::min(section.RawSize, section.VirtualSize);
                file.sections.push_back(std::move(section));
            }
            return {};
        }

        /// Decodes the entry point and the kernel thunk table address, finding the kind of
        /// build: the keys that are right decode an entry point inside an executable
        /// section and a thunk table address inside a section.
        ///
        /// @return Nothing, or UnsupportedImage where no keys decode them.
        Result<void> ParseAddresses()
        {
            constexpr std::array<std::pair<Kind, layout::AddressKeys>, 3> keySets{ {
                { Kind::Retail, layout::RetailKeys },
                { Kind::Debug, layout::DebugKeys },
                { Kind::Chihiro, layout::ChihiroKeys },
            } };
            for (const auto& [kind, keys] : keySets)
            {
                const guest::Address entryPoint = header.EncodedEntryPoint ^ keys.EntryPoint;
                const guest::Address kernelThunk = header.EncodedKernelThunkAddress ^ keys.KernelThunk;
                const Section* entrySection = FindSection(entryPoint);
                if (entrySection && entrySection->Has(SectionFlags::Executable) && FindSection(kernelThunk))
                {
                    file.kind = kind;
                    file.entryPoint = entryPoint;
                    kernelThunkAddress = kernelThunk;
                    return {};
                }
            }
            return fail(ErrorCode::UnsupportedImage, "the entry point matches no known key set");
        }

        /// Reads the title's ID and name from the certificate.
        ///
        /// @return Nothing, or InvalidImage where the certificate lies outside the headers.
        Result<void> ParseCertificate()
        {
            const std::byte* data = GetHeaderData(header.CertificateAddress, sizeof(layout::Certificate));
            if (!data)
            {
                return fail(ErrorCode::InvalidImage, "certificate lies outside the image headers");
            }
            layout::Certificate certificate;
            std::memcpy(&certificate, data, sizeof(certificate));
            file.titleID = certificate.TitleID;
            for (char16_t character : certificate.TitleName)
            {
                if (character == 0)
                {
                    break;
                }
                file.titleName.push_back(character);
            }
            return {};
        }

        /// Reads the XDK libraries the executable was linked with.
        ///
        /// @return Nothing, or InvalidImage where their list lies outside the headers.
        Result<void> ParseLibraries()
        {
            if (header.LibraryCount == 0)
            {
                return {};
            }
            const std::byte* data = GetHeaderData(header.LibrariesAddress, std::uint64_t(header.LibraryCount) * sizeof(layout::LibraryVersion));
            if (!data)
            {
                return fail(ErrorCode::InvalidImage, "library versions lie outside the image headers");
            }
            for (std::uint32_t i = 0; i < header.LibraryCount; i++)
            {
                layout::LibraryVersion version;
                std::memcpy(&version, data + i * sizeof(version), sizeof(version));
                file.libraries.push_back({
                    .Name = std::string(version.Name, strnlen(version.Name, sizeof(version.Name))),
                    .Major = version.Major,
                    .Minor = version.Minor,
                    .Build = version.Build,
                    .Debug = (version.Flags & 0x8000) != 0,
                });
            }
            return {};
        }

        /// Reads the kernel thunk table, entry by entry, up to the zero that ends it.
        ///
        /// @return Nothing, InvalidImage where the table runs past the data or has no end,
        ///         or UnsupportedImage where an entry names its export other than by
        ///         ordinal.
        Result<void> ParseKernelImports()
        {
            for (std::uint32_t i = 0;; i++)
            {
                if (i == MaxKernelImports)
                {
                    return fail(ErrorCode::InvalidImage, "kernel thunk table has no terminator");
                }
                const guest::Address slot = kernelThunkAddress + i * 4;
                std::uint32_t entry;
                if (!ReadImage(slot, &entry, sizeof(entry)))
                {
                    return fail(ErrorCode::InvalidImage, "kernel thunk table runs past its section data");
                }
                if (entry == 0)
                {
                    return {};
                }
                if ((entry & layout::ImportByOrdinal) == 0)
                {
                    return fail(ErrorCode::UnsupportedImage, std::format("kernel import at {:#x} is not by ordinal", slot));
                }
                file.kernelImports.push_back({ slot, entry & ~layout::ImportByOrdinal });
            }
        }

        /// Reads the TLS directory, where the executable has one.
        ///
        /// @return Nothing, or InvalidImage where it lies outside the image's data.
        Result<void> ParseTLSDirectory()
        {
            if (header.TLSAddress == 0)
            {
                return {};
            }
            layout::TLSDirectory directory;
            if (!ReadImage(header.TLSAddress, &directory, sizeof(directory)))
            {
                return fail(ErrorCode::InvalidImage, "TLS directory lies outside the image data");
            }
            file.tlsDirectory = TLSDirectory{
                .DataStart = directory.DataStart,
                .DataEnd = directory.DataEnd,
                .IndexAddress = directory.IndexAddress,
                .CallbackAddress = directory.CallbackAddress,
                .ZeroFillSize = directory.ZeroFillSize,
            };
            return {};
        }

        /// Finds a range of the headers by its guest address, the headers being at the
        /// base address.
        ///
        /// @param address The range's guest address.
        /// @param size Its size.
        /// @return The range's bytes, or null where it is not wholly in the headers.
        const std::byte* GetHeaderData(guest::Address address, std::uint64_t size) const
        {
            if (address < header.BaseAddress || address - header.BaseAddress + size > header.HeaderSize)
            {
                return nullptr;
            }
            return file.bytes.data() + (address - header.BaseAddress);
        }

        /// Reads data the file holds at a guest address, from the headers or a section.
        ///
        /// @param address The data's guest address.
        /// @param out Where to copy it.
        /// @param size How many bytes to copy.
        /// @return Whether the file holds all of them: false for zero-filled memory.
        bool ReadImage(guest::Address address, void* out, std::size_t size) const
        {
            if (const std::byte* data = GetHeaderData(address, size))
            {
                std::memcpy(out, data, size);
                return true;
            }
            for (const Section& section : file.sections)
            {
                if (address >= section.VirtualAddress && std::uint64_t(address - section.VirtualAddress) + size <= section.RawSize)
                {
                    std::memcpy(out, file.bytes.data() + section.RawOffset + (address - section.VirtualAddress), size);
                    return true;
                }
            }
            return false;
        }

        /// Finds the section a guest address is in, zero-filled part included.
        ///
        /// @param address The guest address.
        /// @return The section, or null where it is in none.
        const Section* FindSection(guest::Address address) const
        {
            for (const Section& section : file.sections)
            {
                if (address >= section.VirtualAddress && address - section.VirtualAddress < section.VirtualSize)
                {
                    return &section;
                }
            }
            return nullptr;
        }

        /// Reads a NUL-terminated name in the headers.
        ///
        /// @param address The name's guest address.
        /// @return The name, or an empty one where it is not in the headers.
        std::string ReadName(guest::Address address) const
        {
            if (address < header.BaseAddress || address - header.BaseAddress >= header.HeaderSize)
            {
                return {};
            }
            const auto* begin = reinterpret_cast<const char*>(file.bytes.data() + (address - header.BaseAddress));
            return std::string(begin, strnlen(begin, header.HeaderSize - (address - header.BaseAddress)));
        }

        File& file;                            ///< The File being filled in.
        layout::ImageHeader header{};          ///< A copy of the main header.
        guest::Address kernelThunkAddress = 0; ///< The decoded kernel thunk table address.
    };

    Result<File> File::Open(const std::filesystem::path& path)
    {
        std::ifstream stream(path, std::ios::binary | std::ios::ate);
        if (!stream)
        {
            return fail(ErrorCode::FileNotReadable, std::format("cannot open {}", path.string()));
        }
        const std::streamoff size = stream.tellg();
        if (size < 0 || std::uint64_t(size) > std::numeric_limits<std::uint32_t>::max())
        {
            return fail(ErrorCode::FileNotReadable, std::format("cannot size {}", path.string()));
        }
        std::vector<std::byte> bytes(static_cast<std::size_t>(size));
        stream.seekg(0);
        if (!stream.read(reinterpret_cast<char*>(bytes.data()), size))
        {
            return fail(ErrorCode::FileNotReadable, std::format("cannot read {}", path.string()));
        }
        return Parse(std::move(bytes));
    }

    Result<File> File::Parse(std::vector<std::byte> bytes)
    {
        File file;
        file.bytes = std::move(bytes);
        if (auto result = Parser(file).Parse(); !result)
        {
            return std::unexpected(std::move(result.error()));
        }
        return file;
    }
}

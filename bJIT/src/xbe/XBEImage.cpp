#include <bjit/xbe/XBEImage.hpp>

#include "xbe/XBELayout.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <format>
#include <fstream>
#include <limits>

namespace bjit
{
    // Reads the on-disk structures of an image into an XBEImage, validating every range.
    class XBEParser
    {
    public:
        explicit XBEParser(XBEImage& image) :
            m_Image(image)
        {
        }

        Result<void> parse()
        {
            if (m_Image.m_File.size() < sizeof(xbe::ImageHeader))
            {
                return fail(ErrorCode::InvalidImage, "file is smaller than an XBE header");
            }
            std::memcpy(&m_Header, m_Image.m_File.data(), sizeof(m_Header));
            if (m_Header.Magic != xbe::Magic)
            {
                return fail(ErrorCode::InvalidImage, "missing XBEH signature");
            }
            if (auto result = parseLayout(); !result)
            {
                return result;
            }
            if (auto result = parseSections(); !result)
            {
                return result;
            }
            if (auto result = parseAddresses(); !result)
            {
                return result;
            }
            if (auto result = parseCertificate(); !result)
            {
                return result;
            }
            if (auto result = parseLibraries(); !result)
            {
                return result;
            }
            if (auto result = parseKernelImports(); !result)
            {
                return result;
            }
            return parseTLSDirectory();
        }

    private:
        static constexpr Address s_UserSpaceEnd = 0x80000000;
        static constexpr std::uint32_t s_MaxSections = 256;
        static constexpr std::uint32_t s_MaxKernelImports = 1024;

        Result<void> parseLayout()
        {
            const std::uint64_t imageEnd = std::uint64_t(m_Header.BaseAddress) + m_Header.ImageSize;
            if (m_Header.BaseAddress == 0 || m_Header.BaseAddress % 0x1000 != 0 || imageEnd > s_UserSpaceEnd)
            {
                return fail(ErrorCode::InvalidImage, std::format("image range {:#x}+{:#x} is outside guest memory", m_Header.BaseAddress, m_Header.ImageSize));
            }
            if (m_Header.HeaderSize < sizeof(xbe::ImageHeader) || m_Header.HeaderSize > m_Image.m_File.size() || m_Header.HeaderSize > m_Header.ImageSize)
            {
                return fail(ErrorCode::InvalidImage, std::format("invalid header size {:#x}", m_Header.HeaderSize));
            }
            m_Image.m_BaseAddress = m_Header.BaseAddress;
            m_Image.m_ImageSize = m_Header.ImageSize;
            m_Image.m_HeaderSize = m_Header.HeaderSize;
            m_Image.m_StackCommit = m_Header.StackCommit;
            return {};
        }

        Result<void> parseSections()
        {
            if (m_Header.SectionCount == 0 || m_Header.SectionCount > s_MaxSections)
            {
                return fail(ErrorCode::InvalidImage, std::format("invalid section count {}", m_Header.SectionCount));
            }
            const std::byte* headers = headerData(m_Header.SectionHeadersAddress, m_Header.SectionCount * sizeof(xbe::SectionHeader));
            if (!headers)
            {
                return fail(ErrorCode::InvalidImage, "section headers lie outside the image headers");
            }
            const std::uint64_t imageEnd = std::uint64_t(m_Header.BaseAddress) + m_Header.ImageSize;
            for (std::uint32_t i = 0; i < m_Header.SectionCount; i++)
            {
                xbe::SectionHeader header;
                std::memcpy(&header, headers + i * sizeof(header), sizeof(header));

                XBESection section{
                    .Name = readName(header.NameAddress),
                    .VirtualAddress = header.VirtualAddress,
                    .VirtualSize = header.VirtualSize,
                    .RawOffset = header.RawOffset,
                    .RawSize = header.RawSize,
                    .Flags = header.Flags,
                };
                if (section.VirtualAddress < m_Header.BaseAddress + m_Header.HeaderSize || std::uint64_t(section.VirtualAddress) + section.VirtualSize > imageEnd)
                {
                    return fail(ErrorCode::InvalidImage, std::format("section {} lies outside the image", section.Name));
                }
                if (std::uint64_t(section.RawOffset) + section.RawSize > m_Image.m_File.size())
                {
                    return fail(ErrorCode::InvalidImage, std::format("section {} extends past the end of the file", section.Name));
                }
                // Data beyond the virtual size is not part of the section.
                section.RawSize = std::min(section.RawSize, section.VirtualSize);
                m_Image.m_Sections.push_back(std::move(section));
            }
            return {};
        }

        // The entry point and kernel thunk address are encoded with one of three key sets.
        Result<void> parseAddresses()
        {
            constexpr std::array<std::pair<XBEKind, xbe::AddressKeys>, 3> keySets{ {
                { XBEKind::Retail, xbe::RetailKeys },
                { XBEKind::Debug, xbe::DebugKeys },
                { XBEKind::Chihiro, xbe::ChihiroKeys },
            } };
            for (const auto& [kind, keys] : keySets)
            {
                const Address entryPoint = m_Header.EncodedEntryPoint ^ keys.EntryPoint;
                const Address kernelThunk = m_Header.EncodedKernelThunkAddress ^ keys.KernelThunk;
                const XBESection* entrySection = findSection(entryPoint);
                if (entrySection && entrySection->has(XBESectionFlags::Executable) && findSection(kernelThunk))
                {
                    m_Image.m_Kind = kind;
                    m_Image.m_EntryPoint = entryPoint;
                    m_KernelThunkAddress = kernelThunk;
                    return {};
                }
            }
            return fail(ErrorCode::UnsupportedImage, "the entry point matches no known key set");
        }

        Result<void> parseCertificate()
        {
            const std::byte* data = headerData(m_Header.CertificateAddress, sizeof(xbe::Certificate));
            if (!data)
            {
                return fail(ErrorCode::InvalidImage, "certificate lies outside the image headers");
            }
            xbe::Certificate certificate;
            std::memcpy(&certificate, data, sizeof(certificate));
            m_Image.m_TitleID = certificate.TitleID;
            for (char16_t character : certificate.TitleName)
            {
                if (character == 0)
                {
                    break;
                }
                m_Image.m_TitleName.push_back(character);
            }
            return {};
        }

        Result<void> parseLibraries()
        {
            if (m_Header.LibraryCount == 0)
            {
                return {};
            }
            const std::byte* data = headerData(m_Header.LibrariesAddress, std::uint64_t(m_Header.LibraryCount) * sizeof(xbe::LibraryVersion));
            if (!data)
            {
                return fail(ErrorCode::InvalidImage, "library versions lie outside the image headers");
            }
            for (std::uint32_t i = 0; i < m_Header.LibraryCount; i++)
            {
                xbe::LibraryVersion version;
                std::memcpy(&version, data + i * sizeof(version), sizeof(version));
                m_Image.m_Libraries.push_back({
                    .Name = std::string(version.Name, strnlen(version.Name, sizeof(version.Name))),
                    .Major = version.Major,
                    .Minor = version.Minor,
                    .Build = version.Build,
                    .Debug = (version.Flags & 0x8000) != 0,
                });
            }
            return {};
        }

        Result<void> parseKernelImports()
        {
            for (std::uint32_t i = 0;; i++)
            {
                if (i == s_MaxKernelImports)
                {
                    return fail(ErrorCode::InvalidImage, "kernel thunk table has no terminator");
                }
                const Address slot = m_KernelThunkAddress + i * 4;
                std::uint32_t entry;
                if (!readImage(slot, &entry, sizeof(entry)))
                {
                    return fail(ErrorCode::InvalidImage, "kernel thunk table runs past its section data");
                }
                if (entry == 0)
                {
                    return {};
                }
                if ((entry & xbe::ImportByOrdinal) == 0)
                {
                    return fail(ErrorCode::UnsupportedImage, std::format("kernel import at {:#x} is not by ordinal", slot));
                }
                m_Image.m_KernelImports.push_back({ slot, entry & ~xbe::ImportByOrdinal });
            }
        }

        Result<void> parseTLSDirectory()
        {
            if (m_Header.TLSAddress == 0)
            {
                return {};
            }
            xbe::TLSDirectory directory;
            if (!readImage(m_Header.TLSAddress, &directory, sizeof(directory)))
            {
                return fail(ErrorCode::InvalidImage, "TLS directory lies outside the image data");
            }
            m_Image.m_TLSDirectory = XBETLSDirectory{
                .DataStart = directory.DataStart,
                .DataEnd = directory.DataEnd,
                .IndexAddress = directory.IndexAddress,
                .CallbackAddress = directory.CallbackAddress,
                .ZeroFillSize = directory.ZeroFillSize,
            };
            return {};
        }

        // Header structures are addressed as mapped at the base address.
        const std::byte* headerData(Address address, std::uint64_t size) const
        {
            if (address < m_Header.BaseAddress || address - m_Header.BaseAddress + size > m_Header.HeaderSize)
            {
                return nullptr;
            }
            return m_Image.m_File.data() + (address - m_Header.BaseAddress);
        }

        // Reads initialized image data at a guest address, from the headers or a section's file data.
        bool readImage(Address address, void* out, std::size_t size) const
        {
            if (const std::byte* data = headerData(address, size))
            {
                std::memcpy(out, data, size);
                return true;
            }
            for (const XBESection& section : m_Image.m_Sections)
            {
                if (address >= section.VirtualAddress && std::uint64_t(address - section.VirtualAddress) + size <= section.RawSize)
                {
                    std::memcpy(out, m_Image.m_File.data() + section.RawOffset + (address - section.VirtualAddress), size);
                    return true;
                }
            }
            return false;
        }

        const XBESection* findSection(Address address) const
        {
            for (const XBESection& section : m_Image.m_Sections)
            {
                if (address >= section.VirtualAddress && address - section.VirtualAddress < section.VirtualSize)
                {
                    return &section;
                }
            }
            return nullptr;
        }

        std::string readName(Address address) const
        {
            if (address < m_Header.BaseAddress || address - m_Header.BaseAddress >= m_Header.HeaderSize)
            {
                return {};
            }
            const auto* begin = reinterpret_cast<const char*>(m_Image.m_File.data() + (address - m_Header.BaseAddress));
            return std::string(begin, strnlen(begin, m_Header.HeaderSize - (address - m_Header.BaseAddress)));
        }

        XBEImage& m_Image;
        xbe::ImageHeader m_Header{};
        Address m_KernelThunkAddress = 0;
    };

    Result<XBEImage> XBEImage::open(const std::filesystem::path& path)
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
        std::vector<std::byte> file(static_cast<std::size_t>(size));
        stream.seekg(0);
        if (!stream.read(reinterpret_cast<char*>(file.data()), size))
        {
            return fail(ErrorCode::FileNotReadable, std::format("cannot read {}", path.string()));
        }
        return parse(std::move(file));
    }

    Result<XBEImage> XBEImage::parse(std::vector<std::byte> file)
    {
        XBEImage image;
        image.m_File = std::move(file);
        if (auto result = XBEParser(image).parse(); !result)
        {
            return std::unexpected(std::move(result.error()));
        }
        return image;
    }
}

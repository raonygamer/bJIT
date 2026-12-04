#pragma once

#include <bjit/Error.hpp>
#include <bjit/Export.hpp>
#include <bjit/Memory.hpp>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace bjit
{
    // Which key set encodes the entry point and kernel thunk address.
    enum class XBEKind
    {
        Retail,
        Debug,
        Chihiro
    };

    enum class XBESectionFlags : std::uint32_t
    {
        Writable = 0x01,
        Preload = 0x02,
        Executable = 0x04,
        InsertedFile = 0x08,
        HeadPageReadOnly = 0x10,
        TailPageReadOnly = 0x20
    };

    struct XBESection
    {
        std::string Name;
        Address VirtualAddress;
        std::uint32_t VirtualSize;
        std::uint32_t RawOffset;
        std::uint32_t RawSize;
        std::uint32_t Flags;

        bool has(XBESectionFlags flag) const noexcept
        {
            return (Flags & static_cast<std::uint32_t>(flag)) != 0;
        }
    };

    struct XBELibrary
    {
        std::string Name;
        std::uint16_t Major;
        std::uint16_t Minor;
        std::uint16_t Build;
        bool Debug;
    };

    // One slot of the kernel thunk table, which the title calls through.
    struct XBEKernelImport
    {
        Address Slot;
        std::uint32_t Ordinal;
    };

    struct XBETLSDirectory
    {
        Address DataStart;
        Address DataEnd;
        Address IndexAddress;
        Address CallbackAddress;
        std::uint32_t ZeroFillSize;
    };

    // A parsed .xbe file. Holds the file contents for sections that load later.
    class XBEImage
    {
    public:
        BJIT_API static Result<XBEImage> open(const std::filesystem::path& path);
        BJIT_API static Result<XBEImage> parse(std::vector<std::byte> file);

        Address baseAddress() const noexcept
        {
            return m_BaseAddress;
        }

        std::uint32_t imageSize() const noexcept
        {
            return m_ImageSize;
        }

        Address entryPoint() const noexcept
        {
            return m_EntryPoint;
        }

        XBEKind kind() const noexcept
        {
            return m_Kind;
        }

        std::uint32_t titleID() const noexcept
        {
            return m_TitleID;
        }

        const std::u16string& titleName() const noexcept
        {
            return m_TitleName;
        }

        std::uint32_t stackCommit() const noexcept
        {
            return m_StackCommit;
        }

        std::span<const XBESection> sections() const noexcept
        {
            return m_Sections;
        }

        std::span<const XBELibrary> libraries() const noexcept
        {
            return m_Libraries;
        }

        std::span<const XBEKernelImport> kernelImports() const noexcept
        {
            return m_KernelImports;
        }

        const std::optional<XBETLSDirectory>& tlsDirectory() const noexcept
        {
            return m_TLSDirectory;
        }

        // The headers, which the title finds mapped at its base address.
        std::span<const std::byte> headerData() const noexcept
        {
            return std::span(m_File).first(m_HeaderSize);
        }

        // The file data of a section, which may be shorter than its virtual size.
        std::span<const std::byte> sectionData(std::size_t index) const noexcept
        {
            const XBESection& section = m_Sections[index];
            return std::span(m_File).subspan(section.RawOffset, section.RawSize);
        }

    private:
        XBEImage() = default;

        std::vector<std::byte> m_File;
        Address m_BaseAddress = 0;
        std::uint32_t m_ImageSize = 0;
        std::uint32_t m_HeaderSize = 0;
        Address m_EntryPoint = 0;
        XBEKind m_Kind = XBEKind::Retail;
        std::uint32_t m_TitleID = 0;
        std::u16string m_TitleName;
        std::uint32_t m_StackCommit = 0;
        std::vector<XBESection> m_Sections;
        std::vector<XBELibrary> m_Libraries;
        std::vector<XBEKernelImport> m_KernelImports;
        std::optional<XBETLSDirectory> m_TLSDirectory;

        friend class XBEParser;
    };
}

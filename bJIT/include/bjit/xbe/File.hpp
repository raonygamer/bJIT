#pragma once

#include <bjit/Error.hpp>
#include <bjit/Export.hpp>
#include <bjit/guest/Memory.hpp>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <vector>

/// The Xbox executable format: an .xbe file as it is on disk, and the program it describes
/// placed in guest memory.
namespace bjit::xbe
{
    /// The kind of build an executable is, told apart by the keys that encode its entry
    /// point and kernel thunk table address.
    enum class Kind
    {
        Retail,  ///< A game as sold, as BLACK is.
        Debug,   ///< A build for development kits.
        Chihiro, ///< A build for Sega's arcade board, which is built on Xbox hardware.
    };

    /// The flags of a section, as its header has them.
    enum class SectionFlags : std::uint32_t
    {
        Writable = 0x01,         ///< The guest may write to it.
        Preload = 0x02,          ///< Loaded with the executable, not later by the guest.
        Executable = 0x04,       ///< It holds code.
        InsertedFile = 0x08,     ///< Data appended to the executable, loaded only on request.
        HeadPageReadOnly = 0x10, ///< Its first page is read-only.
        TailPageReadOnly = 0x20, ///< Its last page is read-only.
    };

    /// One section of an executable: a range of the program in guest memory, and the part
    /// of the file that fills it.
    struct Section
    {
        std::string Name;              ///< As the section header names it, such as `.text`.
        guest::Address VirtualAddress; ///< Where it starts in guest memory.
        std::uint32_t VirtualSize;     ///< Its size in memory; zeros fill what the file leaves.
        std::uint32_t RawOffset;       ///< Where its data starts in the file.
        std::uint32_t RawSize;         ///< How much of it the file holds, at most VirtualSize.
        std::uint32_t Flags;           ///< SectionFlags, combined.

        /// Whether the section has a flag.
        ///
        /// @param flag The flag to test.
        /// @return True where Flags includes @p flag.
        bool Has(SectionFlags flag) const noexcept
        {
            return (Flags & static_cast<std::uint32_t>(flag)) != 0;
        }
    };

    /// An XDK library the executable was linked with, such as `XAPILIB` 1.0.5849.
    struct Library
    {
        std::string Name;    ///< Up to eight characters.
        std::uint16_t Major; ///< The major version.
        std::uint16_t Minor; ///< The minor version.
        std::uint16_t Build; ///< The XDK build, 5849 for every library BLACK uses.
        bool Debug;          ///< Whether it is the library's debug build.
    };

    /// One entry of the kernel thunk table, which the guest calls kernel functions through.
    struct KernelImport
    {
        guest::Address Slot;   ///< The entry's guest address, which holds the function's address once bound.
        std::uint32_t Ordinal; ///< The kernel export it names.
    };

    /// The template of the data each guest thread has for itself, which FS-relative code
    /// finds through the thread's control region.
    struct TLSDirectory
    {
        guest::Address DataStart;       ///< Where the initialized data to copy for each thread starts.
        guest::Address DataEnd;         ///< Where that data ends.
        guest::Address IndexAddress;    ///< Where the loader stores the executable's TLS index.
        guest::Address CallbackAddress; ///< The callbacks to run for each thread, or 0.
        std::uint32_t ZeroFillSize;     ///< How many zero bytes follow the data for each thread.
    };

    /// An .xbe file as it is on disk: read whole, validated, and described.
    ///
    /// Only open and parse make one, and only from a file that validates, so every File
    /// describes a well-formed executable: each address and size it holds lies within the
    /// file and the image. It keeps the file's bytes, which Image copies into guest memory
    /// as sections load.
    class File
    {
    public:
        /// Reads and parses an .xbe file.
        ///
        /// @param path The file to read.
        /// @return The parsed file, or FileNotReadable where it cannot be read, and the
        ///         errors of parse where it does not validate.
        BJIT_API static Result<File> Open(const std::filesystem::path& path);

        /// Parses the bytes of an .xbe file.
        ///
        /// @param bytes The whole file, which the result keeps.
        /// @return The parsed file, InvalidImage where the bytes are not a well-formed
        ///         executable, or UnsupportedImage where they use what bJIT does not
        ///         support, such as kernel imports by name.
        BJIT_API static Result<File> Parse(std::vector<std::byte> bytes);

        /// @return Where the executable expects to be in guest memory: 0x10000 for every
        ///         Xbox executable.
        guest::Address GetBaseAddress() const noexcept
        {
            return baseAddress;
        }

        /// @return The size of the executable in guest memory, headers and sections.
        std::uint32_t GetImageSize() const noexcept
        {
            return imageSize;
        }

        /// @return The guest address the executable starts at, decoded.
        guest::Address GetEntryPoint() const noexcept
        {
            return entryPoint;
        }

        /// @return The kind of build, as its keys tell.
        Kind GetKind() const noexcept
        {
            return kind;
        }

        /// @return The title's ID, from its certificate: 0x45410083 for BLACK.
        std::uint32_t GetTitleID() const noexcept
        {
            return titleID;
        }

        /// @return The title's name, from its certificate.
        const std::u16string& GetTitleName() const noexcept
        {
            return titleName;
        }

        /// @return The size of the main thread's stack.
        std::uint32_t GetStackCommit() const noexcept
        {
            return stackCommit;
        }

        /// @return The sections, in the order of the section headers.
        std::span<const Section> GetSections() const noexcept
        {
            return sections;
        }

        /// @return The XDK libraries the executable was linked with.
        std::span<const Library> GetLibraries() const noexcept
        {
            return libraries;
        }

        /// @return The kernel thunk table's entries, in order.
        std::span<const KernelImport> GetKernelImports() const noexcept
        {
            return kernelImports;
        }

        /// @return The TLS directory, where the executable has one.
        const std::optional<TLSDirectory>& GetTLSDirectory() const noexcept
        {
            return tlsDirectory;
        }

        /// @return The headers' bytes, which the guest finds at the base address.
        std::span<const std::byte> GetHeaderData() const noexcept
        {
            return std::span(bytes).first(headerSize);
        }

        /// The bytes the file holds for a section.
        ///
        /// @param index The section's index in GetSections.
        /// @return Its data, which may be shorter than its virtual size.
        std::span<const std::byte> GetSectionData(std::size_t index) const noexcept
        {
            const Section& section = sections[index];
            return std::span(bytes).subspan(section.RawOffset, section.RawSize);
        }

    private:
        File() = default;

        std::vector<std::byte> bytes;             ///< The whole file.
        guest::Address baseAddress = 0;           ///< See GetBaseAddress.
        std::uint32_t imageSize = 0;              ///< See GetImageSize.
        std::uint32_t headerSize = 0;             ///< How many bytes of the file the headers take.
        guest::Address entryPoint = 0;            ///< See GetEntryPoint.
        Kind kind = Kind::Retail;                 ///< See GetKind.
        std::uint32_t titleID = 0;                ///< See GetTitleID.
        std::u16string titleName;                 ///< See GetTitleName.
        std::uint32_t stackCommit = 0;            ///< See GetStackCommit.
        std::vector<Section> sections;            ///< See GetSections.
        std::vector<Library> libraries;           ///< See GetLibraries.
        std::vector<KernelImport> kernelImports;  ///< See GetKernelImports.
        std::optional<TLSDirectory> tlsDirectory; ///< See GetTLSDirectory.

        friend class Parser;
    };
}

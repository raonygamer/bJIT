#pragma once

#include <bjit/guest/Memory.hpp>

#include <cstddef>
#include <cstdint>

/// The structures of an .xbe file as they are on disk, which the parser copies out of the
/// file's bytes.
///
/// Offsets follow the format as the Xbox homebrew community documents it (Caustik's XBE
/// file format notes, and the Xbox Dev Wiki's XBE page), and match retail executables of
/// XDK 4627 to 5849. Addresses in them are guest addresses, with the headers at the base
/// address.
namespace bjit::xbe::layout
{
    /// The first four bytes of every .xbe file, "XBEH", read as a little-endian number.
    constexpr std::uint32_t Magic = 0x48454258;

    /// The keys a kind of build encodes its entry point and kernel thunk table address
    /// with, by XOR.
    struct AddressKeys
    {
        std::uint32_t EntryPoint;  ///< XORed with the encoded entry point.
        std::uint32_t KernelThunk; ///< XORed with the encoded kernel thunk table address.
    };

    /// A retail build's keys.
    constexpr AddressKeys RetailKeys{ 0xA8FC57AB, 0x5B6D40B6 };
    /// A debug build's keys.
    constexpr AddressKeys DebugKeys{ 0x94859D4B, 0xEFB1F152 };
    /// A Chihiro build's keys.
    constexpr AddressKeys ChihiroKeys{ 0x40B5C16E, 0x2290059D };

    /// The main header, at the start of the file.
    struct ImageHeader
    {
        std::uint32_t Magic;                        ///< See layout::Magic.
        std::uint8_t Signature[256];                ///< RSA signature of the headers.
        guest::Address BaseAddress;                 ///< Where the headers and sections go.
        std::uint32_t HeaderSize;                   ///< The size of all headers.
        std::uint32_t ImageSize;                    ///< The size of the image in memory.
        std::uint32_t ImageHeaderSize;              ///< The size of this header.
        std::uint32_t TimeDate;                     ///< When it was built.
        guest::Address CertificateAddress;          ///< Where the Certificate is.
        std::uint32_t SectionCount;                 ///< How many SectionHeaders there are.
        guest::Address SectionHeadersAddress;       ///< Where the SectionHeaders are.
        std::uint32_t InitFlags;                    ///< How the kernel prepares memory before starting it.
        std::uint32_t EncodedEntryPoint;            ///< The entry point, XORed with a key.
        guest::Address TLSAddress;                  ///< Where the TLSDirectory is, or 0.
        std::uint32_t StackCommit;                  ///< The main thread's stack size.
        std::uint32_t HeapReserve;                  ///< From the PE file it was converted from.
        std::uint32_t HeapCommit;                   ///< From the PE file.
        guest::Address PEBaseAddress;               ///< From the PE file.
        std::uint32_t PEImageSize;                  ///< From the PE file.
        std::uint32_t PEChecksum;                   ///< From the PE file.
        std::uint32_t PETimeDate;                   ///< From the PE file.
        guest::Address DebugPathAddress;            ///< The build's path, as a string.
        guest::Address DebugFileNameAddress;        ///< The build's file name, as a string.
        guest::Address DebugUnicodeFileNameAddress; ///< The build's file name, in UTF-16.
        std::uint32_t EncodedKernelThunkAddress;    ///< The kernel thunk table's address, XORed with a key.
        guest::Address NonKernelImportsAddress;     ///< Imports from other executables; none in games.
        std::uint32_t LibraryCount;                 ///< How many LibraryVersions there are.
        guest::Address LibrariesAddress;            ///< Where the LibraryVersions are.
        guest::Address KernelLibraryAddress;        ///< The kernel library's LibraryVersion.
        guest::Address XAPILibraryAddress;          ///< XAPI's LibraryVersion.
        guest::Address LogoAddress;                 ///< The Microsoft logo shown at boot, compressed.
        std::uint32_t LogoSize;                     ///< Its size.
    };

    static_assert(offsetof(ImageHeader, BaseAddress) == 0x104);
    static_assert(offsetof(ImageHeader, EncodedEntryPoint) == 0x128);
    static_assert(offsetof(ImageHeader, StackCommit) == 0x130);
    static_assert(offsetof(ImageHeader, EncodedKernelThunkAddress) == 0x158);
    static_assert(sizeof(ImageHeader) == 0x178);

    /// The start of the certificate: the parts bJIT reads.
    struct Certificate
    {
        std::uint32_t Size;     ///< The certificate's whole size.
        std::uint32_t TimeDate; ///< When it was signed.
        std::uint32_t TitleID;  ///< The title's ID.
        char16_t TitleName[40]; ///< The title's name, NUL-terminated where shorter.
    };

    static_assert(offsetof(Certificate, TitleName) == 0x0C);
    static_assert(sizeof(Certificate) == 0x5C);

    /// One section's header.
    struct SectionHeader
    {
        std::uint32_t Flags;                      ///< SectionFlags, combined.
        guest::Address VirtualAddress;            ///< Where the section starts in memory.
        std::uint32_t VirtualSize;                ///< Its size in memory.
        std::uint32_t RawOffset;                  ///< Where its data starts in the file.
        std::uint32_t RawSize;                    ///< How much data the file holds for it.
        guest::Address NameAddress;               ///< Its name, as a string.
        std::uint32_t ReferenceCount;             ///< How many times it is loaded; for the kernel.
        guest::Address HeadReferenceCountAddress; ///< The count of its first page, shared with the section before.
        guest::Address TailReferenceCountAddress; ///< The count of its last page, shared with the section after.
        std::uint8_t Digest[20];                  ///< SHA-1 of its data.
    };

    static_assert(sizeof(SectionHeader) == 0x38);

    /// One XDK library the executable was linked with.
    struct LibraryVersion
    {
        char Name[8];        ///< NUL-terminated where shorter.
        std::uint16_t Major; ///< The major version.
        std::uint16_t Minor; ///< The minor version.
        std::uint16_t Build; ///< The XDK build.
        std::uint16_t Flags; ///< QFE in bits 0-12, approval in 13-14, debug in 15.
    };

    static_assert(sizeof(LibraryVersion) == 0x10);

    /// The TLS directory: the template of each thread's own data.
    struct TLSDirectory
    {
        guest::Address DataStart;       ///< Where the initialized data starts.
        guest::Address DataEnd;         ///< Where it ends.
        guest::Address IndexAddress;    ///< Where the loader stores the TLS index.
        guest::Address CallbackAddress; ///< The callbacks to run for each thread, or 0.
        std::uint32_t ZeroFillSize;     ///< Zero bytes after the data.
        std::uint32_t Characteristics;  ///< Unused.
    };

    static_assert(sizeof(TLSDirectory) == 0x18);

    /// The bit of a kernel thunk table entry that says it names its export by ordinal.
    constexpr std::uint32_t ImportByOrdinal = 0x80000000;
}

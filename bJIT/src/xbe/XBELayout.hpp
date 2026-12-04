#pragma once

#include <bjit/Memory.hpp>

#include <cstddef>
#include <cstdint>

// On-disk XBE structures. Offsets follow the XBE format as documented by the Xbox homebrew
// community (Caustik's XBE file format notes) and match retail images of XDK 4627-5849.
namespace bjit::xbe
{
    constexpr std::uint32_t Magic = 0x48454258; // "XBEH"

    // Keys that encode the entry point and the kernel thunk table address.
    struct AddressKeys
    {
        std::uint32_t EntryPoint;
        std::uint32_t KernelThunk;
    };

    constexpr AddressKeys RetailKeys{ 0xA8FC57AB, 0x5B6D40B6 };
    constexpr AddressKeys DebugKeys{ 0x94859D4B, 0xEFB1F152 };
    constexpr AddressKeys ChihiroKeys{ 0x40B5C16E, 0x2290059D };

    struct ImageHeader
    {
        std::uint32_t Magic;
        std::uint8_t Signature[256];
        Address BaseAddress;
        std::uint32_t HeaderSize;
        std::uint32_t ImageSize;
        std::uint32_t ImageHeaderSize;
        std::uint32_t TimeDate;
        Address CertificateAddress;
        std::uint32_t SectionCount;
        Address SectionHeadersAddress;
        std::uint32_t InitFlags;
        std::uint32_t EncodedEntryPoint;
        Address TLSAddress;
        std::uint32_t StackCommit;
        std::uint32_t HeapReserve;
        std::uint32_t HeapCommit;
        Address PEBaseAddress;
        std::uint32_t PEImageSize;
        std::uint32_t PEChecksum;
        std::uint32_t PETimeDate;
        Address DebugPathAddress;
        Address DebugFileNameAddress;
        Address DebugUnicodeFileNameAddress;
        std::uint32_t EncodedKernelThunkAddress;
        Address NonKernelImportsAddress;
        std::uint32_t LibraryCount;
        Address LibrariesAddress;
        Address KernelLibraryAddress;
        Address XAPILibraryAddress;
        Address LogoAddress;
        std::uint32_t LogoSize;
    };

    static_assert(offsetof(ImageHeader, BaseAddress) == 0x104);
    static_assert(offsetof(ImageHeader, EncodedEntryPoint) == 0x128);
    static_assert(offsetof(ImageHeader, StackCommit) == 0x130);
    static_assert(offsetof(ImageHeader, EncodedKernelThunkAddress) == 0x158);
    static_assert(sizeof(ImageHeader) == 0x178);

    struct Certificate
    {
        std::uint32_t Size;
        std::uint32_t TimeDate;
        std::uint32_t TitleID;
        char16_t TitleName[40];
    };

    static_assert(offsetof(Certificate, TitleName) == 0x0C);
    static_assert(sizeof(Certificate) == 0x5C);

    struct SectionHeader
    {
        std::uint32_t Flags;
        Address VirtualAddress;
        std::uint32_t VirtualSize;
        std::uint32_t RawOffset;
        std::uint32_t RawSize;
        Address NameAddress;
        std::uint32_t ReferenceCount;
        Address HeadReferenceCountAddress;
        Address TailReferenceCountAddress;
        std::uint8_t Digest[20];
    };

    static_assert(sizeof(SectionHeader) == 0x38);

    struct LibraryVersion
    {
        char Name[8];
        std::uint16_t Major;
        std::uint16_t Minor;
        std::uint16_t Build;
        std::uint16_t Flags; // QFE in bits 0-12, approval in 13-14, debug in 15
    };

    static_assert(sizeof(LibraryVersion) == 0x10);

    struct TLSDirectory
    {
        Address DataStart;
        Address DataEnd;
        Address IndexAddress;
        Address CallbackAddress;
        std::uint32_t ZeroFillSize;
        std::uint32_t Characteristics;
    };

    static_assert(sizeof(TLSDirectory) == 0x18);

    // A kernel thunk entry names an export by ordinal.
    constexpr std::uint32_t ImportByOrdinal = 0x80000000;
}

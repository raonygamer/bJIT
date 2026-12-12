#pragma once

#include <bjit/guest/Memory.hpp>

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace bjit::tests
{
    /// A small retail XBE built in memory, so tests need no game media.
    ///
    /// It has three sections, .text, .data and OPTIONAL, imports kernel ordinals 1 and 49
    /// and has a TLS directory in .data.
    struct SyntheticXBE
    {
        static constexpr guest::Address BaseAddress = 0x10000; ///< Where the image loads.
        static constexpr guest::Address TextAddress = 0x11000; ///< Where .text loads.
        static constexpr std::uint32_t TextSize = 0x100;       ///< .text's size, in memory and in the file.
        /// Where .data loads. Starts on the page where .text ends, as XBE sections commonly do.
        static constexpr guest::Address DataAddress = 0x11100;
        static constexpr std::uint32_t DataVirtualSize = 0x2000;                 ///< .data's size in memory.
        static constexpr guest::Address KernelThunkAddress = DataAddress + 0x10; ///< The kernel thunk table, in .data.
        static constexpr guest::Address TLSAddress = DataAddress + 0x20;         ///< The TLS directory, in .data.
        static constexpr guest::Address OptionalAddress = 0x14000;               ///< Where OPTIONAL, a section not preloaded, loads.
        static constexpr std::uint32_t ImageSize = 0x5000;                       ///< The image's size in memory.
        static constexpr std::uint32_t TitleID = 0x4D530001;                     ///< The certificate's title ID.

        /// Builds the image file. The entry point is the start of .text, which holds code, if
        /// given, or filler.
        ///
        /// @param code Machine code for .text, of which the first TextSize bytes are kept.
        /// @return The XBE file's bytes.
        static std::vector<std::byte> Build(std::span<const std::uint8_t> code = {});
    };
}

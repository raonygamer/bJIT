#pragma once

#include <bjit/guest/Memory.hpp>

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace bjit::benchmarks
{
    /// A retail XBE built in memory around generated code: .text holds the code as given,
    /// placed at TextAddress, and .data a large zeroed area for the code to work on, from
    /// DataAddress, after the kernel thunks and TLS the loader expects.
    struct BenchmarkImage
    {
        static constexpr guest::Address BaseAddress = 0x10000; ///< Where the image loads.
        static constexpr guest::Address TextAddress = 0x11000; ///< Where .text, and so the code, loads.
        /// Where .data loads, above the most code there may be.
        static constexpr guest::Address DataSection = 0x01100000;
        /// The most code .text holds, which ends where .data starts.
        static constexpr std::uint32_t MostCode = DataSection - TextAddress;
        /// Where .data's working area starts, after a page for the kernel thunks and TLS.
        static constexpr guest::Address DataAddress = DataSection + 0x1000;
        /// The working area's size, a power of two.
        static constexpr std::uint32_t DataSize = 32u << 20;

        /// Builds the image file.
        ///
        /// @param code Machine code for .text, at most MostCode bytes.
        /// @return The XBE file's bytes.
        static std::vector<std::byte> Build(std::span<const std::uint8_t> code);
    };
}

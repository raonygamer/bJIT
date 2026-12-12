#pragma once

#include <bjit/guest/Memory.hpp>

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace bjit::benchmarks
{
    // A retail XBE built in memory around generated code: .text holds the code as given,
    // placed at TextAddress, and .data a large zeroed area for the code to work on, from
    // DataAddress, after the kernel thunks and TLS the loader expects.
    struct BenchmarkImage
    {
        static constexpr guest::Address BaseAddress = 0x10000;
        static constexpr guest::Address TextAddress = 0x11000;
        // .data, above the most code there may be, and its working area, whose size is a
        // power of two.
        static constexpr guest::Address DataSection = 0x01100000;
        static constexpr std::uint32_t MostCode = DataSection - TextAddress;
        static constexpr guest::Address DataAddress = DataSection + 0x1000;
        static constexpr std::uint32_t DataSize = 32u << 20;

        static std::vector<std::byte> build(std::span<const std::uint8_t> code);
    };
}

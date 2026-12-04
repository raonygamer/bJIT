#pragma once

#include <bjit/Memory.hpp>

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace bjit::tests
{
    // A small retail XBE built in memory, so tests need no game media.
    struct SyntheticXBE
    {
        static constexpr Address BaseAddress = 0x10000;
        static constexpr Address TextAddress = 0x11000;
        static constexpr std::uint32_t TextSize = 0x100;
        // Starts on the page where .text ends, as XBE sections commonly do.
        static constexpr Address DataAddress = 0x11100;
        static constexpr std::uint32_t DataVirtualSize = 0x2000;
        static constexpr Address KernelThunkAddress = DataAddress + 0x10;
        static constexpr Address TLSAddress = DataAddress + 0x20;
        static constexpr Address OptionalAddress = 0x14000;
        static constexpr std::uint32_t ImageSize = 0x5000;
        static constexpr std::uint32_t TitleID = 0x4D530001;

        // The entry point is the start of .text, which holds code, if given, or filler.
        static std::vector<std::byte> build(std::span<const std::uint8_t> code = {});
    };
}

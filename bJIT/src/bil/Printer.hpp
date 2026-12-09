#pragma once

#include "bil/Block.hpp"

#include <cstdint>
#include <string>

namespace bjit::bil
{
    // A block as text, for logs and code maps: a line per operation, each guest instruction's
    // operations after a line with its address, slots by number and by the layout's name:
    //
    //   ; 0x00011000
    //   %0 = getstate s3 (EBX)
    //   %1 = const.i32 0x4
    //   %2 = add.i32 %0, %1
    //   setstate s3 (EBX), %2
    std::string print(const Block& block);

    // The operation at index, as print writes it, without indent.
    std::string printOperation(const Block& block, std::uint32_t index);
}

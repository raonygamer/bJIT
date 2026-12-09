#pragma once

#include "bil/Block.hpp"

#include <bjit/Error.hpp>
#include <bjit/Memory.hpp>

#include <cstddef>
#include <filesystem>
#include <vector>

namespace bjit
{
    // A block whose lowered run differed from the interpreter's, as a coherence check
    // captures it, for the lowering's tests to run again: its bIL, the guest state it was
    // entered with, and the guest memory the interpreter read or stored, as it was then.
    //
    // Written as opcodes, types and slots by name, so that it reads back whatever their
    // numbers become; other changes to bIL need it captured again.
    struct CapturedBlock
    {
        struct Bytes
        {
            Address At;
            std::vector<std::byte> Data;
        };

        bil::Block Code;
        // A ThreadContext's bytes, of which the guest layout's slots are captured.
        std::vector<std::byte> State;
        // In address order, none overlapping another.
        std::vector<Bytes> Memory;
    };

    // A hash of code's operations, which tells blocks at one address apart: its file is named
    // by its address and this.
    std::uint64_t fingerprint(const bil::Block& code) noexcept;

    Result<void> writeCapturedBlock(const CapturedBlock& block, const std::filesystem::path& path);
    Result<CapturedBlock> readCapturedBlock(const std::filesystem::path& path);
}

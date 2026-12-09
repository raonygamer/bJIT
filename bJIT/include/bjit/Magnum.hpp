#pragma once

#include <bjit/Export.hpp>

#include <cstdint>

// Magnum, bJIT's optimizer: what makes a block run faster on the host without changing what
// the guest sees, and nothing else. It owns:
//
// - bIL's passes, which take a lifted block and leave an equivalent, cheaper one, for every
//   host's lowering and the interpreter alike;
// - when blocks are optimized: as they are first translated, or again in the background
//   once they are entered often;
// - the rewrites of the direct translator's code, such as the one below.
//
// It does not choose host instructions, order them, assign registers or encode them: the
// lowering does, from the block Magnum's passes leave.
//
// The direct translator's rewrite repairs store forwarding on the guest's stack. Code built for the
// console's CPU often writes a vector's lanes to the stack one at a time and reads them
// back with one 16-byte load, which the host cannot forward from the narrower stores and
// stalls on until they reach the cache. The rewrite keeps the stores, also copies each
// stored value into a host register the guest does not have, and builds the load's value
// from those registers, reading from memory only the lanes the block did not store.
namespace bjit::magnum
{
    enum class Mode
    {
        // Blocks are translated as they are.
        Off,
        // Blocks are optimized when they are first translated. The default.
        AtTranslation,
        // Blocks are translated as they are and count how often they are entered; a
        // thread of the Recompiler's translates the hot ones again, optimized, and puts
        // them in place of the first translations while the guest runs. Takes effect for
        // a Recompiler whose guest starts with it set.
        InBackground
    };

    // Chooses how translations made from now on are optimized, for the whole process.
    BJIT_API void setMode(Mode mode) noexcept;
    BJIT_API Mode mode() noexcept;

    // What the translations made so far were given, for the whole process.
    struct Statistics
    {
        // Stack stores whose value was also kept in a register.
        std::uint64_t StashedStores = 0;
        // Stack loads built from those registers.
        std::uint64_t RebuiltLoads = 0;
        // Hot blocks translated again, optimized, in place of their first translations.
        std::uint64_t ReoptimizedBlocks = 0;
    };

    BJIT_API Statistics statistics() noexcept;
}

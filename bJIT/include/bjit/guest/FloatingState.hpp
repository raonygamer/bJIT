#pragma once

#include <bjit/Export.hpp>

#include <array>
#include <cstdint>

/// Host code that uses the x87 where the guest's may be in use.
///
/// Translated code keeps the guest's x87 and MMX registers in the host's, and host code that
/// bJIT runs, bindings and hooks alike, finds them there and must leave them as it finds
/// them: it may use the x87's registers that hold no value. Where the guest's x87 holds
/// values, or MMX's state in which none is free, host code that uses the x87 keeps the
/// guest's aside first and puts it back after, or empties it where the guest needs none of
/// it. An instruction hook may run where either is
/// so; LogCategory::Hooks tells where.
namespace bjit::guest
{
    /// The guest's x87 and MMX registers, kept aside: the x87 part of an XSAVE area.
    struct alignas(64) FloatingState
    {
        /// XSAVE's legacy region and header, of which the x87's part is written.
        std::array<std::uint8_t, 576> Area;
    };

    /// Keeps the guest's x87 and MMX registers, its control word and status among them, in
    /// @p state, and then empties the x87, so that host code may use all of it. Leaves the
    /// XMM registers and MXCSR alone.
    ///
    /// @param state Where they are kept.
    /// @note Needs XSAVE, which every x86-64 processor since 2011 has.
    BJIT_API void SaveFloatingState(FloatingState& state) noexcept;

    /// Puts back the guest's x87 and MMX registers SaveFloatingState kept, in place of what
    /// host code left in the x87. Leaves the XMM registers and MXCSR alone.
    ///
    /// @param state What SaveFloatingState kept.
    BJIT_API void LoadFloatingState(const FloatingState& state) noexcept;

    /// Empties the x87, as EMMS does, so that host code may use all of it, where the guest
    /// needs none of what its x87 and MMX registers hold: as BLACK after Direct3D's two
    /// push-buffer calls, which leave MMX's state behind and none of its values used. The
    /// registers keep their values until host code overwrites them; the guest's x87 is
    /// then empty where it was not.
    BJIT_API void EmptyFloatingState() noexcept;
}

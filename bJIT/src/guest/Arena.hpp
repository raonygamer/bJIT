#pragma once

#include <bjit/Error.hpp>
#include <bjit/guest/Memory.hpp>

#include <cstddef>
#include <cstdint>

namespace bjit::guest
{
    /// Where guest memory is placed in the process and, with based addressing, the 4 GB of
    /// address space it is placed in. Process-wide, as GetBase is.
    ///
    /// Reservations claim their ranges here. With based addressing the arena holds them, so
    /// the claims are what keeps reservations apart; with identity addressing the system
    /// does that, and claims are only counted.
    class Arena
    {
    public:
        /// The guest's address space.
        static constexpr std::uint64_t GuestSize = std::uint64_t{ 1 } << 32;
        /// The guard above the arena: what an address plus a positive 32-bit displacement
        /// can reach, so that such an access past the guest's 4 GB faults instead of
        /// reaching other memory.
        static constexpr std::uint64_t GuardAbove = std::uint64_t{ 1 } << 31;
        /// The guard below the arena, for short negative displacements.
        static constexpr std::uint64_t GuardBelow = 0x10000;
        /// The arena and its guards.
        static constexpr std::uint64_t Span = GuardBelow + GuestSize + GuardAbove;
        /// How far from bJIT's own code translated code is placed, within reach of its
        /// direct branches, whose displacements are 32 bits. The arena is placed beyond.
        static constexpr std::uint64_t CodeReach = 0x60000000;

        /// Chooses the addressing; see SetAddressing.
        ///
        /// @param addressing The choice.
        /// @return Nothing, or AlreadyLoaded once a range is claimed.
        static Result<void> Set(Addressing addressing);

        /// @return The addressing in use: Automatic until it is decided.
        static Addressing GetAddressing() noexcept;

        /// Decides automatic addressing for an image: identity where its range is free,
        /// based otherwise. Does nothing once decided.
        ///
        /// @param base Where the image goes.
        /// @param size Its size.
        /// @return Nothing, or the error of reserving the arena.
        static Result<void> Decide(Address base, std::size_t size);

        /// @return Whether guest memory uses based addressing.
        static bool IsBased() noexcept;

#if defined(__aarch64__)
        /// First valid address for BLACK fields, matching bKRNL's UserBase.
        static constexpr std::size_t FieldLimit = 0x10000;

        /// @return Whether the process owns an inaccessible FieldLimit bytes
        /// immediately above 4 GB for direct identity-addressed field loads.
        static bool HasIdentityGuard() noexcept;
#endif

        /// Claims a range for a reservation, deciding automatic addressing as identity when
        /// nothing has decided it.
        ///
        /// @param base Where the range starts.
        /// @param size Its size.
        /// @return Nothing, or AddressInUse where based addressing has part of it claimed.
        static Result<void> Claim(Address base, std::size_t size);

        /// Gives back the range claimed at an address.
        ///
        /// @param base Where the range starts.
        static void Unclaim(Address base) noexcept;

    private:
        /// Reserves GuestSize aligned to GuestSize, with the guards around it.
        /// Platform-specific.
        ///
        /// @param preferred Where to place it, where that is free.
        /// @return Where it starts, or OutOfMemory.
        static Result<std::uintptr_t> ReserveArena(std::uintptr_t preferred);

        /// Whether a range is free at its own guest address, for Decide. Platform-specific.
        ///
        /// @param base Where it starts.
        /// @param size Its size.
        /// @return True where nothing is mapped in it.
        static bool IsIdentityFree(Address base, std::size_t size) noexcept;

        /// With based addressing, prepares the arena for a reservation of a claimed range:
        /// on Windows, splits it off the arena's placeholder. Called with the claims
        /// locked. Platform-specific.
        ///
        /// @param start The range's process address.
        /// @param size Its size.
        /// @return Nothing, or AddressInUse where it cannot be split off.
        static Result<void> Carve(std::uintptr_t start, std::uint64_t size);

        /// Takes back the unclaimed range around one released: on Windows, joins its
        /// placeholders again. Called with the claims locked. Platform-specific.
        ///
        /// @param start The range's process address.
        /// @param size Its size.
        static void Restore(std::uintptr_t start, std::uint64_t size) noexcept;

        /// Applies an addressing, reserving the arena for based addressing. Called with the
        /// claims locked.
        ///
        /// @param addressing Identity or Based.
        /// @return Nothing, Unsupported for incompatible host pages, or the error
        ///         of reserving the arena.
        static Result<void> Establish(Addressing addressing);
    };
}

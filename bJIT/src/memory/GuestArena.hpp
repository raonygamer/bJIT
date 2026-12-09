#pragma once

#include <bjit/Error.hpp>
#include <bjit/Memory.hpp>

#include <cstddef>
#include <cstdint>

namespace bjit
{
    // How guest memory is placed in the process, and with based addressing, the 4 GB of
    // address space it is placed in; see GuestAddressing. Process-wide, as GuestSpace is.
    //
    // Reservations claim their ranges here. With based addressing the arena holds them,
    // so the claims are what keeps reservations apart; with identity addressing the
    // system does that, and claims are only counted.
    class GuestArena
    {
    public:
        // Above the arena, what an address plus a positive 32-bit displacement can reach,
        // and below it, what a short negative displacement can, so that such accesses past
        // the guest's 4 GB fault instead of reaching other memory.
        static constexpr std::uint64_t GuestSize = std::uint64_t{ 1 } << 32;
        static constexpr std::uint64_t GuardAbove = std::uint64_t{ 1 } << 31;
        static constexpr std::uint64_t GuardBelow = 0x10000;
        // The arena and its guards.
        static constexpr std::uint64_t Span = GuardBelow + GuestSize + GuardAbove;
        // How far from bJIT's own code translated code is placed, within reach of its direct
        // branches: rel32's on amd64, B's 128 MB on aarch64. The arena is placed beyond.
#if defined(__aarch64__) || defined(_M_ARM64)
        static constexpr std::uint64_t CodeReach = 0x7800000;
#else
        static constexpr std::uint64_t CodeReach = 0x60000000;
#endif

        static Result<void> set(GuestAddressing addressing);
        static GuestAddressing addressing() noexcept;

        // Decides automatic addressing for an image at [base, base + size): identity where
        // that range is free, based otherwise. Does nothing once decided.
        static Result<void> decide(Address base, std::size_t size);

        static bool based() noexcept;

        // Claims [base, base + size) for a reservation: fails with AddressInUse where based
        // addressing has part of it claimed already. Decides automatic addressing as
        // identity when nothing has decided it.
        static Result<void> claim(Address base, std::size_t size);
        static void unclaim(Address base) noexcept;

    private:
        // Reserves GuestSize aligned to GuestSize, with the guards around it, and returns
        // its start: at preferred where that is free, elsewhere otherwise. Platform-specific.
        static Result<std::uintptr_t> reserveArena(std::uintptr_t preferred);
        // Whether [base, base + size) is free at its guest address, for decide.
        static bool identityFree(Address base, std::size_t size) noexcept;
        // With based addressing, prepares the arena for a reservation of a claimed range,
        // and takes back the unclaimed range around one released: on Windows, splitting the
        // arena's placeholder and coalescing it again. Called with the claims locked.
        // Platform-specific.
        static Result<void> carve(std::uintptr_t start, std::uint64_t size);
        static void restore(std::uintptr_t start, std::uint64_t size) noexcept;
        static Result<void> establish(GuestAddressing addressing);
    };
}

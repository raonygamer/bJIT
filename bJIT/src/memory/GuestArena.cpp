#include "memory/GuestArena.hpp"

#include <atomic>
#include <format>
#include <iterator>
#include <map>
#include <mutex>

namespace bjit
{
    std::uintptr_t GuestSpace::s_Base = 0;

    namespace
    {
        std::mutex s_Mutex;
        // Guarded by s_Mutex; read without it once decided, which happens before any guest
        // code runs.
        std::atomic<GuestAddressing> s_Addressing = GuestAddressing::Automatic;
        // With based addressing, the claimed ranges by their start; otherwise unused.
        std::map<Address, std::uint64_t> s_Claims;
        std::size_t s_ClaimCount = 0;
        // Reserved once, and kept for the process.
        std::uintptr_t s_Arena = 0;

        // Where the arena goes unless that is taken: below bJIT's code and the translated
        // code around it, or above where that leaves too little room.
        std::uintptr_t preferredArena() noexcept
        {
            constexpr std::uint64_t alignment = GuestArena::GuestSize;
            const auto anchor = reinterpret_cast<std::uintptr_t>(&preferredArena);
            const std::uint64_t needed = GuestArena::CodeReach + GuestArena::GuardAbove + GuestArena::GuestSize;
            if (anchor > needed + alignment)
            {
                return (anchor - needed) & ~(alignment - 1);
            }
            return (anchor + GuestArena::CodeReach + GuestArena::GuardBelow + alignment - 1) & ~(alignment - 1);
        }
    }

    Result<void> setGuestAddressing(GuestAddressing addressing)
    {
        return GuestArena::set(addressing);
    }

    GuestAddressing guestAddressing() noexcept
    {
        return GuestArena::addressing();
    }

    Result<void> GuestArena::set(GuestAddressing addressing)
    {
        std::scoped_lock lock(s_Mutex);
        if (s_ClaimCount != 0)
        {
            return fail(ErrorCode::AlreadyLoaded, "guest memory is already reserved");
        }
        if (addressing == GuestAddressing::Automatic)
        {
            GuestSpace::s_Base = 0;
            s_Addressing = GuestAddressing::Automatic;
            return {};
        }
        return establish(addressing);
    }

    Result<void> GuestArena::establish(GuestAddressing addressing)
    {
        if (addressing == GuestAddressing::Based && s_Arena == 0)
        {
            auto arena = reserveArena(preferredArena());
            if (!arena)
            {
                return std::unexpected(std::move(arena.error()));
            }
            s_Arena = *arena;
        }
        GuestSpace::s_Base = addressing == GuestAddressing::Based ? s_Arena : 0;
        s_Addressing = addressing;
        return {};
    }

    GuestAddressing GuestArena::addressing() noexcept
    {
        return s_Addressing.load(std::memory_order_acquire);
    }

    bool GuestArena::based() noexcept
    {
        return addressing() == GuestAddressing::Based;
    }

    Result<void> GuestArena::decide(Address base, std::size_t size)
    {
        std::scoped_lock lock(s_Mutex);
        if (s_Addressing != GuestAddressing::Automatic)
        {
            return {};
        }
        return establish(identityFree(base, size) ? GuestAddressing::Identity : GuestAddressing::Based);
    }

    Result<void> GuestArena::claim(Address base, std::size_t size)
    {
        std::scoped_lock lock(s_Mutex);
        if (s_Addressing == GuestAddressing::Automatic)
        {
            if (auto established = establish(GuestAddressing::Identity); !established)
            {
                return established;
            }
        }
        if (s_Addressing == GuestAddressing::Based)
        {
            const std::uint64_t end = std::uint64_t(base) + size;
            auto next = s_Claims.lower_bound(base);
            const bool overlapsNext = next != s_Claims.end() && next->first < end;
            const bool overlapsPrevious = next != s_Claims.begin() && std::prev(next)->first + std::prev(next)->second > base;
            if (overlapsNext || overlapsPrevious)
            {
                return fail(ErrorCode::AddressInUse, std::format("cannot reserve {:#x}+{:#x}: range is in use", base, size));
            }
            if (auto carved = carve(s_Arena + base, size); !carved)
            {
                return carved;
            }
            s_Claims.emplace(base, size);
        }
        s_ClaimCount++;
        return {};
    }

    void GuestArena::unclaim(Address base) noexcept
    {
        std::scoped_lock lock(s_Mutex);
        s_ClaimCount--;
        auto claim = s_Claims.find(base);
        if (claim == s_Claims.end())
        {
            return;
        }
        // The unclaimed range the released one joins, guards included.
        auto next = s_Claims.erase(claim);
        const std::uintptr_t start = next == s_Claims.begin() ? s_Arena - GuardBelow : s_Arena + std::prev(next)->first + std::prev(next)->second;
        const std::uintptr_t end = next == s_Claims.end() ? s_Arena + GuestSize + GuardAbove : s_Arena + next->first;
        restore(start, end - start);
    }
}

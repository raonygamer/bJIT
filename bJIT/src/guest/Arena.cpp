#include "guest/Arena.hpp"
#include "guest/Reservation.hpp"

#include <atomic>
#include <format>
#include <iterator>
#include <map>
#include <mutex>

namespace bjit::guest
{
    std::uintptr_t Space::Base = 0;

    namespace
    {
        /// Guards the state below.
        std::mutex Mutex;
        /// The addressing decided. Read without the mutex once decided, which happens
        /// before any guest code runs.
        std::atomic<Addressing> Decided = Addressing::Automatic;
        /// With based addressing, the claimed ranges' sizes by their start; otherwise
        /// unused.
        std::map<Address, std::uint64_t> Claims;
        /// How many ranges are claimed, with either addressing.
        std::size_t ClaimCount = 0;
        /// Where the arena starts: reserved once, and kept for the process.
        std::uintptr_t ArenaStart = 0;

        /// Where the arena goes unless that is taken: below bJIT's code and the translated
        /// code around it, or above where that leaves too little room.
        ///
        /// @return The arena's preferred start.
        std::uintptr_t GetPreferredStart() noexcept
        {
            constexpr std::uint64_t Alignment = Arena::GuestSize;
            const auto anchor = reinterpret_cast<std::uintptr_t>(&GetPreferredStart);
            const std::uint64_t needed = Arena::CodeReach + Arena::GuardAbove + Arena::GuestSize;
            if (anchor > needed + Alignment)
            {
                return (anchor - needed) & ~(Alignment - 1);
            }
            return (anchor + Arena::CodeReach + Arena::GuardBelow + Alignment - 1) & ~(Alignment - 1);
        }
    }

    Result<void> SetAddressing(Addressing addressing)
    {
        return Arena::Set(addressing);
    }

    Addressing GetAddressing() noexcept
    {
        return Arena::GetAddressing();
    }

    Result<void> Arena::Set(Addressing addressing)
    {
        std::scoped_lock lock(Mutex);
        if (ClaimCount != 0)
        {
            return Fail(ErrorCode::AlreadyLoaded, "guest memory is already reserved");
        }
        if (addressing == Addressing::Automatic)
        {
            Space::Base = 0;
            Decided = Addressing::Automatic;
            return {};
        }
        return Establish(addressing);
    }

    Result<void> Arena::Establish(Addressing addressing)
    {
        // A host page must contain whole guest pages and divide the
        // smallest arena guard so that its mappings stay aligned.
        const auto host = Reservation::GetPageSize();
        if (!host || host % PageSize || GuardBelow % host)
        {
            return Fail(ErrorCode::Unsupported, std::format("unsupported host page size {:#x}", host));
        }
        if (addressing == Addressing::Based && ArenaStart == 0)
        {
            auto arena = ReserveArena(GetPreferredStart());
            if (!arena)
            {
                return std::unexpected(std::move(arena.error()));
            }
            ArenaStart = *arena;
        }
        Space::Base = addressing == Addressing::Based ? ArenaStart : 0;
        Decided = addressing;
        return {};
    }

    Addressing Arena::GetAddressing() noexcept
    {
        return Decided.load(std::memory_order_acquire);
    }

    bool Arena::IsBased() noexcept
    {
        return GetAddressing() == Addressing::Based;
    }

    Result<void> Arena::Decide(Address base, std::size_t size)
    {
        std::scoped_lock lock(Mutex);
        if (Decided != Addressing::Automatic)
        {
            return {};
        }
        return Establish(IsIdentityFree(base, size) ? Addressing::Identity : Addressing::Based);
    }

    Result<void> Arena::Claim(Address base, std::size_t size)
    {
        std::scoped_lock lock(Mutex);
        if (Decided == Addressing::Automatic)
        {
            if (auto established = Establish(Addressing::Identity); !established)
            {
                return established;
            }
        }
        if (Decided == Addressing::Based)
        {
            const std::uint64_t end = std::uint64_t(base) + size;
            auto next = Claims.lower_bound(base);
            const bool overlapsNext = next != Claims.end() && next->first < end;
            const bool overlapsPrevious = next != Claims.begin() && std::prev(next)->first + std::prev(next)->second > base;
            if (overlapsNext || overlapsPrevious)
            {
                return Fail(ErrorCode::AddressInUse, std::format("cannot reserve {:#x}+{:#x}: range is in use", base, size));
            }
            if (auto carved = Carve(ArenaStart + base, size); !carved)
            {
                return carved;
            }
            Claims.emplace(base, size);
        }
        ClaimCount++;
        return {};
    }

    void Arena::Unclaim(Address base) noexcept
    {
        std::scoped_lock lock(Mutex);
        ClaimCount--;
        auto claim = Claims.find(base);
        if (claim == Claims.end())
        {
            return;
        }
        // The unclaimed range the released one joins, guards included.
        auto next = Claims.erase(claim);
        const std::uintptr_t start = next == Claims.begin() ? ArenaStart - GuardBelow : ArenaStart + std::prev(next)->first + std::prev(next)->second;
        const std::uintptr_t end = next == Claims.end() ? ArenaStart + GuestSize + GuardAbove : ArenaStart + next->first;
        Restore(start, end - start);
    }
}

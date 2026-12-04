#include "memory/TitleArena.hpp"

#include <atomic>
#include <format>
#include <iterator>
#include <map>
#include <mutex>

namespace bjit
{
    std::uintptr_t TitleSpace::s_Base = 0;

    namespace
    {
        std::mutex s_Mutex;
        // Guarded by s_Mutex; read without it once decided, which happens before any title
        // code runs.
        std::atomic<TitleAddressing> s_Addressing = TitleAddressing::Automatic;
        // With based addressing, the claimed ranges by their start; otherwise unused.
        std::map<Address, std::uint64_t> s_Claims;
        std::size_t s_ClaimCount = 0;
        // Reserved once, and kept for the process.
        std::uintptr_t s_Arena = 0;

        // Where the arena goes unless that is taken: below bJIT's code and the translated
        // code around it, or above where that leaves too little room.
        std::uintptr_t preferredArena() noexcept
        {
            constexpr std::uint64_t alignment = TitleArena::TitleSize;
            const auto anchor = reinterpret_cast<std::uintptr_t>(&preferredArena);
            const std::uint64_t needed = TitleArena::CodeReach + TitleArena::GuardAbove + TitleArena::TitleSize;
            if (anchor > needed + alignment)
            {
                return (anchor - needed) & ~(alignment - 1);
            }
            return (anchor + TitleArena::CodeReach + TitleArena::GuardBelow + alignment - 1) & ~(alignment - 1);
        }
    }

    Result<void> setTitleAddressing(TitleAddressing addressing)
    {
        return TitleArena::set(addressing);
    }

    TitleAddressing titleAddressing() noexcept
    {
        return TitleArena::addressing();
    }

    Result<void> TitleArena::set(TitleAddressing addressing)
    {
        std::scoped_lock lock(s_Mutex);
        if (s_ClaimCount != 0)
        {
            return fail(ErrorCode::AlreadyLoaded, "title memory is already reserved");
        }
        if (addressing == TitleAddressing::Automatic)
        {
            TitleSpace::s_Base = 0;
            s_Addressing = TitleAddressing::Automatic;
            return {};
        }
        return establish(addressing);
    }

    Result<void> TitleArena::establish(TitleAddressing addressing)
    {
        if (addressing == TitleAddressing::Based && s_Arena == 0)
        {
            auto arena = reserveArena(preferredArena());
            if (!arena)
            {
                return std::unexpected(std::move(arena.error()));
            }
            s_Arena = *arena;
        }
        TitleSpace::s_Base = addressing == TitleAddressing::Based ? s_Arena : 0;
        s_Addressing = addressing;
        return {};
    }

    TitleAddressing TitleArena::addressing() noexcept
    {
        return s_Addressing.load(std::memory_order_acquire);
    }

    bool TitleArena::based() noexcept
    {
        return addressing() == TitleAddressing::Based;
    }

    Result<void> TitleArena::decide(Address base, std::size_t size)
    {
        std::scoped_lock lock(s_Mutex);
        if (s_Addressing != TitleAddressing::Automatic)
        {
            return {};
        }
        return establish(identityFree(base, size) ? TitleAddressing::Identity : TitleAddressing::Based);
    }

    Result<void> TitleArena::claim(Address base, std::size_t size)
    {
        std::scoped_lock lock(s_Mutex);
        if (s_Addressing == TitleAddressing::Automatic)
        {
            if (auto established = establish(TitleAddressing::Identity); !established)
            {
                return established;
            }
        }
        if (s_Addressing == TitleAddressing::Based)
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

    void TitleArena::unclaim(Address base) noexcept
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
        const std::uintptr_t end = next == s_Claims.end() ? s_Arena + TitleSize + GuardAbove : s_Arena + next->first;
        restore(start, end - start);
    }
}

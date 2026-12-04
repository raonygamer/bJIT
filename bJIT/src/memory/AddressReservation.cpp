#include "memory/AddressReservation.hpp"

#include <cstdint>
#include <format>
#include <utility>

namespace bjit
{
    Result<AddressReservation> AddressReservation::reserveWithin(Address low, Address high, std::size_t size)
    {
        const std::size_t step = granularity();
        const std::uint64_t first = (std::uint64_t(low) + step - 1) / step * step;
        for (std::uint64_t base = first; base + size <= high; base += step)
        {
            auto reservation = reserve(static_cast<Address>(base), size);
            if (reservation || reservation.error().Code != ErrorCode::AddressInUse)
            {
                return reservation;
            }
        }
        return fail(ErrorCode::OutOfMemory, std::format("no free {:#x} bytes within {:#x}-{:#x}", size, low, high));
    }

    AddressReservation::AddressReservation(AddressReservation&& other) noexcept :
        m_Base(std::exchange(other.m_Base, 0)),
        m_Size(std::exchange(other.m_Size, 0)),
        m_Mirror(std::exchange(other.m_Mirror, 0)),
        m_Backing(std::exchange(other.m_Backing, NoBacking)),
        m_Tracked(std::exchange(other.m_Tracked, false))
    {
    }

    AddressReservation& AddressReservation::operator=(AddressReservation&& other) noexcept
    {
        if (this != &other)
        {
            release();
            m_Base = std::exchange(other.m_Base, 0);
            m_Size = std::exchange(other.m_Size, 0);
            m_Mirror = std::exchange(other.m_Mirror, 0);
            m_Backing = std::exchange(other.m_Backing, NoBacking);
            m_Tracked = std::exchange(other.m_Tracked, false);
        }
        return *this;
    }

    AddressReservation::~AddressReservation()
    {
        release();
    }
}

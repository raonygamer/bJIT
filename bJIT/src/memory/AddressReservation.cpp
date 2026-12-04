#include "memory/AddressReservation.hpp"

#include <utility>

namespace bjit
{
    AddressReservation::AddressReservation(AddressReservation&& other) noexcept :
        m_Base(std::exchange(other.m_Base, 0)),
        m_Size(std::exchange(other.m_Size, 0))
    {
    }

    AddressReservation& AddressReservation::operator=(AddressReservation&& other) noexcept
    {
        if (this != &other)
        {
            release();
            m_Base = std::exchange(other.m_Base, 0);
            m_Size = std::exchange(other.m_Size, 0);
        }
        return *this;
    }

    AddressReservation::~AddressReservation()
    {
        release();
    }
}

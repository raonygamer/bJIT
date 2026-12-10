#include "execute/FaultHandler.hpp"

#include <utility>

namespace bjit
{
    FaultHandler::FaultHandler(FaultHandler&& other) noexcept :
        m_Installed(std::exchange(other.m_Installed, false))
    {
    }

    FaultHandler& FaultHandler::operator=(FaultHandler&& other) noexcept
    {
        if (this != &other)
        {
            uninstall();
            m_Installed = std::exchange(other.m_Installed, false);
        }
        return *this;
    }

    FaultHandler::~FaultHandler()
    {
        uninstall();
    }
}

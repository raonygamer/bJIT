#include "execute/FaultHandler.hpp"

#include <utility>

namespace bjit::execute
{
    FaultHandler::FaultHandler(FaultHandler&& other) noexcept :
        installed(std::exchange(other.installed, false))
    {
    }

    FaultHandler& FaultHandler::operator=(FaultHandler&& other) noexcept
    {
        if (this != &other)
        {
            Uninstall();
            installed = std::exchange(other.installed, false);
        }
        return *this;
    }

    FaultHandler::~FaultHandler()
    {
        Uninstall();
    }
}

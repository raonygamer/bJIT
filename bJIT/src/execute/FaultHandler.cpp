#include "execute/FaultHandler.hpp"

#include <utility>

namespace bjit
{
    namespace
    {
        thread_local FaultRecovery* s_Recovery = nullptr;
    }

    FaultRecovery::Scope::Scope(FaultRecovery& recovery) noexcept :
        m_Outer(std::exchange(s_Recovery, &recovery))
    {
    }

    FaultRecovery::Scope::~Scope()
    {
        s_Recovery = m_Outer;
    }

    FaultRecovery::Suspension::Suspension() noexcept :
        m_Recovery(s_Recovery),
        m_Armed(m_Recovery != nullptr && std::exchange(m_Recovery->Armed, false))
    {
    }

    FaultRecovery::Suspension::~Suspension()
    {
        if (m_Recovery != nullptr)
        {
            m_Recovery->Armed = m_Armed;
        }
    }

    FaultRecovery* FaultRecovery::current() noexcept
    {
        return s_Recovery;
    }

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

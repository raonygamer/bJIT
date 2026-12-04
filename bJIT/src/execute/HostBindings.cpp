#include "execute/HostBindings.hpp"

#include <mutex>

namespace bjit
{
    void HostBindings::bind(Address address, HostBinding binding)
    {
        auto shared = std::make_shared<const HostBinding>(std::move(binding));
        std::unique_lock lock(m_Mutex);
        m_Bindings[address] = std::move(shared);
    }

    bool HostBindings::unbind(Address address)
    {
        std::shared_ptr<const HostBinding> removed;
        std::unique_lock lock(m_Mutex);
        const auto it = m_Bindings.find(address);
        if (it == m_Bindings.end())
        {
            return false;
        }
        // Released after the lock, in case the function's captures take long to destroy.
        removed = std::move(it->second);
        m_Bindings.erase(it);
        lock.unlock();
        return true;
    }

    std::shared_ptr<const HostBinding> HostBindings::find(Address address) const
    {
        std::shared_lock lock(m_Mutex);
        const auto it = m_Bindings.find(address);
        return it == m_Bindings.end() ? nullptr : it->second;
    }

    bool HostBindings::contains(Address address) const
    {
        std::shared_lock lock(m_Mutex);
        return m_Bindings.contains(address);
    }
}

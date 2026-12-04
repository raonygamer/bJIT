#include "execute/HostBindings.hpp"

namespace bjit
{
    void HostBindings::bind(Address address, HostBinding binding)
    {
        std::scoped_lock lock(m_Mutex);
        const Entry& entry = *m_Entries.emplace_back(std::make_unique<Entry>(Entry{ address, std::move(binding) }));
        // A new binding replaces the old one, which stays alive for its callers.
        m_Index.erase(address);
        m_Index.insert(entry);
    }

    bool HostBindings::unbind(Address address)
    {
        std::scoped_lock lock(m_Mutex);
        return m_Index.erase(address) != nullptr;
    }

    const HostBinding* HostBindings::find(Address address) const noexcept
    {
        const Entry* entry = m_Index.find(address);
        return entry ? &entry->Binding : nullptr;
    }
}

#include "translate/InstructionWatches.hpp"

namespace bjit
{
    void InstructionWatches::watch(Address address, TranslationListener listener)
    {
        std::scoped_lock lock(m_Mutex);
        for (const auto& entry : m_Entries)
        {
            if (entry->Key == address)
            {
                entry->Listeners.push_back(std::move(listener));
                return;
            }
        }
        Entry& entry = *m_Entries.emplace_back(std::make_unique<Entry>(Entry{ address, {} }));
        entry.Listeners.push_back(std::move(listener));
        m_Index.insert(entry);
    }

    void InstructionWatches::notify(Address address, void* patchPoint) const
    {
        std::scoped_lock lock(m_Mutex);
        if (const Entry* entry = m_Index.find(address))
        {
            for (const TranslationListener& listener : entry->Listeners)
            {
                listener(address, patchPoint);
            }
        }
    }
}

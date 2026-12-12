#include "translate/WatchTable.hpp"

namespace bjit::translate
{
    void WatchTable::Watch(guest::Address address, TranslationListener listener)
    {
        std::scoped_lock lock(mutex);
        for (const auto& entry : entries)
        {
            if (entry->Key == address)
            {
                entry->Listeners.push_back(std::move(listener));
                return;
            }
        }
        Entry& entry = *entries.emplace_back(std::make_unique<Entry>(Entry{ address, {} }));
        entry.Listeners.push_back(std::move(listener));
        index.insert(entry);
    }

    void WatchTable::Notify(guest::Address address, void* patchPoint) const
    {
        std::scoped_lock lock(mutex);
        if (const Entry* entry = index.find(address))
        {
            for (const TranslationListener& listener : entry->Listeners)
            {
                listener(address, patchPoint);
            }
        }
    }
}

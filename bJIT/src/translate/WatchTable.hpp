#pragma once

#include "support/AddressMap.hpp"

#include <bjit/guest/Machine.hpp>

#include <memory>
#include <mutex>
#include <vector>

namespace bjit
{
    // The guest instructions whose translations host code wants to know of, and what is told.
    //
    // Thread-safe; contains takes no lock. Watches are never removed.
    class WatchTable
    {
    public:
        void watch(guest::Address address, TranslationListener listener);

        bool contains(guest::Address address) const noexcept
        {
            return m_Index.find(address) != nullptr;
        }

        // Tells the listeners of address of a translation's patch point.
        void notify(guest::Address address, void* patchPoint) const;

    private:
        struct Entry
        {
            guest::Address Key;
            std::vector<TranslationListener> Listeners;
        };

        static guest::Address keyOf(const Entry& entry) noexcept
        {
            return entry.Key;
        }

        mutable std::mutex m_Mutex;
        AddressMap<Entry, &WatchTable::keyOf> m_Index;
        std::vector<std::unique_ptr<Entry>> m_Entries;
    };
}

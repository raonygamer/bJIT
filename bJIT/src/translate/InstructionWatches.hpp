#pragma once

#include "support/AddressMap.hpp"

#include <bjit/Recompiler.hpp>

#include <memory>
#include <mutex>
#include <vector>

namespace bjit
{
    // The title instructions whose translations host code wants to know of, and what is told.
    //
    // Thread-safe; contains takes no lock. Watches are never removed.
    class InstructionWatches
    {
    public:
        void watch(Address address, TranslationListener listener);

        bool contains(Address address) const noexcept
        {
            return m_Index.find(address) != nullptr;
        }

        // Tells the listeners of address of a translation's patch point.
        void notify(Address address, void* patchPoint) const;

    private:
        struct Entry
        {
            Address Key;
            std::vector<TranslationListener> Listeners;
        };

        static Address keyOf(const Entry& entry) noexcept
        {
            return entry.Key;
        }

        mutable std::mutex m_Mutex;
        AddressMap<Entry, &InstructionWatches::keyOf> m_Index;
        std::vector<std::unique_ptr<Entry>> m_Entries;
    };
}

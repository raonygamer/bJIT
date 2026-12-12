#pragma once

#include "support/AddressMap.hpp"

#include <bjit/guest/Machine.hpp>

#include <memory>
#include <mutex>
#include <vector>

namespace bjit::translate
{
    /// The guest instructions whose translations host code wants to know of, and what is told.
    ///
    /// Watches are never removed.
    ///
    /// @note Thread-safe; Contains takes no lock.
    class WatchTable
    {
    public:
        /// Adds a listener to the instruction at an address.
        ///
        /// @param address The instruction's guest address.
        /// @param listener Told of each translation of it from then on.
        void Watch(guest::Address address, TranslationListener listener);

        /// @param address A guest address.
        /// @return Whether the instruction at @p address is watched.
        bool Contains(guest::Address address) const noexcept
        {
            return index.find(address) != nullptr;
        }

        /// Tells the listeners of an address of a translation's patch point there.
        ///
        /// @param address The watched instruction's guest address.
        /// @param patchPoint Where its translation starts, in the host code.
        void Notify(guest::Address address, void* patchPoint) const;

    private:
        /// The listeners of one instruction.
        struct Entry
        {
            guest::Address Key;                         ///< The instruction's guest address.
            std::vector<TranslationListener> Listeners; ///< In the order they were added.
        };

        /// @param entry An entry.
        /// @return Its key in the index.
        static guest::Address GetKey(const Entry& entry) noexcept
        {
            return entry.Key;
        }

        mutable std::mutex mutex;                     ///< Guards changes, and Notify.
        AddressMap<Entry, &WatchTable::GetKey> index; ///< Finds the entries, without a lock.
        std::vector<std::unique_ptr<Entry>> entries;  ///< Owns the entries, which never go.
    };
}

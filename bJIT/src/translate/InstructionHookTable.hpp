#pragma once

#include "support/AddressMap.hpp"

#include <bjit/HookManager.hpp>

#include <memory>
#include <mutex>
#include <optional>
#include <vector>

namespace bjit
{
    // The hooks of one guest instruction, in the order they were added, which is the order
    // they run in.
    struct InstructionHookSet
    {
        struct Entry
        {
            HookID ID;
            const InstructionHook* Hook;
        };

        guest::Address Key;
        std::vector<Entry> Hooks;
    };

    // The guest instructions with hooks, which their translations call before running them.
    //
    // Thread-safe; find takes no lock. Sets and hooks are never freed, also once replaced,
    // so that a thread running one is safe; but hooks removed go once
    // HookManager::waitForHooks has seen no thread in them.
    class InstructionHookTable
    {
    public:
        void add(guest::Address address, HookID id, InstructionHook hook);
        // Removes the hook id; returns its address, or nothing where no such hook is set.
        std::optional<guest::Address> remove(HookID id);

        const InstructionHookSet* find(guest::Address address) const noexcept
        {
            return m_Index.find(address);
        }

        bool contains(guest::Address address) const noexcept
        {
            return find(address) != nullptr;
        }

        // Takes the hooks removed since it was last called, for them to go once no thread
        // runs them; retire gives back those that must stay.
        std::vector<std::unique_ptr<InstructionHook>> takeRetired();
        void retire(std::vector<std::unique_ptr<InstructionHook>> hooks);

    private:
        static guest::Address keyOf(const InstructionHookSet& set) noexcept
        {
            return set.Key;
        }

        // Publishes hooks as the set of address, or removes it where it is empty. Holds the
        // mutex.
        void publish(guest::Address address, std::vector<InstructionHookSet::Entry> hooks);

        std::mutex m_Mutex;
        AddressMap<InstructionHookSet, &InstructionHookTable::keyOf> m_Index;
        std::vector<std::unique_ptr<InstructionHookSet>> m_Sets;
        std::vector<std::unique_ptr<InstructionHook>> m_Hooks;
        // Hooks removed, which threads may still run.
        std::vector<std::unique_ptr<InstructionHook>> m_Retired;
    };
}

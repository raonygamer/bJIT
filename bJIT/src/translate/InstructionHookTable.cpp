#include "translate/InstructionHookTable.hpp"

#include <algorithm>
#include <iterator>
#include <utility>

namespace bjit
{
    void InstructionHookTable::add(Address address, HookID id, InstructionHook hook, HostTraits traits)
    {
        std::scoped_lock lock(m_Mutex);
        const InstructionHook& stored = *m_Hooks.emplace_back(std::make_unique<InstructionHook>(std::move(hook)));
        const InstructionHookSet* current = m_Index.find(address);
        std::vector<InstructionHookSet::Entry> hooks = current ? current->Hooks : std::vector<InstructionHookSet::Entry>{};
        hooks.push_back({ id, &stored, traits });
        publish(address, std::move(hooks));
    }

    std::optional<Address> InstructionHookTable::remove(HookID id)
    {
        std::scoped_lock lock(m_Mutex);
        for (const auto& set : m_Sets)
        {
            // Only the set published for its address counts.
            if (m_Index.find(set->Key) != set.get())
            {
                continue;
            }
            const auto entry = std::ranges::find(set->Hooks, id, &InstructionHookSet::Entry::ID);
            if (entry == set->Hooks.end())
            {
                continue;
            }
            const InstructionHook* const removed = entry->Hook;
            std::vector<InstructionHookSet::Entry> hooks = set->Hooks;
            hooks.erase(hooks.begin() + (entry - set->Hooks.begin()));
            const Address address = set->Key;
            publish(address, std::move(hooks));
            const auto stored = std::ranges::find(m_Hooks, removed, &std::unique_ptr<InstructionHook>::get);
            m_Retired.push_back(std::move(*stored));
            m_Hooks.erase(stored);
            return address;
        }
        return std::nullopt;
    }

    std::vector<std::unique_ptr<InstructionHook>> InstructionHookTable::takeRetired()
    {
        std::scoped_lock lock(m_Mutex);
        return std::exchange(m_Retired, {});
    }

    void InstructionHookTable::retire(std::vector<std::unique_ptr<InstructionHook>> hooks)
    {
        std::scoped_lock lock(m_Mutex);
        std::ranges::move(hooks, std::back_inserter(m_Retired));
    }

    void InstructionHookTable::publish(Address address, std::vector<InstructionHookSet::Entry> hooks)
    {
        if (hooks.empty())
        {
            m_Index.erase(address);
            return;
        }
        X87Use use = X87Use::Leaves;
        for (const InstructionHookSet::Entry& entry : hooks)
        {
            use = std::max(use, entry.Traits.X87);
        }
        const InstructionHookSet& set = *m_Sets.emplace_back(std::make_unique<InstructionHookSet>(InstructionHookSet{ address, std::move(hooks), use }));
        if (!m_Index.replace(set))
        {
            m_Index.insert(set);
        }
    }
}

#include "translate/InstructionHookTable.hpp"

#include <algorithm>
#include <iterator>
#include <utility>

namespace bjit
{
    void InstructionHookTable::add(guest::Address address, HookID id, InstructionHook hook)
    {
        std::scoped_lock lock(m_Mutex);
        const InstructionHook& stored = *m_Hooks.emplace_back(std::make_unique<InstructionHook>(std::move(hook)));
        const InstructionHookSet* current = m_Index.find(address);
        std::vector<InstructionHookSet::Entry> hooks = current ? current->Hooks : std::vector<InstructionHookSet::Entry>{};
        hooks.push_back({ id, &stored });
        publish(address, std::move(hooks));
    }

    std::optional<guest::Address> InstructionHookTable::remove(HookID id)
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
            const guest::Address address = set->Key;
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

    void InstructionHookTable::publish(guest::Address address, std::vector<InstructionHookSet::Entry> hooks)
    {
        if (hooks.empty())
        {
            m_Index.erase(address);
            return;
        }
        const InstructionHookSet& set = *m_Sets.emplace_back(std::make_unique<InstructionHookSet>(InstructionHookSet{ address, std::move(hooks) }));
        if (!m_Index.replace(set))
        {
            m_Index.insert(set);
        }
    }
}

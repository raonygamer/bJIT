#include "translate/InstructionHookTable.hpp"

#include <algorithm>
#include <iterator>
#include <utility>

namespace bjit::translate
{
    void InstructionHookTable::Add(guest::Address address, hook::ID id, hook::InstructionHook hook)
    {
        std::scoped_lock lock(mutex);
        const hook::InstructionHook& stored = *storedHooks.emplace_back(std::make_unique<hook::InstructionHook>(std::move(hook)));
        const InstructionHookSet* current = index.find(address);
        std::vector<InstructionHookSet::Entry> hooks = current ? current->Hooks : std::vector<InstructionHookSet::Entry>{};
        hooks.push_back({ id, &stored });
        Publish(address, std::move(hooks));
    }

    std::optional<guest::Address> InstructionHookTable::Remove(hook::ID id)
    {
        std::scoped_lock lock(mutex);
        for (const auto& set : sets)
        {
            // Only the set published for its address counts.
            if (index.find(set->Key) != set.get())
            {
                continue;
            }
            const auto entry = std::ranges::find(set->Hooks, id, &InstructionHookSet::Entry::ID);
            if (entry == set->Hooks.end())
            {
                continue;
            }
            const hook::InstructionHook* const removed = entry->Hook;
            std::vector<InstructionHookSet::Entry> hooks = set->Hooks;
            hooks.erase(hooks.begin() + (entry - set->Hooks.begin()));
            const guest::Address address = set->Key;
            Publish(address, std::move(hooks));
            const auto stored = std::ranges::find(storedHooks, removed, &std::unique_ptr<hook::InstructionHook>::get);
            retired.push_back(std::move(*stored));
            storedHooks.erase(stored);
            return address;
        }
        return std::nullopt;
    }

    std::vector<std::unique_ptr<hook::InstructionHook>> InstructionHookTable::TakeRetired()
    {
        std::scoped_lock lock(mutex);
        return std::exchange(retired, {});
    }

    void InstructionHookTable::Retire(std::vector<std::unique_ptr<hook::InstructionHook>> hooks)
    {
        std::scoped_lock lock(mutex);
        std::ranges::move(hooks, std::back_inserter(retired));
    }

    void InstructionHookTable::Publish(guest::Address address, std::vector<InstructionHookSet::Entry> hooks)
    {
        if (hooks.empty())
        {
            index.erase(address);
            return;
        }
        const InstructionHookSet& set = *sets.emplace_back(std::make_unique<InstructionHookSet>(InstructionHookSet{ address, std::move(hooks) }));
        if (!index.replace(set))
        {
            index.insert(set);
        }
    }
}

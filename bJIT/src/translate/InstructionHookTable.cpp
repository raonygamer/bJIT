#include "translate/InstructionHookTable.hpp"

#include <algorithm>
#include <iterator>
#include <utility>

namespace bjit::translate
{
    void InstructionHookTable::Add(guest::Address address, hook::ID id, hook::InstructionHook hook)
    {
        std::scoped_lock lock(mutex);
        registrations.push_back({ { id, address, true, true }, std::make_unique<hook::InstructionHook>(std::move(hook)) });
        Rebuild(address);
    }

    void InstructionHookTable::Rebuild(guest::Address address)
    {
        std::vector<InstructionHookSet::Entry> layers;
        for (const auto& item : registrations)
        {
            if (item.Info.Address == address && item.Info.Enabled)
            {
                layers.push_back({ item.Info.ID, item.Callback.get() });
            }
        }
        Publish(address, std::move(layers));
    }

    void InstructionHookTable::AppendHooks(std::vector<hook::Info>& result)
    {
        std::scoped_lock lock(mutex);
        for (const auto& item : registrations)
        {
            result.push_back(item.Info);
        }
    }

    std::optional<guest::Address> InstructionHookTable::ChangeHook(hook::ID id, std::optional<bool> enabled)
    {
        std::scoped_lock lock(mutex);
        const auto found = std::ranges::find_if(registrations, [id](const Registration& item)
        {
            return item.Info.ID == id;
        });
        if (found == registrations.end())
        {
            return std::nullopt;
        }
        const auto address = found->Info.Address;
        if (enabled)
        {
            if (*enabled == found->Info.Enabled)
            {
                return address;
            }
            found->Info.Enabled = *enabled;
        }
        else
        {
            retired.push_back(std::move(found->Callback));
            registrations.erase(found);
        }
        Rebuild(address);
        return address;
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
            index.Erase(address);
            return;
        }
        const InstructionHookSet& set = *sets.emplace_back(std::make_unique<InstructionHookSet>(InstructionHookSet{ address, std::move(hooks) }));
        if (!index.Replace(set))
        {
            index.Insert(set);
        }
    }
}

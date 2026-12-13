#include "execute/BindingTable.hpp"

#include <algorithm>
#include <iterator>
#include <utility>

namespace bjit::execute
{
    void BindingTable::Bind(guest::Address address, HostBinding binding)
    {
        std::scoped_lock lock(mutex);
        const HostBinding& stored = *ownedBindings.emplace_back(std::make_unique<HostBinding>(std::move(binding)));
        RetireAt(address);
        Publish(address, { BindingChain::Layer{ hook::ID{}, &stored } });
    }

    void BindingTable::Hook(guest::Address address, hook::ID id, HostBinding binding)
    {
        std::scoped_lock lock(mutex);
        registrations.push_back({ { id, address, false, true }, std::make_unique<HostBinding>(std::move(binding)) });
        Rebuild(address);
    }

    void BindingTable::RetireAt(guest::Address address)
    {
        for (auto& item : registrations)
        {
            if (item.Info.Address == address)
            {
                retired.push_back(std::move(item.Callback));
            }
        }
        std::erase_if(registrations, [address](const Registration& item)
        {
            return item.Info.Address == address;
        });
    }

    bool BindingTable::Unbind(guest::Address address)
    {
        std::scoped_lock lock(mutex);
        RetireAt(address);
        return index.Erase(address) != nullptr;
    }

    void BindingTable::Rebuild(guest::Address address)
    {
        std::vector<BindingChain::Layer> layers;
        if (const auto* current = index.Find(address); current && current->Layers.front().ID == hook::ID{})
        {
            layers.push_back(current->Layers.front());
        }
        for (const auto& item : registrations)
        {
            if (item.Info.Address == address && item.Info.Enabled)
            {
                layers.push_back({ item.Info.ID, item.Callback.get() });
            }
        }
        Publish(address, std::move(layers));
    }

    void BindingTable::AppendHooks(std::vector<hook::Info>& result)
    {
        std::scoped_lock lock(mutex);
        for (const auto& item : registrations)
        {
            result.push_back(item.Info);
        }
    }

    std::optional<guest::Address> BindingTable::ChangeHook(hook::ID id, std::optional<bool> enabled)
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

    std::vector<std::unique_ptr<HostBinding>> BindingTable::TakeRetired()
    {
        std::scoped_lock lock(mutex);
        return std::exchange(retired, {});
    }

    void BindingTable::Retire(std::vector<std::unique_ptr<HostBinding>> bindings)
    {
        std::scoped_lock lock(mutex);
        std::ranges::move(bindings, std::back_inserter(retired));
    }

    const BindingChain* BindingTable::Find(guest::Address address) const noexcept
    {
        return index.Find(address);
    }

    void BindingTable::Publish(guest::Address address, std::vector<BindingChain::Layer> layers)
    {
        if (layers.empty())
        {
            index.Erase(address);
            return;
        }
        const BindingChain& chain = *chains.emplace_back(std::make_unique<BindingChain>(BindingChain{ address, layers.back().ID != hook::ID{}, std::move(layers) }));
        // A new chain takes the old one's place, which stays alive for its callers.
        if (!index.Replace(chain))
        {
            index.Insert(chain);
        }
    }
}

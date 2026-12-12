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
        Publish(address, { BindingChain::Layer{ hook::ID{}, &stored } });
    }

    void BindingTable::Hook(guest::Address address, hook::ID id, HostBinding binding)
    {
        std::scoped_lock lock(mutex);
        const HostBinding& stored = *ownedBindings.emplace_back(std::make_unique<HostBinding>(std::move(binding)));
        const BindingChain* current = index.find(address);
        std::vector<BindingChain::Layer> layers = current ? current->Layers : std::vector<BindingChain::Layer>{};
        layers.push_back({ id, &stored });
        Publish(address, std::move(layers));
    }

    bool BindingTable::Unbind(guest::Address address)
    {
        std::scoped_lock lock(mutex);
        return index.erase(address) != nullptr;
    }

    std::optional<guest::Address> BindingTable::Unhook(hook::ID id)
    {
        std::scoped_lock lock(mutex);
        for (const auto& chain : chains)
        {
            // Only the chain published for its address counts.
            if (index.find(chain->Key) != chain.get())
            {
                continue;
            }
            const auto layer = std::ranges::find(chain->Layers, id, &BindingChain::Layer::ID);
            if (layer == chain->Layers.end())
            {
                continue;
            }
            const HostBinding* const removed = layer->Binding;
            std::vector<BindingChain::Layer> layers = chain->Layers;
            layers.erase(layers.begin() + (layer - chain->Layers.begin()));
            const guest::Address address = chain->Key;
            Publish(address, std::move(layers));
            const auto stored = std::ranges::find(ownedBindings, removed, &std::unique_ptr<HostBinding>::get);
            retired.push_back(std::move(*stored));
            ownedBindings.erase(stored);
            return address;
        }
        return std::nullopt;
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
        return index.find(address);
    }

    void BindingTable::Publish(guest::Address address, std::vector<BindingChain::Layer> layers)
    {
        if (layers.empty())
        {
            index.erase(address);
            return;
        }
        const BindingChain& chain = *chains.emplace_back(std::make_unique<BindingChain>(BindingChain{ address, layers.back().ID != hook::ID{}, std::move(layers) }));
        // A new chain takes the old one's place, which stays alive for its callers.
        if (!index.replace(chain))
        {
            index.insert(chain);
        }
    }
}

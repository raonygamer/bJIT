#include "execute/BindingTable.hpp"

#include <algorithm>

namespace bjit
{
    void BindingTable::bind(Address address, HostBinding binding)
    {
        std::scoped_lock lock(m_Mutex);
        const HostBinding& stored = *m_Bindings.emplace_back(std::make_unique<HostBinding>(std::move(binding)));
        publish(address, { BindingChain::Layer{ HookID{}, &stored } });
    }

    void BindingTable::hook(Address address, HookID id, HostBinding binding)
    {
        std::scoped_lock lock(m_Mutex);
        const HostBinding& stored = *m_Bindings.emplace_back(std::make_unique<HostBinding>(std::move(binding)));
        const BindingChain* current = m_Index.find(address);
        std::vector<BindingChain::Layer> layers = current ? current->Layers : std::vector<BindingChain::Layer>{};
        layers.push_back({ id, &stored });
        publish(address, std::move(layers));
    }

    bool BindingTable::unbind(Address address)
    {
        std::scoped_lock lock(m_Mutex);
        return m_Index.erase(address) != nullptr;
    }

    std::optional<Address> BindingTable::unhook(HookID id)
    {
        std::scoped_lock lock(m_Mutex);
        for (const auto& chain : m_Chains)
        {
            // Only the chain published for its address counts.
            if (m_Index.find(chain->Key) != chain.get())
            {
                continue;
            }
            const auto layer = std::ranges::find(chain->Layers, id, &BindingChain::Layer::ID);
            if (layer == chain->Layers.end())
            {
                continue;
            }
            std::vector<BindingChain::Layer> layers = chain->Layers;
            layers.erase(layers.begin() + (layer - chain->Layers.begin()));
            const Address address = chain->Key;
            publish(address, std::move(layers));
            return address;
        }
        return std::nullopt;
    }

    const BindingChain* BindingTable::find(Address address) const noexcept
    {
        return m_Index.find(address);
    }

    void BindingTable::publish(Address address, std::vector<BindingChain::Layer> layers)
    {
        if (layers.empty())
        {
            m_Index.erase(address);
            return;
        }
        const BindingChain& chain = *m_Chains.emplace_back(std::make_unique<BindingChain>(BindingChain{ address, layers.back().ID != HookID{}, std::move(layers) }));
        // A new chain takes the old one's place, which stays alive for its callers.
        if (!m_Index.replace(chain))
        {
            m_Index.insert(chain);
        }
    }
}

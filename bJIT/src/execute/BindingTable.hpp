#pragma once

#include "support/AddressMap.hpp"

#include <bjit/HookManager.hpp>
#include <bjit/HostCall.hpp>

#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>

namespace bjit
{
    struct HostBinding
    {
        HostFunction Function;
        CallingConvention Convention;
        // Stack arguments the callee removes; ignored for cdecl.
        std::uint32_t ArgumentCount;
    };

    // The host functions at one title address, the first bound and the hooks over it in the
    // order they were added. The last runs when control reaches the address; each calls the
    // one before it as its original, and the first the title's own code.
    struct BindingChain
    {
        struct Layer
        {
            // Zero for a binding, which no hook ID names.
            HookID ID;
            const HostBinding* Binding;
        };

        Address Key;
        // Whether the top layer is a hook, beside Key, which a lookup has just read.
        bool Hooked;
        std::vector<Layer> Layers;
    };

    // The title addresses that call host functions instead of title code.
    //
    // Thread-safe; find takes no lock. Chains and bindings are never freed, also once
    // replaced, so that a thread still in a call, or holding a chain from find, is safe.
    // Bindings change rarely, so what they keep is small.
    class BindingTable
    {
    public:
        // Binds binding at address in place of everything there, hooks included.
        void bind(Address address, HostBinding binding);
        // Adds binding over what is at address, as the hook id.
        void hook(Address address, HookID id, HostBinding binding);
        // Returns whether anything was bound at address.
        bool unbind(Address address);
        // Removes the hook id; returns its address, or nothing where no such hook is bound.
        std::optional<Address> unhook(HookID id);

        const BindingChain* find(Address address) const noexcept;

        bool contains(Address address) const noexcept
        {
            return find(address) != nullptr;
        }

    private:
        static Address keyOf(const BindingChain& chain) noexcept
        {
            return chain.Key;
        }

        // Publishes layers as the chain at address, or removes the chain where it is empty.
        // Holds the mutex.
        void publish(Address address, std::vector<BindingChain::Layer> layers);

        std::mutex m_Mutex;
        AddressMap<BindingChain, &BindingTable::keyOf> m_Index;
        // Every chain and binding ever made.
        std::vector<std::unique_ptr<BindingChain>> m_Chains;
        std::vector<std::unique_ptr<HostBinding>> m_Bindings;
    };
}

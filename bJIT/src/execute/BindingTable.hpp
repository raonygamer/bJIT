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

    // The host functions at one guest address, the first bound and the hooks over it in the
    // order they were added. The last runs when control reaches the address; each calls the
    // one before it as its original, and the first the guest's own code.
    struct BindingChain
    {
        struct Layer
        {
            // Zero for a binding, which no hook ID names.
            HookID ID;
            const HostBinding* Binding;
        };

        guest::Address Key;
        // Whether the top layer is a hook, beside Key, which a lookup has just read.
        bool Hooked;
        std::vector<Layer> Layers;
    };

    // The guest addresses that call host functions instead of guest code.
    //
    // Thread-safe; find takes no lock. Chains and bindings are never freed, also once
    // replaced, so that a thread still in a call, or holding a chain from find, is safe; but
    // the bindings of hooks removed go once HookManager::waitForHooks has seen no thread in
    // them. A chain that holds a hook has one on top, as bindings are only ever at the
    // bottom: a thread holds it marked in the HookActivity.
    // Bindings change rarely, so what they keep is small.
    class BindingTable
    {
    public:
        // Binds binding at address in place of everything there, hooks included.
        void bind(guest::Address address, HostBinding binding);
        // Adds binding over what is at address, as the hook id.
        void hook(guest::Address address, HookID id, HostBinding binding);
        // Returns whether anything was bound at address.
        bool unbind(guest::Address address);
        // Removes the hook id; returns its address, or nothing where no such hook is bound.
        std::optional<guest::Address> unhook(HookID id);

        const BindingChain* find(guest::Address address) const noexcept;

        // Takes the functions of the hooks removed since it was last called, for them to go
        // once no thread runs them; retire gives back those that must stay.
        std::vector<std::unique_ptr<HostBinding>> takeRetired();
        void retire(std::vector<std::unique_ptr<HostBinding>> bindings);

        bool contains(guest::Address address) const noexcept
        {
            return find(address) != nullptr;
        }

    private:
        static guest::Address keyOf(const BindingChain& chain) noexcept
        {
            return chain.Key;
        }

        // Publishes layers as the chain at address, or removes the chain where it is empty.
        // Holds the mutex.
        void publish(guest::Address address, std::vector<BindingChain::Layer> layers);

        std::mutex m_Mutex;
        AddressMap<BindingChain, &BindingTable::keyOf> m_Index;
        // Every chain ever made, and every binding but those of hooks removed.
        std::vector<std::unique_ptr<BindingChain>> m_Chains;
        std::vector<std::unique_ptr<HostBinding>> m_Bindings;
        // The bindings of hooks removed, which threads may still run.
        std::vector<std::unique_ptr<HostBinding>> m_Retired;
    };
}

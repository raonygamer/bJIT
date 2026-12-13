#pragma once

#include "support/AddressMap.hpp"

#include <bjit/guest/HostCall.hpp>
#include <bjit/hook/Manager.hpp>

#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>

namespace bjit::execute
{
    /// A host function bound at a guest address, and how the guest calls it.
    struct HostBinding
    {
        guest::HostFunction Function;        ///< The host function.
        guest::CallingConvention Convention; ///< How the guest passes its arguments.
        std::uint32_t ArgumentCount;         ///< Stack arguments the callee removes; ignored for cdecl.
        guest::BindingTraits Traits;         ///< What its calls keep of the guest's state for it.
    };

    /// The host functions at one guest address, the first bound and the hooks over it in the
    /// order they were added. The last runs when control reaches the address; each calls the
    /// one before it as its original, and the first the guest's own code.
    struct BindingChain
    {
        /// One host function in the chain.
        struct Layer
        {
            hook::ID ID;                ///< Zero for a binding, which no hook ID names.
            const HostBinding* Binding; ///< The host function.
        };

        guest::Address Key; ///< The guest address.
        /// Whether the top layer is a hook, beside Key, which a lookup has just read.
        bool Hooked;
        std::vector<Layer> Layers; ///< The host functions, the first bound first; never empty.

        /// @return What a call of the chain keeps of the guest's state: what its most
        ///         demanding layer needs.
        guest::BindingTraits GetTraits() const noexcept
        {
            guest::BindingTraits traits{ .KeepXMM = false, .UseHostControl = false, .KeepFlags = false };
            for (const Layer& layer : Layers)
            {
                traits = traits | layer.Binding->Traits;
            }
            return traits;
        }
    };

    /// The guest addresses that call host functions instead of guest code.
    ///
    /// Thread-safe; Find takes no lock. Chains and bindings are never freed, also once
    /// replaced, so that a thread still in a call, or holding a chain from Find, is safe; but
    /// the bindings of hooks removed go once hook::Manager::WaitForHooks has seen no thread in
    /// them. A chain that holds a hook has one on top, as bindings are only ever at the
    /// bottom: a thread holds it marked in the HookActivity.
    /// Bindings change rarely, so what they keep is small.
    class BindingTable
    {
    public:
        /// Binds a host function at an address in place of everything there, hooks included.
        ///
        /// @param address The guest address.
        /// @param binding The host function.
        void Bind(guest::Address address, HostBinding binding);

        /// Adds a hook over what is at an address.
        ///
        /// @param address The guest address.
        /// @param id The hook's ID, which Unhook takes.
        /// @param binding The hook's host function.
        void Hook(guest::Address address, hook::ID id, HostBinding binding);

        /// Removes everything bound at an address, hooks included.
        ///
        /// @param address The guest address.
        /// @return Whether anything was bound there.
        bool Unbind(guest::Address address);

        /// @param result Receives installed registrations without borrowing callback storage.
        void AppendHooks(std::vector<hook::Info>& result);

        /// @param id Registration to change.
        /// @param enabled Include or omit it from the published chain, or retire it when absent.
        /// @return The affected guest address, or nothing for an unknown ID.
        std::optional<guest::Address> ChangeHook(hook::ID id, std::optional<bool> enabled);

        /// Looks up an address without a lock.
        ///
        /// @param address The guest address.
        /// @return The chain bound there, or null.
        const BindingChain* Find(guest::Address address) const noexcept;

        /// Takes the functions of the hooks removed since it was last called, for them to go
        /// once no thread runs them; Retire gives back those that must stay.
        ///
        /// @return The functions.
        std::vector<std::unique_ptr<HostBinding>> TakeRetired();

        /// Gives back functions of removed hooks that threads may still run, for a later
        /// TakeRetired.
        ///
        /// @param bindings The functions.
        void Retire(std::vector<std::unique_ptr<HostBinding>> bindings);

        /// @param address The guest address.
        /// @return Whether anything is bound there.
        bool Contains(guest::Address address) const noexcept
        {
            return Find(address) != nullptr;
        }

    private:
        /// Owns a hook through removal, even while it is absent from the published chain.
        struct Registration
        {
            hook::Info Info;                       ///< Identity and publication state.
            std::unique_ptr<HostBinding> Callback; ///< Storage shared with published chains.
        };

        /// @param address Guest address whose active hooks to publish again, under the table lock.
        void Rebuild(guest::Address address);

        /// @param chain The chain.
        /// @return The address index files the chain under.
        static guest::Address GetKey(const BindingChain& chain) noexcept
        {
            return chain.Key;
        }

        /// Publishes layers as a new chain at an address, or removes the chain where they are
        /// empty. The chain it replaces stays alive. Called with the mutex held.
        ///
        /// @param address The guest address.
        /// @param layers The chain's layers, the first bound first.
        void Publish(guest::Address address, std::vector<BindingChain::Layer> layers);

        std::mutex mutex;                                      ///< Serializes changes.
        AddressMap<BindingChain, &BindingTable::GetKey> index; ///< The chain published at each address.
        std::vector<std::unique_ptr<BindingChain>> chains;     ///< Every chain ever made.
        /// @param address Address at which a new base binding supersedes all hooks.
        void RetireAt(guest::Address address);

        /// Base bindings retained for their original callers.
        std::vector<std::unique_ptr<HostBinding>> ownedBindings;
        std::vector<Registration> registrations; ///< Installation order independent of enable state.
        /// The bindings of hooks removed, which threads may still run.
        std::vector<std::unique_ptr<HostBinding>> retired;
    };
}

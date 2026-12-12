#pragma once

#include "support/AddressMap.hpp"

#include <bjit/hook/Manager.hpp>

#include <memory>
#include <mutex>
#include <optional>
#include <vector>

namespace bjit::translate
{
    /// The hooks of one guest instruction, in the order they were added, which is the order
    /// they run in.
    struct InstructionHookSet
    {
        /// One hook of the instruction.
        struct Entry
        {
            hook::ID ID;                       ///< The hook's ID.
            const hook::InstructionHook* Hook; ///< The hook, which the table owns.
        };

        guest::Address Key;       ///< The instruction's guest address.
        std::vector<Entry> Hooks; ///< In the order they run.
    };

    /// The guest instructions with hooks, which their translations call before running them.
    ///
    /// Sets and hooks are never freed, also once replaced, so that a thread running one is
    /// safe; but hooks removed go once hook::Manager::WaitForHooks has seen no thread in them.
    ///
    /// @note Thread-safe; Find takes no lock.
    class InstructionHookTable
    {
    public:
        /// Adds a hook to an instruction, after those it has.
        ///
        /// @param address The instruction's guest address.
        /// @param id The hook's ID.
        /// @param hook The hook, which the table keeps.
        void Add(guest::Address address, hook::ID id, hook::InstructionHook hook);
        /// Removes a hook, keeping it among the retired until TakeRetired takes it.
        ///
        /// @param id The hook's ID.
        /// @return The address of its instruction, or nothing where no such hook is set.
        std::optional<guest::Address> Remove(hook::ID id);

        /// @param address A guest address.
        /// @return The hooks of the instruction at @p address, or null where it has none.
        ///         The set stays valid after it is replaced.
        const InstructionHookSet* Find(guest::Address address) const noexcept
        {
            return index.find(address);
        }

        /// @param address A guest address.
        /// @return Whether the instruction at @p address has hooks.
        bool Contains(guest::Address address) const noexcept
        {
            return Find(address) != nullptr;
        }

        /// Takes the hooks removed since it was last called, for them to go once no thread
        /// runs them; Retire gives back those that must stay.
        ///
        /// @return The hooks removed.
        std::vector<std::unique_ptr<hook::InstructionHook>> TakeRetired();
        /// Gives back hooks TakeRetired took that a thread may still run, for a later
        /// TakeRetired to take again.
        ///
        /// @param hooks The hooks.
        void Retire(std::vector<std::unique_ptr<hook::InstructionHook>> hooks);

    private:
        /// @param set A set.
        /// @return Its key in the index.
        static guest::Address GetKey(const InstructionHookSet& set) noexcept
        {
            return set.Key;
        }

        /// Publishes hooks as the set of an address, or removes the address's set where they
        /// are none.
        ///
        /// @param address The instruction's guest address.
        /// @param hooks Its hooks, in the order they run.
        /// @note Called with the mutex held.
        void Publish(guest::Address address, std::vector<InstructionHookSet::Entry> hooks);

        /// Guards changes.
        std::mutex mutex;
        /// The set published for each address, found without a lock.
        AddressMap<InstructionHookSet, &InstructionHookTable::GetKey> index;
        /// Every set ever published, which are never freed.
        std::vector<std::unique_ptr<InstructionHookSet>> sets;
        /// The hooks set.
        std::vector<std::unique_ptr<hook::InstructionHook>> storedHooks;
        /// Hooks removed, which threads may still run.
        std::vector<std::unique_ptr<hook::InstructionHook>> retired;
    };
}

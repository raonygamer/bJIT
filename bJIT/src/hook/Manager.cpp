#include <bjit/hook/Manager.hpp>

#include "execute/Dispatcher.hpp"
#include "hook/Parts.hpp"

#include <algorithm>
#include <format>
#include <string_view>
#include <utility>

namespace bjit::hook
{
    namespace
    {
        /// Gives out a hook ID.
        ///
        /// @param parts The manager's state.
        /// @return The next ID, never zero.
        ID NextID(Manager::Parts& parts) noexcept
        {
            return ID{ parts.LastID.fetch_add(1, std::memory_order_relaxed) + 1 };
        }

        /// Drops the translations over an address, so that threads reach it through
        /// translations made with what is hooked there now.
        ///
        /// @param parts The manager's state.
        /// @param address The guest address whose hooks changed.
        /// @param why What changed, for the log.
        void Retranslate(Manager::Parts& parts, guest::Address address, std::string_view why)
        {
            const std::vector<const translate::Block*> removed = parts.Cache.Invalidate(address, address + 1);
            parts.Links.Forget(removed);
            if (!removed.empty())
            {
                parts.Diagnostics.Print(LogCategory::Invalidation, "Invalidate: dropped {} at 0x{:08X}: {}", removed.size(), address, why);
            }
        }
    }

    ID Manager::HookInstruction(guest::Address address, InstructionHook hook)
    {
        const ID id = NextID(parts);
        parts.InstructionHooks.Add(address, id, std::move(hook));
        Retranslate(parts, address, "instruction hooked");
        return id;
    }

    ID Manager::HookFunction(guest::Address address, guest::HostFunction function, guest::CallingConvention convention, std::uint32_t argumentCount, guest::BindingTraits traits)
    {
        const ID id = NextID(parts);
        parts.Bindings.Hook(address, id, execute::HostBinding{ .Function = std::move(function), .Convention = convention, .ArgumentCount = argumentCount, .Traits = traits });
        Retranslate(parts, address, "function hooked");
        return id;
    }

    ID Manager::HookReturn(guest::Address address, guest::HostFunction after, guest::CallingConvention convention, std::uint32_t argumentCount)
    {
        return HookFunction(
            address,
            [after = std::move(after)](guest::CallFrame& frame)
        {
            frame.CallOriginal();
            if (!frame.HasEnded())
            {
                after(frame);
            }
        },
            convention,
            argumentCount
        );
    }

    std::vector<Info> Manager::GetHooks() const
    {
        std::vector<Info> result;
        parts.Bindings.AppendHooks(result);
        parts.InstructionHooks.AppendHooks(result);
        std::ranges::sort(result, {}, &Info::ID);
        return result;
    }

    bool Manager::SetEnabled(ID id, bool enabled)
    {
        auto address = parts.InstructionHooks.ChangeHook(id, enabled);
        if (!address)
        {
            address = parts.Bindings.ChangeHook(id, enabled);
        }
        if (!address)
        {
            return false;
        }
        Retranslate(parts, *address, enabled ? "hook enabled" : "hook disabled");
        return true;
    }

    Result<void> Manager::Unhook(ID id)
    {
        if (const std::optional<guest::Address> address = parts.InstructionHooks.ChangeHook(id, std::nullopt))
        {
            Retranslate(parts, *address, "instruction hook removed");
            return {};
        }
        if (const std::optional<guest::Address> address = parts.Bindings.ChangeHook(id, std::nullopt))
        {
            // The translation of the address is the guest's code again where nothing is left
            // there, or else a call that keeps only what what is left needs.
            Retranslate(parts, *address, parts.Bindings.Contains(*address) ? "function hook removed" : "last function hook removed");
            return {};
        }
        return Fail(ErrorCode::NotFound, std::format("no hook {} is set", std::to_underlying(id)));
    }

    std::vector<ID> Manager::GetInstructionHooksAt(guest::Address address) const
    {
        std::vector<ID> ids;
        if (const translate::InstructionHookSet* set = parts.InstructionHooks.Find(address))
        {
            for (const translate::InstructionHookSet::Entry& entry : set->Hooks)
            {
                ids.push_back(entry.ID);
            }
        }
        return ids;
    }

    std::vector<ID> Manager::GetFunctionHooksAt(guest::Address address) const
    {
        std::vector<ID> ids;
        if (const execute::BindingChain* chain = parts.Bindings.Find(address))
        {
            // The last runs first.
            for (auto layer = chain->Layers.rbegin(); layer != chain->Layers.rend(); ++layer)
            {
                if (layer->ID != ID{})
                {
                    ids.push_back(layer->ID);
                }
            }
        }
        return ids;
    }

    bool Manager::WaitForHooks(std::chrono::milliseconds timeout)
    {
        const execute::Dispatcher* const caller = execute::Dispatcher::GetActive();
        const Activity::Thread* const thread = caller ? &caller->GetHooks() : nullptr;
        // Taken before the wait, so that hooks removed during it wait for the next.
        auto bindings = parts.Bindings.TakeRetired();
        auto instructionHooks = parts.InstructionHooks.TakeRetired();
        const bool left = parts.Activity.Wait(timeout, thread);
        // A caller in a hook may be in one of those removed, which must outlive it.
        if (!left || (thread && thread->IsInHook()))
        {
            parts.Bindings.Retire(std::move(bindings));
            parts.InstructionHooks.Retire(std::move(instructionHooks));
        }
        // The rest go here, outside the tables' locks.
        return left;
    }
}

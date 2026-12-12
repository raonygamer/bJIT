#include <bjit/HookManager.hpp>

#include "execute/Dispatcher.hpp"
#include "hook/HookParts.hpp"

#include <algorithm>
#include <format>
#include <string_view>
#include <utility>

namespace bjit
{
    namespace
    {
        HookID nextID(HookManager::Parts& parts) noexcept
        {
            return HookID{ parts.LastID.fetch_add(1, std::memory_order_relaxed) + 1 };
        }

        // Drops the translations over address, so that threads reach it through translations
        // made with what is hooked there now.
        void retranslate(HookManager::Parts& parts, guest::Address address, std::string_view why)
        {
            const std::vector<const translate::Block*> removed = parts.Cache.Invalidate(address, address + 1);
            parts.Links.Forget(removed);
            if (!removed.empty())
            {
                parts.Diagnostics.print(LogCategory::Invalidation, "dropped {} at 0x{:08X}: {}", removed.size(), address, why);
            }
        }
    }

    HookID HookManager::hookInstruction(guest::Address address, InstructionHook hook)
    {
        const HookID id = nextID(m_Parts);
        m_Parts.InstructionHooks.add(address, id, std::move(hook));
        retranslate(m_Parts, address, "instruction hooked");
        return id;
    }

    HookID HookManager::hookFunction(guest::Address address, guest::HostFunction function, guest::CallingConvention convention, std::uint32_t argumentCount)
    {
        const HookID id = nextID(m_Parts);
        m_Parts.Bindings.Hook(address, id, execute::HostBinding{ .Function = std::move(function), .Convention = convention, .ArgumentCount = argumentCount });
        retranslate(m_Parts, address, "function hooked");
        return id;
    }

    HookID HookManager::hookReturn(guest::Address address, guest::HostFunction after, guest::CallingConvention convention, std::uint32_t argumentCount)
    {
        return hookFunction(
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

    Result<void> HookManager::unhook(HookID id)
    {
        if (const std::optional<guest::Address> address = m_Parts.InstructionHooks.remove(id))
        {
            retranslate(m_Parts, *address, "instruction hook removed");
            return {};
        }
        if (const std::optional<guest::Address> address = m_Parts.Bindings.Unhook(id))
        {
            // Where nothing is left there, the translation of the address must be the
            // guest's code again; the call runs whatever is left otherwise.
            if (!m_Parts.Bindings.Contains(*address))
            {
                retranslate(m_Parts, *address, "last function hook removed");
            }
            return {};
        }
        return fail(ErrorCode::NotFound, std::format("no hook {} is set", std::to_underlying(id)));
    }

    std::vector<HookID> HookManager::instructionHooksAt(guest::Address address) const
    {
        std::vector<HookID> ids;
        if (const InstructionHookSet* set = m_Parts.InstructionHooks.find(address))
        {
            for (const InstructionHookSet::Entry& entry : set->Hooks)
            {
                ids.push_back(entry.ID);
            }
        }
        return ids;
    }

    std::vector<HookID> HookManager::functionHooksAt(guest::Address address) const
    {
        std::vector<HookID> ids;
        if (const execute::BindingChain* chain = m_Parts.Bindings.Find(address))
        {
            // The last runs first.
            for (auto layer = chain->Layers.rbegin(); layer != chain->Layers.rend(); ++layer)
            {
                if (layer->ID != HookID{})
                {
                    ids.push_back(layer->ID);
                }
            }
        }
        return ids;
    }

    bool HookManager::waitForHooks(std::chrono::milliseconds timeout)
    {
        const execute::Dispatcher* const caller = execute::Dispatcher::GetActive();
        const HookActivity::Thread* const thread = caller ? &caller->GetHooks() : nullptr;
        // Taken before the wait, so that hooks removed during it wait for the next.
        auto bindings = m_Parts.Bindings.TakeRetired();
        auto instructionHooks = m_Parts.InstructionHooks.takeRetired();
        const bool left = m_Parts.Activity.wait(timeout, thread);
        // A caller in a hook may be in one of those removed, which must outlive it.
        if (!left || (thread && thread->inHook()))
        {
            m_Parts.Bindings.Retire(std::move(bindings));
            m_Parts.InstructionHooks.retire(std::move(instructionHooks));
        }
        // The rest go here, outside the tables' locks.
        return left;
    }
}

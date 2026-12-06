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
        void retranslate(HookManager::Parts& parts, Address address, std::string_view why)
        {
            const std::vector<const TranslatedBlock*> removed = parts.Cache.invalidate(address, address + 1);
            parts.Links.forget(removed);
            if (!removed.empty())
            {
                parts.Diagnostics.print(LogCategory::Invalidation, "dropped {} translation{} over 0x{:08X} · {}", removed.size(), removed.size() == 1 ? "" : "s", address, why);
            }
        }
    }

    HookID HookManager::hookInstruction(Address address, InstructionHook hook)
    {
        const HookID id = nextID(m_Parts);
        m_Parts.InstructionHooks.add(address, id, std::move(hook));
        retranslate(m_Parts, address, "the instruction is hooked now");
        return id;
    }

    HookID HookManager::hookFunction(Address address, HostFunction function, CallingConvention convention, std::uint32_t argumentCount)
    {
        const HookID id = nextID(m_Parts);
        m_Parts.Bindings.hook(address, id, HostBinding{ .Function = std::move(function), .Convention = convention, .ArgumentCount = argumentCount });
        retranslate(m_Parts, address, "the function is hooked now");
        return id;
    }

    HookID HookManager::hookReturn(Address address, HostFunction after, CallingConvention convention, std::uint32_t argumentCount)
    {
        return hookFunction(
            address,
            [after = std::move(after)](CallFrame& frame)
        {
            frame.callOriginal();
            if (!frame.ended())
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
        if (const std::optional<Address> address = m_Parts.InstructionHooks.remove(id))
        {
            retranslate(m_Parts, *address, "a hook on the instruction was removed");
            return {};
        }
        if (const std::optional<Address> address = m_Parts.Bindings.unhook(id))
        {
            // Where nothing is left there, the translation of the address must be the
            // title's code again; the call runs whatever is left otherwise.
            if (!m_Parts.Bindings.contains(*address))
            {
                retranslate(m_Parts, *address, "the last hook on the function was removed");
            }
            return {};
        }
        return fail(ErrorCode::NotFound, std::format("no hook {} is set", std::to_underlying(id)));
    }

    std::vector<HookID> HookManager::instructionHooksAt(Address address) const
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

    std::vector<HookID> HookManager::functionHooksAt(Address address) const
    {
        std::vector<HookID> ids;
        if (const BindingChain* chain = m_Parts.Bindings.find(address))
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
        const Dispatcher* const caller = Dispatcher::active();
        const HookActivity::Thread* const thread = caller ? &caller->hooks() : nullptr;
        // Taken before the wait, so that hooks removed during it wait for the next.
        auto bindings = m_Parts.Bindings.takeRetired();
        auto instructionHooks = m_Parts.InstructionHooks.takeRetired();
        const bool left = m_Parts.Activity.wait(timeout, thread);
        // A caller in a hook may be in one of those removed, which must outlive it.
        if (!left || (thread && thread->inHook()))
        {
            m_Parts.Bindings.retire(std::move(bindings));
            m_Parts.InstructionHooks.retire(std::move(instructionHooks));
        }
        // The rest go here, outside the tables' locks.
        return left;
    }
}

#pragma once

#include "execute/BindingTable.hpp"
#include "hook/HookActivity.hpp"
#include "support/Log.hpp"
#include "translate/BlockLinker.hpp"
#include "translate/CodeCache.hpp"
#include "translate/InstructionHookTable.hpp"

#include <bjit/HookManager.hpp>

#include <atomic>
#include <cstdint>

namespace bjit
{
    // What a HookManager changes: the guest::Machine's.
    struct HookManager::Parts
    {
        execute::BindingTable& Bindings;
        InstructionHookTable& InstructionHooks;
        translate::CodeCache& Cache;
        translate::BlockLinker& Links;
        const Log& Diagnostics;
        HookActivity& Activity;
        std::atomic<std::uint64_t> LastID = 0;
    };
}

#pragma once

#include "execute/BindingTable.hpp"
#include "hook/Activity.hpp"
#include "support/Log.hpp"
#include "translate/BlockLinker.hpp"
#include "translate/CodeCache.hpp"
#include "translate/InstructionHookTable.hpp"

#include <bjit/hook/Manager.hpp>

#include <atomic>
#include <cstdint>

namespace bjit::hook
{
    /// What a hook::Manager changes: the guest::Machine's.
    struct Manager::Parts
    {
        execute::BindingTable& Bindings;                   ///< Host functions and their hooks.
        translate::InstructionHookTable& InstructionHooks; ///< The instruction hooks.
        translate::CodeCache& Cache;                       ///< The translations hooks drop.
        translate::BlockLinker& Links;                     ///< The links between translations.
        const Log& Diagnostics;                            ///< Logs the translations dropped.
        hook::Activity& Activity;                          ///< Which threads run hooks.
        std::atomic<std::uint64_t> LastID = 0;             ///< The last hook::ID given, or zero.
    };
}

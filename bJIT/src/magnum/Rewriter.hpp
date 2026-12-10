#pragma once

#include "magnum/StackForwarding.hpp"

#include <bjit/Backend.hpp>

#include <Zydis/Zydis.h>

#include <array>
#include <cstdint>

namespace bjit::magnum
{
    // Emits Magnum's rewrites into a block's translation, with the assembler of the
    // translation's backend: StackForwarding's stashes and the loads built from them. Each
    // backend's code is its own, in its folder (amd64/Rewriter.cpp); a backend without it
    // has nothing emitted, and its translation stays as the translator made it.
    //
    // It keeps which stash registers this translation filled, so that a load is built only
    // from stashes the translation itself filled.
    class Rewriter
    {
    public:
        Rewriter(Backend backend, BackendAssembler assembler) noexcept :
            m_Backend(backend),
            m_Assembler(assembler)
        {
        }

        // After the store the block's index'th instruction made of source, a register or an
        // immediate: its value also in action's stash register. False, having emitted
        // nothing, where the backend has no stashes.
        bool stash(const StackForwarding::Action& action, std::uint32_t index, const ZydisDecodedOperand& source);

        // In place of the load of destination, an XMM register, from the guest's stack at
        // displacement off ESP: its value built from the stash registers action takes its
        // lanes from, and the other lanes from memory. False, having emitted nothing, where
        // this translation did not fill each of those stashes by the instruction action
        // says, or the backend has no such loads.
        bool rebuild(const StackForwarding::Action& action, ZydisRegister destination, std::int32_t displacement);

        std::uint32_t stashedStores() const noexcept
        {
            return m_StashedStores;
        }

        std::uint32_t rebuiltLoads() const noexcept
        {
            return m_RebuiltLoads;
        }

    private:
        Backend m_Backend;
        BackendAssembler m_Assembler;
        // Which instruction last stashed into each stash register, in this translation.
        std::array<std::uint32_t, StackForwarding::StashRegisters> m_StashedBy{};
        std::array<bool, StackForwarding::StashRegisters> m_Stashed{};
        std::uint32_t m_StashedStores = 0;
        std::uint32_t m_RebuiltLoads = 0;
    };
}

#pragma once

#include <bjit/guest/Memory.hpp>

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

/// Inspection of translated guest code.
namespace bjit::guest
{
    /// What changed in a run of instructions during translation.
    enum class TranslationStage : std::uint8_t
    {
        Binding,    ///< Host dispatch replaces the guest entry.
        Hook,       ///< An instruction hook runs before the guest instruction.
        Watch,      ///< Reserved patch point.
        Rule,       ///< A translation rule supplied the host code.
        T1,         ///< Rewritten i386 instruction.
        StackMerge, ///< Several moves of ESP were folded together by Magnum T2.
        Stash,      ///< Magnum T2 kept the stored value in a host register.
        Rebuild,    ///< Magnum T2 reconstructed a load from earlier stores.
        Convert,    ///< Magnum T2 converted into a private register.
        Probe,      ///< Debugger probe prefix measured on request.
        Reuse,      ///< Magnum T2 kept an unchanged stack value in its original XMM.
    };

    /// One committed change with details expanded for the inspector.
    struct TranslationChange
    {
        TranslationStage Stage;     ///< Producer of the change.
        Address First;              ///< First guest instruction affected.
        Address Last;               ///< Last guest instruction affected, inclusive.
        std::string Detail;         ///< Rule name or the replacement instruction in Intel syntax.
        std::uint8_t HostBytes = 0; ///< Leading bytes contributed by this hook, probe or watch.
    };

    /// Snapshot of the directly entered part of a cached block. Offsets can coincide
    /// when an instruction emits nothing. A rule maps its entire range to First.
    struct TranslationView
    {
        std::uintptr_t Host;                                         ///< Host address corresponding to offset zero.
        std::vector<std::uint8_t> Code;                              ///< Host bytes copied while links were stable.
        std::vector<std::pair<std::uint32_t, Address>> Instructions; ///< Host offset and guest address, in emission order.
        std::vector<TranslationChange> Changes;                      ///< Sparse annotations, including overlapping stages.
        bool Debug;                                                  ///< The instruction debugger added probes and disabled optimizations.
        bool T1;                                                     ///< The guest pass was enabled for this translation.
        bool T2;                                                     ///< The host pass was enabled for this translation.
    };
}

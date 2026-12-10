#pragma once

#include <asmjit/a64.h>
#include <asmjit/x86.h>

#include <cstdint>
#include <variant>

namespace bjit
{
    // What translated code is: the host architecture a translation's code runs on, which
    // decides the assembler it is emitted with. Named as the architectures are, in
    // lowercase.
    enum class Backend : std::uint8_t
    {
        amd64,
        aarch64,
    };

    // The backend this build of bJIT translates for.
#if defined(__aarch64__) || defined(_M_ARM64)
    inline constexpr Backend HostBackend = Backend::aarch64;
#else
    inline constexpr Backend HostBackend = Backend::amd64;
#endif

    // The assembler a translation is emitted with: asmjit's x86 assembler for amd64, its
    // a64 one for aarch64, whichever its Backend says. Code that emits into a
    // translation, as translation rules and Magnum's rewrites do, takes the alternative of
    // the backend it is given, and has nothing to emit for a backend it does not know.
    using BackendAssembler = std::variant<asmjit::x86::Assembler*, asmjit::a64::Assembler*>;

    // The assembler of type Emitter, asmjit's x86 or a64 one, that assembler holds, or
    // null where it holds the other.
    template <typename Emitter>
    Emitter* assemblerOf(const BackendAssembler& assembler) noexcept
    {
        Emitter* const* held = std::get_if<Emitter*>(&assembler);
        return held != nullptr ? *held : nullptr;
    }
}

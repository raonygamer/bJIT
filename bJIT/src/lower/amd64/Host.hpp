#pragma once

#include "lower/Host.hpp"

// amd64 as the lowering's host. A general register's number is its encoding's, a vector
// register's its XMM number; the flags, MXCSR and the x87 control word are each their
// class's register 0.
namespace bjit::lower::amd64
{
    // R15, as in the direct translator's code.
    constexpr HostRegister Context{ RegisterClass::General, 15 };
    // R9 holds the guest's ESP: with based addressing, plus the guest's base, which is in
    // R12 then.
    constexpr HostRegister StackPointer{ RegisterClass::General, 9 };
    constexpr HostRegister Base{ RegisterClass::General, 12 };
    // R14, which no edge has guest state in: the stubs' and the indirect entries' own
    // take the guest address an indirect branch goes to in it, as the direct translator's
    // code gives it. The encoder's scratch otherwise.
    constexpr HostRegister ExitTarget{ RegisterClass::General, 14 };
    // The host's flags: no part of guest state's home, and no instruction's operand.
    constexpr HostRegister Flags{ RegisterClass::Flags, 0 };
    constexpr HostRegister VectorControl{ RegisterClass::VectorControl, 0 };
    constexpr HostRegister FloatControl{ RegisterClass::FloatControl, 0 };
    // The x87 stack as one, which the guest's is kept in between blocks that keep it
    // there: copied to the context and from it by the stubs' thunks.
    constexpr HostRegister FloatStack{ RegisterClass::FloatStack, 0 };

    // The host, as it is with based guest addressing or without: ESP's home holds a
    // pointer with the guest's base in it, and is read and written by copies only, where
    // addressing is based.
    const Host& host(bool based) noexcept;
}

#pragma once

#include "lower/Host.hpp"

// x86-64 as the lowering's host. A general register's number is its encoding's, a vector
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
    constexpr HostRegister Flags{ RegisterClass::Flags, 0 };
    constexpr HostRegister VectorControl{ RegisterClass::VectorControl, 0 };
    constexpr HostRegister FloatControl{ RegisterClass::FloatControl, 0 };

    const Host& host() noexcept;
}

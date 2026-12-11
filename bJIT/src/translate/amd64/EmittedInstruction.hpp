#pragma once

#include <asmjit/x86.h>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

// What all the amd64 code bJIT emits, lowered and direct translations and the stubs, is
// held to: no x87 or MMX instruction (docs/x87.md). The host's x87 and MMX state belongs
// to host code, and the guest's x87 lives in XMM8 and the context. Where emitted code is
// made from data, the lowered encoder's instruction codes and the direct translator's
// re-encodings, each instruction is checked by these, and one refused fails the
// translation. Fixed code is held to it after the fact: a test decodes the stubs whole, and
// the census every block's code, lowered and direct.
namespace bjit::amd64translation
{
    // Whether the instruction asmjit would encode is the x87's or MMX's: an x87 one,
    // FXSAVE and FXRSTOR, EMMS and FEMMS, and one with an x87 or MMX register operand.
    bool isX87OrMMX(asmjit::InstId id, std::span<const asmjit::Operand> operands) noexcept;
    // Whether the instruction encoded at the start of bytes, in 64-bit mode, is, as above;
    // also where the bytes do not decode.
    bool isX87OrMMX(std::span<const std::uint8_t> bytes) noexcept;
    // Where code, instructions alone, decoded from its start, has one, or bytes that are
    // no instruction.
    std::optional<std::size_t> firstX87OrMMX(std::span<const std::uint8_t> code) noexcept;
}

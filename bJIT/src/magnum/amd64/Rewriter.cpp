#include "magnum/amd64/Rewriter.hpp"

#include "translate/amd64/Registers.hpp"

namespace bjit::magnum::amd64
{
    namespace x86 = asmjit::x86;

    namespace
    {
        x86::Vec stashRegister(std::int32_t stash)
        {
            return x86::xmm(static_cast<std::uint32_t>(StackForwarding::FirstStash + stash));
        }

        // The guest's stack slot at displacement off ESP, as translated code reaches it
        // through R9 with either addressing.
        x86::Mem stackSlot(std::int32_t displacement)
        {
            return x86::dword_ptr(x86::r9, displacement);
        }
    }

    void stash(x86::Assembler& assembler, std::uint8_t stash, const ZydisDecodedOperand& source)
    {
        const x86::Vec stashed = stashRegister(stash);
        if (source.type == ZYDIS_OPERAND_TYPE_IMMEDIATE)
        {
            assembler.mov(x86::r14d, static_cast<std::uint32_t>(source.imm.value.u));
            assembler.movd(stashed, x86::r14d);
        }
        else if (amd64translation::isGPR32(source.reg.value))
        {
            assembler.movd(stashed, amd64translation::hostGPR32(source.reg.value));
        }
        else
        {
            assembler.movaps(stashed, amd64translation::guestXMM(source.reg.value));
        }
    }

    void rebuild(x86::Assembler& assembler, const StackForwarding::Action& action, ZydisRegister destination, std::int32_t displacement)
    {
        const x86::Vec target = amd64translation::guestXMM(destination);
        // Lane's value: its stash register, or temporary loaded from memory.
        const auto lane = [&](std::uint8_t index, x86::Vec temporary)
        {
            const std::int8_t stash = action.Lanes[index];
            if (stash != StackForwarding::FromMemory)
            {
                return stashRegister(stash);
            }
            assembler.movss(temporary, stackSlot(displacement + index * 4));
            return temporary;
        };
        const auto first = [&](std::uint8_t index, x86::Vec into)
        {
            const std::int8_t stash = action.Lanes[index];
            if (stash != StackForwarding::FromMemory)
            {
                assembler.movaps(into, stashRegister(stash));
            }
            else
            {
                assembler.movss(into, stackSlot(displacement + index * 4));
            }
        };
        first(0, target);
        assembler.unpcklps(target, lane(1, x86::xmm9));
        first(2, x86::xmm10);
        assembler.unpcklps(x86::xmm10, lane(3, x86::xmm11));
        assembler.movlhps(target, x86::xmm10);
    }
}

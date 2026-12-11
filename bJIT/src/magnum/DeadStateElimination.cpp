#include "magnum/BlockPass.hpp"

#include "bil/ValueForm.hpp"

#include <algorithm>
#include <bit>
#include <cstdint>
#include <optional>
#include <vector>

namespace bjit::magnum
{
    namespace
    {
        using bil::Opcode;
        using bil::Operation;

        // A slot of an array a later write covers, before anything reads the array: at an
        // index of the form At, by a value of Width bits.
        struct Covered
        {
            std::uint32_t Array;
            bil::Offset At;
            unsigned Width;
        };

        // The index of an array whose length is a power of two, in a form two indexes of the
        // same slot share; another array's, or a write past its slots, is never covered.
        std::optional<bil::Offset> coverable(const bil::Block& block, const bil::SlotArray& array, std::uint32_t index)
        {
            if (!std::has_single_bit(array.Length))
            {
                return std::nullopt;
            }
            return bil::indexOf(block, index, array.Length);
        }

        // The operations where every slot is seen at its home: barriers, side exits, faults
        // raised and the ways out of the block.
        bool seesAllState(Opcode code)
        {
            return code == Opcode::Barrier || code == Opcode::ExitIf || code == Opcode::FaultIf || bil::info(code).Terminator;
        }

        // The operations from a stack's top. None is removed: what one writes, no later
        // write is known to cover.
        bool readsStack(Opcode code)
        {
            return code == Opcode::GetStateFromTop || code == Opcode::SetStateFromTop || code == Opcode::PushState || code == Opcode::PopState || code == Opcode::HoldState;
        }
    }

    void eliminateDeadState(bil::Block& block)
    {
        const std::uint32_t slotCount = block.Layout->size();
        thread_local std::vector<bool> s_Read;
        std::vector<bool>& read = s_Read;
        read.assign(slotCount, true);
        thread_local std::vector<Covered> s_Covered;
        std::vector<Covered>& covered = s_Covered;
        covered.clear();
        const auto uncover = [&](std::uint32_t array)
        {
            std::erase_if(covered, [&](const Covered& entry)
            {
                return entry.Array == array;
            });
        };
        // Whether a write of width bits to the array's slot at is covered, and if not, that
        // it covers the slot for the writes before it.
        const auto cover = [&](std::uint32_t array, bil::Offset at, unsigned width)
        {
            const bool found = std::ranges::any_of(covered, [&](const Covered& entry)
            {
                return entry.Array == array && entry.At.Base == at.Base && entry.At.Constant == at.Constant && entry.Width >= width;
            });
            if (!found)
            {
                covered.push_back({ .Array = array, .At = at, .Width = width });
            }
            return found;
        };
        const auto dead = [&](Operation& operation)
        {
            // A constant nothing uses takes its place, for eliminateDeadOperations to remove.
            operation = { .Code = Opcode::Const, .DataType = bil::Type::I1, .Operands = {}, .Immediate = 0, .Auxiliary = 0, .Source = operation.Source };
        };
        for (std::uint32_t at = static_cast<std::uint32_t>(block.Operations.size()); at-- > 0;)
        {
            Operation& operation = block.Operations[at];
            const auto slot = static_cast<std::uint32_t>(operation.Immediate);
            if (operation.Code == Opcode::SetState)
            {
                const unsigned width = bil::bitWidth(operation.DataType);
                const bil::SlotArray* array = block.Layout->arrayOf(slot);
                // A slot of an array, written at its number, covers the indexes that reach it.
                const bool covers = array && std::has_single_bit(array->Length) && cover(array->First, { .Base = bil::Offset::Absolute, .Constant = slot - array->First }, width);
                if (!read[slot] || covers)
                {
                    dead(operation);
                }
                read[slot] = false;
            }
            else if (operation.Code == Opcode::SetStateAt)
            {
                const bil::SlotArray* array = block.Layout->arrayAt(slot);
                if (const std::optional<bil::Offset> at = coverable(block, *array, operation.Operands[0]); at && cover(array->First, *at, bil::bitWidth(operation.DataType)))
                {
                    dead(operation);
                }
            }
            else if (operation.Code == Opcode::GetState)
            {
                read[slot] = true;
                if (const bil::SlotArray* array = block.Layout->arrayOf(slot))
                {
                    uncover(array->First);
                }
            }
            else if (operation.Code == Opcode::GetStateAt)
            {
                const bil::SlotArray* array = block.Layout->arrayAt(slot);
                std::fill_n(read.begin() + array->First, array->Length, true);
                uncover(array->First);
            }
            else if (readsStack(operation.Code))
            {
                // The top finds its entries, and what changes the stack computes the top
                // and the bits that say which entries hold a value from what they were;
                // a push stores the cached top, and a read may be of it.
                const bil::SlotArray* array = block.Layout->arrayAt(slot);
                for (const std::uint32_t found : { array->Top, array->Held, array->Cached })
                {
                    if (found == bil::NoSlot)
                    {
                        continue;
                    }
                    read[found] = true;
                    if (const bil::SlotArray* of = block.Layout->arrayOf(found))
                    {
                        uncover(of->First);
                    }
                }
                if (operation.Code == Opcode::GetStateFromTop)
                {
                    std::fill_n(read.begin() + array->First, array->Length, true);
                    uncover(array->First);
                }
            }
            else if (seesAllState(operation.Code))
            {
                std::fill(read.begin(), read.end(), true);
                covered.clear();
            }
        }
    }
}

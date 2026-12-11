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

        constexpr std::uint32_t Unknown = 0xFFFFFFFF;

        // The value a slot of an array holds at an index of the form At: two indexes of one
        // form name one slot, and of one base and different constants, different slots.
        struct Indexed
        {
            std::uint32_t Array;
            bil::Offset At;
            std::uint32_t Value;
        };

        // The form of an index into an array whose length is a power of two, where it has a
        // base; a constant one the operation names as its slot.
        std::optional<bil::Offset> formOf(const bil::Block& block, const bil::SlotArray& array, std::uint32_t index)
        {
            if (!std::has_single_bit(array.Length))
            {
                return std::nullopt;
            }
            const bil::Offset form = bil::indexOf(block, index, array.Length);
            return form.Base != bil::Offset::Absolute ? std::optional(form) : std::nullopt;
        }

        // A getstateat or setstateat at a constant index, as the getstate or setstate of
        // the slot it indexes; setstateat's value becomes its only operand. Into an array
        // whose length is a power of two, an index computed from a constant by the adds,
        // subtracts and masks bil::indexOf follows is one, as a stack's are where its top
        // is.
        void resolveIndex(Operation& operation, const bil::Block& block)
        {
            const bil::SlotArray* array = block.Layout->arrayAt(static_cast<std::uint32_t>(operation.Immediate));
            const Operation& index = block.Operations[operation.Operands[0]];
            std::uint32_t at = 0;
            if (index.Code == Opcode::Const)
            {
                at = static_cast<std::uint32_t>(index.Immediate) % array->Length;
            }
            else if (std::has_single_bit(array->Length))
            {
                const bil::Offset form = bil::indexOf(block, operation.Operands[0], array->Length);
                if (form.Base != bil::Offset::Absolute)
                {
                    return;
                }
                at = form.Constant;
            }
            else
            {
                return;
            }
            const std::uint32_t slot = array->First + at;
            if (operation.Code == Opcode::GetStateAt)
            {
                operation = { .Code = Opcode::GetState, .DataType = operation.DataType, .Operands = {}, .Immediate = slot, .Auxiliary = 0, .Source = operation.Source };
            }
            else
            {
                operation = { .Code = Opcode::SetState, .DataType = operation.DataType, .Operands = { operation.Operands[1] }, .Immediate = slot, .Auxiliary = 0, .Source = operation.Source };
            }
        }
    }

    void forwardState(bil::Block& block)
    {
        const std::uint32_t slotCount = block.Layout->size();
        thread_local std::vector<std::uint32_t> s_Known;
        thread_local std::vector<std::uint32_t> s_Replacement;
        thread_local std::vector<Indexed> s_Indexed;
        std::vector<std::uint32_t>& known = s_Known;
        std::vector<std::uint32_t>& replacement = s_Replacement;
        std::vector<Indexed>& indexed = s_Indexed;
        known.assign(slotCount, Unknown);
        replacement.resize(block.Operations.size());
        indexed.clear();
        const auto forget = [&](std::uint32_t first, std::uint32_t count)
        {
            std::fill_n(known.begin() + first, count, Unknown);
        };
        const auto forgetIndexed = [&](std::uint32_t array)
        {
            std::erase_if(indexed, [&](const Indexed& entry)
            {
                return entry.Array == array;
            });
        };
        for (std::uint32_t at = 0; at < block.Operations.size(); at++)
        {
            Operation& operation = block.Operations[at];
            replacement[at] = at;
            const std::uint32_t operandCount = bil::operandCount(operation);
            for (std::uint32_t i = 0; i < operandCount; i++)
            {
                operation.Operands[i] = replacement[operation.Operands[i]];
            }
            if (operation.Code == Opcode::GetStateAt || operation.Code == Opcode::SetStateAt)
            {
                resolveIndex(operation, block);
            }
            const auto slot = static_cast<std::uint32_t>(operation.Immediate);
            if (operation.Code == Opcode::GetState)
            {
                if (known[slot] != Unknown)
                {
                    replacement[at] = known[slot];
                }
                else
                {
                    known[slot] = at;
                }
            }
            else if (operation.Code == Opcode::SetState)
            {
                known[slot] = operation.Operands[0];
                // A slot of an array, which an index may name.
                if (const bil::SlotArray* array = block.Layout->arrayOf(slot))
                {
                    forgetIndexed(array->First);
                }
            }
            else if (operation.Code == Opcode::GetStateAt)
            {
                const bil::SlotArray& array = *block.Layout->arrayAt(slot);
                if (const std::optional<bil::Offset> form = formOf(block, array, operation.Operands[0]))
                {
                    const auto same = std::ranges::find_if(indexed, [&](const Indexed& entry)
                    {
                        return entry.Array == array.First && entry.At.Base == form->Base && entry.At.Constant == form->Constant;
                    });
                    if (same != indexed.end())
                    {
                        replacement[at] = same->Value;
                    }
                    else
                    {
                        indexed.push_back({ .Array = array.First, .At = *form, .Value = at });
                    }
                }
            }
            else if (operation.Code == Opcode::SetStateAt)
            {
                const bil::SlotArray& array = *block.Layout->arrayAt(slot);
                forget(array.First, array.Length);
                const std::optional<bil::Offset> form = formOf(block, array, operation.Operands[0]);
                // What another form of the same base names stays; what another base may name
                // goes.
                std::erase_if(indexed, [&](const Indexed& entry)
                {
                    return entry.Array == array.First && (!form || entry.At.Base != form->Base || entry.At.Constant == form->Constant);
                });
                if (form)
                {
                    indexed.push_back({ .Array = array.First, .At = *form, .Value = operation.Operands[1] });
                }
            }
            else if (operation.Code == Opcode::SetStateFromTop || operation.Code == Opcode::PushState || operation.Code == Opcode::PopState || operation.Code == Opcode::HoldState)
            {
                // Which entry it writes the stack's top says, which the pass does not
                // follow: any of the array's may be; the top and the bits that say which
                // entries hold a value are others from here.
                const bil::SlotArray& array = *block.Layout->arrayAt(slot);
                forget(array.First, array.Length);
                forgetIndexed(array.First);
                for (const std::uint32_t changed : { array.Top, array.Held, array.Cached })
                {
                    if (changed == bil::NoSlot)
                    {
                        continue;
                    }
                    known[changed] = Unknown;
                    if (const bil::SlotArray* of = block.Layout->arrayOf(changed))
                    {
                        forgetIndexed(of->First);
                    }
                }
            }
            else if (operation.Code == Opcode::Barrier || operation.Code == Opcode::Call || operation.Code == Opcode::CallIndirect)
            {
                // A hook may read or change anything, and a call's return comes back to
                // another block.
                forget(0, slotCount);
                indexed.clear();
            }
        }
    }
}

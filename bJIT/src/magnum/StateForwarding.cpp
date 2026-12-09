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
        using bil::Op;
        using bil::Opcode;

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
        // base; a constant one the op names as its slot.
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
        // the slot it indexes; setstateat's value becomes its only operand.
        void resolveIndex(Op& op, const bil::Block& block)
        {
            const Op& index = block.Ops[op.Operands[0]];
            if (index.Code != Opcode::Const)
            {
                return;
            }
            const bil::SlotArray* array = block.Layout->arrayAt(static_cast<std::uint32_t>(op.Immediate));
            const std::uint32_t slot = array->First + static_cast<std::uint32_t>(index.Immediate) % array->Length;
            if (op.Code == Opcode::GetStateAt)
            {
                op = { .Code = Opcode::GetState, .DataType = op.DataType, .Operands = {}, .Immediate = slot, .Auxiliary = 0, .Source = op.Source };
            }
            else
            {
                op = { .Code = Opcode::SetState, .DataType = op.DataType, .Operands = { op.Operands[1] }, .Immediate = slot, .Auxiliary = 0, .Source = op.Source };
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
        replacement.resize(block.Ops.size());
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
        for (std::uint32_t at = 0; at < block.Ops.size(); at++)
        {
            Op& op = block.Ops[at];
            replacement[at] = at;
            const std::uint32_t operandCount = bil::info(op.Code).OperandCount;
            for (std::uint32_t i = 0; i < operandCount; i++)
            {
                op.Operands[i] = replacement[op.Operands[i]];
            }
            if (op.Code == Opcode::GetStateAt || op.Code == Opcode::SetStateAt)
            {
                resolveIndex(op, block);
            }
            const auto slot = static_cast<std::uint32_t>(op.Immediate);
            if (op.Code == Opcode::GetState)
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
            else if (op.Code == Opcode::SetState)
            {
                known[slot] = op.Operands[0];
                // A slot of an array, which an index may name.
                if (const bil::SlotArray* array = block.Layout->arrayOf(slot))
                {
                    forgetIndexed(array->First);
                }
            }
            else if (op.Code == Opcode::GetStateAt)
            {
                const bil::SlotArray& array = *block.Layout->arrayAt(slot);
                if (const std::optional<bil::Offset> form = formOf(block, array, op.Operands[0]))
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
            else if (op.Code == Opcode::SetStateAt)
            {
                const bil::SlotArray& array = *block.Layout->arrayAt(slot);
                forget(array.First, array.Length);
                const std::optional<bil::Offset> form = formOf(block, array, op.Operands[0]);
                // What another form of the same base names stays; what another base may name
                // goes.
                std::erase_if(indexed, [&](const Indexed& entry)
                {
                    return entry.Array == array.First && (!form || entry.At.Base != form->Base || entry.At.Constant == form->Constant);
                });
                if (form)
                {
                    indexed.push_back({ .Array = array.First, .At = *form, .Value = op.Operands[1] });
                }
            }
            else if (op.Code == Opcode::Barrier)
            {
                // A hook may read or change anything it names, as may an instruction run as
                // it is.
                for (std::uint32_t named = 0; named < slotCount; named++)
                {
                    if (bil::namesSlot(op, named))
                    {
                        known[named] = Unknown;
                        if (const bil::SlotArray* array = block.Layout->arrayOf(named))
                        {
                            forgetIndexed(array->First);
                        }
                    }
                }
            }
            else if (op.Code == Opcode::Call || op.Code == Opcode::CallIndirect)
            {
                // A call's return comes back to another block.
                forget(0, slotCount);
                indexed.clear();
            }
        }
    }
}

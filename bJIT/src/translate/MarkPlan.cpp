#include "translate/MarkPlan.hpp"

#include <bjit/guest/Memory.hpp>

#include <algorithm>
#include <optional>

namespace bjit
{
    namespace
    {
        constexpr std::int64_t s_PageSize = std::int64_t{ 1 } << guest::WriteMarks::PageShift;

        ZydisRegister widened(ZydisRegister reg)
        {
            return reg == ZYDIS_REGISTER_NONE ? reg : ZydisRegisterGetLargestEnclosing(ZYDIS_MACHINE_MODE_LONG_64, reg);
        }

        bool isAddressRegister(ZydisRegister reg)
        {
            return reg == ZYDIS_REGISTER_NONE || (reg >= ZYDIS_REGISTER_EAX && reg <= ZYDIS_REGISTER_EDI);
        }

        // Instructions the translator gives code of their own, which marks what they store.
        bool translatedApart(const ZydisDecodedInstruction& instruction)
        {
            switch (instruction.mnemonic)
            {
            case ZYDIS_MNEMONIC_PUSH:
            case ZYDIS_MNEMONIC_POP:
            case ZYDIS_MNEMONIC_PUSHFD:
            case ZYDIS_MNEMONIC_POPFD:
            case ZYDIS_MNEMONIC_PUSHAD:
            case ZYDIS_MNEMONIC_POPAD:
            case ZYDIS_MNEMONIC_LEAVE:
            case ZYDIS_MNEMONIC_ENTER:
            case ZYDIS_MNEMONIC_PUSHF:
            case ZYDIS_MNEMONIC_POPF:
            case ZYDIS_MNEMONIC_PUSHA:
            case ZYDIS_MNEMONIC_POPA:
            case ZYDIS_MNEMONIC_WBINVD:
                return true;
            default:
                return endsBlock(instruction);
            }
        }

        // A store that can share its marks: to an operand of its own, once, through the
        // flat segments and registers it leaves alone.
        struct Store
        {
            ZydisRegister Base = ZYDIS_REGISTER_NONE;
            ZydisRegister Index = ZYDIS_REGISTER_NONE;
            std::uint8_t Scale = 0;
            std::int64_t First = 0;
            std::int64_t End = 0;
        };

        bool writesRegister(const DecodedInstruction& decoded, ZydisRegister reg)
        {
            if (reg == ZYDIS_REGISTER_NONE)
            {
                return false;
            }
            for (std::uint8_t i = 0; i < decoded.Instruction.operand_count; i++)
            {
                const ZydisDecodedOperand& operand = decoded.Operands[i];
                if (operand.type == ZYDIS_OPERAND_TYPE_REGISTER && (operand.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE) != 0 && widened(operand.reg.value) == reg)
                {
                    return true;
                }
            }
            return false;
        }

        std::optional<Store> shareableStore(const DecodedInstruction& decoded)
        {
            const ZydisDecodedInstruction& instruction = decoded.Instruction;
            if (translatedApart(instruction) || (instruction.attributes & ZYDIS_ATTRIB_HAS_REP) != 0)
            {
                return std::nullopt;
            }
            std::optional<Store> found;
            for (std::uint8_t i = 0; i < instruction.operand_count; i++)
            {
                const ZydisDecodedOperand& operand = decoded.Operands[i];
                if (operand.type != ZYDIS_OPERAND_TYPE_MEMORY || operand.mem.type != ZYDIS_MEMOP_TYPE_MEM || (operand.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE) == 0)
                {
                    continue;
                }
                const bool flat = operand.mem.segment == ZYDIS_REGISTER_DS || operand.mem.segment == ZYDIS_REGISTER_SS || operand.mem.segment == ZYDIS_REGISTER_ES;
                if (found || i >= instruction.operand_count_visible || !flat || operand.mem.base == ZYDIS_REGISTER_ESP || !isAddressRegister(operand.mem.base) || !isAddressRegister(operand.mem.index) || operand.size < 8)
                {
                    return std::nullopt;
                }
                found = Store{
                    .Base = widened(operand.mem.base),
                    .Index = widened(operand.mem.index),
                    .Scale = operand.mem.index == ZYDIS_REGISTER_NONE ? std::uint8_t{ 0 } : operand.mem.scale,
                    .First = operand.mem.disp.value,
                    .End = operand.mem.disp.value + operand.size / 8,
                };
            }
            if (found && (writesRegister(decoded, found->Base) || writesRegister(decoded, found->Index)))
            {
                return std::nullopt;
            }
            return found;
        }

        // Stores gathered through one base and index, the last of them at Last.
        struct Gathered
        {
            Store Span;
            std::uint32_t Last = 0;
            std::uint32_t Count = 0;
        };
    }

    std::vector<MarkPlan> MarkPlan::plan(std::span<const DecodedInstruction> block)
    {
        std::vector<MarkPlan> plans(block.size());
        std::vector<Gathered> open;
        const auto close = [&](const Gathered& gathered)
        {
            if (gathered.Count > 1)
            {
                plans[gathered.Last] = MarkPlan{
                    .Mark = Kind::Span,
                    .First = static_cast<std::int32_t>(gathered.Span.First),
                    .Size = static_cast<std::int32_t>(gathered.Span.End - gathered.Span.First),
                };
            }
        };
        for (std::uint32_t index = 0; index < block.size(); index++)
        {
            const DecodedInstruction& decoded = block[index];
            // A rule's translation marks what it stores itself.
            if (decoded.barrier() || decoded.Ruled)
            {
                std::ranges::for_each(open, close);
                open.clear();
            }
            if (const std::optional<Store> store = decoded.Ruled ? std::nullopt : shareableStore(decoded))
            {
                const auto same = std::ranges::find_if(open, [&](const Gathered& gathered)
                {
                    return gathered.Span.Base == store->Base && gathered.Span.Index == store->Index && gathered.Span.Scale == store->Scale;
                });
                const std::int64_t first = same != open.end() ? std::min(same->Span.First, store->First) : 0;
                const std::int64_t end = same != open.end() ? std::max(same->Span.End, store->End) : 0;
                if (same != open.end() && end - first <= s_PageSize && first >= INT32_MIN && first <= INT32_MAX)
                {
                    plans[same->Last].Mark = Kind::Later;
                    same->Span.First = first;
                    same->Span.End = end;
                    same->Last = index;
                    same->Count++;
                }
                else
                {
                    if (same != open.end())
                    {
                        close(*same);
                        open.erase(same);
                    }
                    open.push_back(Gathered{ .Span = *store, .Last = index, .Count = 1 });
                }
            }
            // What the instruction changes ends what was gathered through it.
            std::erase_if(open, [&](const Gathered& gathered)
            {
                const bool changed = writesRegister(decoded, gathered.Span.Base) || writesRegister(decoded, gathered.Span.Index);
                if (changed)
                {
                    close(gathered);
                }
                return changed;
            });
        }
        std::ranges::for_each(open, close);
        return plans;
    }
}

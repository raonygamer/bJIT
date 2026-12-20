#include "translate/WritePlan.hpp"

#include <bjit/guest/Memory.hpp>

#include <algorithm>
#include <optional>

namespace bjit::translate
{
    namespace
    {
        /// The size of the pages guest::WriteMarks marks, in bytes.
        constexpr std::int64_t PageSize = std::int64_t{ 1 } << guest::WriteMarks::PageShift;

        /// @param reg A register, or none.
        /// @return The 64-bit register that holds @p reg, or none.
        ZydisRegister Widened(ZydisRegister reg)
        {
            return reg == ZYDIS_REGISTER_NONE ? reg : ZydisRegisterGetLargestEnclosing(ZYDIS_MACHINE_MODE_LONG_64, reg);
        }

        /// @param reg A register, or none.
        /// @return Whether @p reg is none or a 32-bit general register, as a shareable store's
        ///         base or index must be.
        bool IsAddressRegister(ZydisRegister reg)
        {
            return reg == ZYDIS_REGISTER_NONE || (reg >= ZYDIS_REGISTER_EAX && reg <= ZYDIS_REGISTER_EDI);
        }

        /// Whether the translator gives an instruction code of its own, which marks what it
        /// stores.
        ///
        /// @param instruction The decoded instruction.
        /// @return True for stack instructions such as PUSH and ENTER, WBINVD, and those that
        ///         end the block.
        bool IsTranslatedApart(const ZydisDecodedInstruction& instruction)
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
                return EndsBlock(instruction);
            }
        }

        /// A store that can share its marks: to an operand of its own, once, through the
        /// flat segments and registers it leaves alone.
        struct Store
        {
            ZydisRegister Base = ZYDIS_REGISTER_NONE;  ///< Its base, widened to 64 bits, or none.
            ZydisRegister Index = ZYDIS_REGISTER_NONE; ///< Its index, widened to 64 bits, or none.
            std::uint8_t Scale = 0;                    ///< Its index's scale, 0 without an index.
            std::int64_t First = 0;                    ///< The displacement of its first byte.
            std::int64_t End = 0;                      ///< The displacement past its last byte.
        };

        /// @param decoded The decoded instruction.
        /// @param reg A 64-bit register, or none.
        /// @return Whether the instruction writes @p reg, through any of its parts.
        bool WritesRegister(const translate::DecodedInstruction& decoded, ZydisRegister reg)
        {
            if (reg == ZYDIS_REGISTER_NONE)
            {
                return false;
            }
            for (std::uint8_t i = 0; i < decoded.Instruction.operand_count; i++)
            {
                const ZydisDecodedOperand& operand = decoded.Operands[i];
                if (operand.type == ZYDIS_OPERAND_TYPE_REGISTER && (operand.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE) != 0 && Widened(operand.reg.value) == reg)
                {
                    return true;
                }
            }
            return false;
        }

        /// @param decoded The decoded instruction.
        /// @return Its store, where it can share its marks; nothing where it stores nothing or
        ///         cannot share them.
        std::optional<Store> GetShareableStore(const translate::DecodedInstruction& decoded)
        {
            const ZydisDecodedInstruction& instruction = decoded.Instruction;
            if (IsTranslatedApart(instruction) || (instruction.attributes & ZYDIS_ATTRIB_HAS_REP) != 0)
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
                if (found || i >= instruction.operand_count_visible || !flat || operand.mem.base == ZYDIS_REGISTER_ESP || !IsAddressRegister(operand.mem.base) || !IsAddressRegister(operand.mem.index) || operand.size < 8)
                {
                    return std::nullopt;
                }
                found = Store{
                    .Base = Widened(operand.mem.base),
                    .Index = Widened(operand.mem.index),
                    .Scale = operand.mem.index == ZYDIS_REGISTER_NONE ? std::uint8_t{ 0 } : operand.mem.scale,
                    .First = operand.mem.disp.value,
                    .End = operand.mem.disp.value + operand.size / 8,
                };
            }
            if (found && (WritesRegister(decoded, found->Base) || WritesRegister(decoded, found->Index)))
            {
                return std::nullopt;
            }
            return found;
        }

        /// Stores gathered through one base and index, the last of them at Last.
        struct Gathered
        {
            Store Span;              ///< The bytes they write together.
            std::uint32_t Last = 0;  ///< The index of the last of them in the block.
            std::uint32_t Count = 0; ///< How many there are.
        };
    }

    std::vector<WritePlan> WritePlan::Plan(std::span<const translate::DecodedInstruction> block)
    {
        std::vector<WritePlan> plans(block.size());
        std::vector<Gathered> open;
        const auto close = [&](const Gathered& gathered)
        {
            if (gathered.Count > 1)
            {
                plans[gathered.Last] = WritePlan{
                    .Mark = Kind::Span,
                    .First = static_cast<std::int32_t>(gathered.Span.First),
                    .Size = static_cast<std::int32_t>(gathered.Span.End - gathered.Span.First),
                };
            }
        };
        for (std::uint32_t index = 0; index < block.size(); index++)
        {
            const translate::DecodedInstruction& decoded = block[index];
            // A rule marks its own stores. A taken branch must not bypass
            // the marks of stores before it, even with an inline fallthrough.
            if (decoded.IsBarrier() || decoded.Ruled || decoded.Instruction.meta.category == ZYDIS_CATEGORY_COND_BR)
            {
                std::ranges::for_each(open, close);
                open.clear();
            }
            if (const std::optional<Store> store = decoded.Ruled ? std::nullopt : GetShareableStore(decoded))
            {
                const auto same = std::ranges::find_if(open, [&](const Gathered& gathered)
                {
                    return gathered.Span.Base == store->Base && gathered.Span.Index == store->Index && gathered.Span.Scale == store->Scale;
                });
                const std::int64_t first = same != open.end() ? std::min(same->Span.First, store->First) : 0;
                const std::int64_t end = same != open.end() ? std::max(same->Span.End, store->End) : 0;
                if (same != open.end() && end - first <= PageSize && first >= INT32_MIN && first <= INT32_MAX)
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
                const bool changed = WritesRegister(decoded, gathered.Span.Base) || WritesRegister(decoded, gathered.Span.Index);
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

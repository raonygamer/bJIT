#include "lower/Demand.hpp"

#include "lower/Division.hpp"
#include "lower/Gathering.hpp"

#include "lower/Form.hpp"

#include <bjit/Memory.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <ranges>
#include <utility>
#include <vector>

namespace bjit::lower
{
    namespace
    {
        // What the operations of a block read each value for, found once for the block:
        // how many read it; whether a flagsof is of the sum or the difference it is, of its
        // operands, as an addition's, a subtraction's, an increment's or a decrement's; and
        // whether one reads it other than to fold it, by an access's address or an
        // addition or a subtraction of a constant of 32 bits to it.
        struct Readers
        {
            std::vector<std::uint32_t> Count;
            std::vector<bool> FlagsTaken;
            std::vector<bool> Unfolded;
            // The additions and subtractions by their operand 0: the last of each value's,
            // and the one before each.
            std::vector<std::uint32_t> LastSum;
            std::vector<std::uint32_t> SumBefore;

            void find(const bil::Block& code)
            {
                constexpr std::uint32_t None = UINT32_MAX;
                const std::size_t count = code.Operations.size();
                Count.assign(count, 0);
                FlagsTaken.assign(count, false);
                Unfolded.assign(count, false);
                LastSum.assign(count, None);
                SumBefore.assign(count, None);
                for (std::uint32_t at = 0; at < count; at++)
                {
                    const bil::Operation& operation = code.Operations[at];
                    const std::uint32_t operands = bil::operandCount(operation);
                    for (std::uint32_t operand = 0; operand < operands; operand++)
                    {
                        const std::uint32_t read = operation.Operands[operand];
                        Count[read]++;
                        const bool addressed = (operation.Code == bil::Opcode::Load || operation.Code == bil::Opcode::Store) && operand == 0;
                        const bool offset = (operation.Code == bil::Opcode::Add || operation.Code == bil::Opcode::Sub) && operand == 0 && operation.DataType == bil::Type::I32 && code.Operations[operation.Operands[1]].Code == bil::Opcode::Const;
                        if (!addressed && !offset)
                        {
                            Unfolded[read] = true;
                        }
                    }
                    if (operation.Code == bil::Opcode::Add || operation.Code == bil::Opcode::Sub)
                    {
                        SumBefore[at] = LastSum[operation.Operands[0]];
                        LastSum[operation.Operands[0]] = at;
                    }
                    else if (operation.Code == bil::Opcode::FlagsOf)
                    {
                        const bil::FlagsKind kind = bil::kindOf(operation.Auxiliary);
                        const bool stepped = kind == bil::FlagsKind::Increment || kind == bil::FlagsKind::Decrement;
                        const bool summed = kind == bil::FlagsKind::Add || kind == bil::FlagsKind::Sub;
                        for (std::uint32_t sum = stepped || summed ? LastSum[operation.Operands[0]] : None; sum != None; sum = SumBefore[sum])
                        {
                            const bil::Operation& computed = code.Operations[sum];
                            if (bil::widthOf(operation.Auxiliary) == computed.DataType && (stepped || operation.Operands[1] == computed.Operands[1]))
                            {
                                FlagsTaken[sum] = true;
                            }
                        }
                    }
                }
            }
        };

        // The operations an address folds, as foldAddress finds them.
        struct Interior
        {
            std::array<std::uint32_t, 8> Values{};
            std::size_t Count = 0;

            void commit(std::vector<bool>& folded) const
            {
                for (std::size_t i = 0; i < Count; i++)
                {
                    folded[Values[i]] = true;
                }
            }
        };

        // The address the value is, as an access folds it: the constants added to it, an
        // addition of two values under them, and a left shift of 1 to 3 bits of one of
        // those, or under the constants where nothing is added, each of 32 bits, its
        // operations marked folded where they are used only there. An addition of a
        // constant that others use too is folded through, and stays: what is under it is
        // then marked folded by none, as it reads that. With scales, a left shift folds.
        // None where nothing folds, or where the address is a constant, which needs a
        // register.
        // Found here with the operations it would mark folded, none marked: foldAddress
        // marks them.
        Demand::Address findAddress(const bil::Block& code, std::span<const Form* const> chosen, const Readers& readers, std::uint32_t value, bool adds, bool absolute, const std::vector<bool>& folded, Interior& found, bool scales = true)
        {
            const std::vector<std::uint32_t>& uses = readers.Count;
            // But for a sum or a difference whose flags are taken too, which its own
            // instruction leaves with it.
            const auto computes = [&](std::uint32_t at)
            {
                const bil::Operation& operation = code.Operations[at];
                const bool folds = operation.Code == bil::Opcode::Add || operation.Code == bil::Opcode::Sub || operation.Code == bil::Opcode::ShiftLeft;
                return folds && operation.DataType == bil::Type::I32 && chosen[at] != &GenericForm && !readers.FlagsTaken[at];
            };
            // Whether every user of the value at is one that folds it: an access, by its
            // address, or an addition or a subtraction of a constant of 32 bits. Folded
            // through, such a value has no user left.
            const auto foldsOnly = [&](std::uint32_t at)
            {
                return !readers.Unfolded[at];
            };
            // Whether what is folded through so far is used only by what folds it.
            bool alone = true;
            const auto foldable = [&](std::uint32_t at)
            {
                return alone && computes(at) && uses[at] == 1;
            };
            const auto constantOf = [&](std::uint32_t at) -> std::optional<std::uint32_t>
            {
                const bil::Operation& operation = code.Operations[at];
                return operation.Code == bil::Opcode::Const ? std::optional(static_cast<std::uint32_t>(operation.Immediate)) : std::nullopt;
            };
            std::uint32_t displacement = 0;
            std::uint8_t scale = 0;
            std::array<std::uint32_t, 8>& interior = found.Values;
            std::size_t& interiors = found.Count;
            interiors = 0;
            std::size_t links = 0;
            std::uint32_t at = value;
            // Through an addition others use only where those fold it too, so that it goes:
            // else the address is its value, which stays.
            // Not through one others use where its constant takes the displacement past a
            // byte's: each access would hold the four bytes of one, which the addition,
            // computed once, holds for them all.
            const auto fitsByte = [](std::uint32_t value)
            {
                const auto signedValue = static_cast<std::int32_t>(value);
                return signedValue >= INT8_MIN && signedValue <= INT8_MAX;
            };
            while (interiors < interior.size() && links < interior.size() * 2 && computes(at) && (uses[at] == 1 || foldsOnly(at)))
            {
                const bil::Operation& operation = code.Operations[at];
                const std::optional<std::uint32_t> right = constantOf(operation.Operands[1]);
                const std::optional<std::uint32_t> left = constantOf(operation.Operands[0]);
                std::uint32_t next = displacement;
                std::uint32_t under = at;
                if (operation.Code == bil::Opcode::Add && right)
                {
                    next += *right;
                    under = operation.Operands[0];
                }
                else if (operation.Code == bil::Opcode::Add && left)
                {
                    next += *left;
                    under = operation.Operands[1];
                }
                else if (operation.Code == bil::Opcode::Sub && right)
                {
                    next -= *right;
                    under = operation.Operands[0];
                }
                else
                {
                    break;
                }
                if (uses[at] != 1 && fitsByte(displacement) && !fitsByte(next))
                {
                    break;
                }
                displacement = next;
                at = under;
                const auto through = static_cast<std::uint32_t>(&operation - code.Operations.data());
                alone = alone && uses[through] == 1;
                if (alone)
                {
                    interior[interiors++] = through;
                }
                links++;
            }
            // The bits a left shift of 1 to 3 bits at the operation shifts by, folded.
            const auto shiftOf = [&](std::uint32_t shifted) -> std::uint8_t
            {
                if (!scales || interiors >= interior.size() || !foldable(shifted))
                {
                    return 0;
                }
                const bil::Operation& operation = code.Operations[shifted];
                const std::optional<std::uint32_t> shift = constantOf(operation.Operands[1]);
                if (operation.Code != bil::Opcode::ShiftLeft || !shift || *shift < 1 || *shift > 3)
                {
                    return 0;
                }
                interior[interiors++] = shifted;
                return static_cast<std::uint8_t>(*shift);
            };
            std::uint32_t added = Demand::NoFold;
            const bil::Operation& sum = code.Operations[at];
            if (adds && interiors < interior.size() && foldable(at) && sum.Code == bil::Opcode::Add && !constantOf(sum.Operands[0]) && !constantOf(sum.Operands[1]))
            {
                interior[interiors++] = at;
                std::uint32_t left = sum.Operands[0];
                std::uint32_t right = sum.Operands[1];
                if ((scale = shiftOf(right)) != 0)
                {
                    right = code.Operations[right].Operands[0];
                }
                else if ((scale = shiftOf(left)) != 0)
                {
                    std::swap(left, right);
                    right = code.Operations[right].Operands[0];
                }
                at = right;
                added = left;
            }
            else if ((scale = shiftOf(at)) != 0)
            {
                at = code.Operations[at].Operands[0];
            }
            // A constant below 2 GB, where nothing is added to it, scaled or not, is an
            // address alone.
            if (const std::optional<std::uint32_t> constant = constantOf(at); constant && absolute && added == Demand::NoFold && scale == 0)
            {
                const std::uint32_t address = *constant + displacement;
                if (address >= 0x80000000u)
                {
                    return {};
                }
                return { .Displacement = static_cast<std::int32_t>(address), .Absolute = true };
            }
            // Folded through an addition others use, it reads what is under it, which
            // another access may fold where that addition is its only user: not then. Nor
            // where what it reads is folded already, under a sum folded through, which
            // has no register then.
            const bool gone = folded[at] || (added != Demand::NoFold && folded[added]);
            if ((interiors == 0 && links == 0) || constantOf(at) || gone || (!alone && computes(at) && uses[at] == 1))
            {
                return {};
            }
            return { .Register = at, .Displacement = static_cast<std::int32_t>(displacement), .Scale = scale, .Added = added };
        }

        // Whether an address folds anything.
        bool foldsAny(const Demand::Address& address)
        {
            return address.Register != Demand::NoFold || address.Absolute;
        }

        // The address findAddress finds, its operations marked folded where it folds any.
        Demand::Address foldAddress(const bil::Block& code, std::span<const Form* const> chosen, const Readers& readers, std::uint32_t value, bool adds, bool absolute, std::vector<bool>& folded, bool scales = true)
        {
            Interior found;
            const Demand::Address address = findAddress(code, chosen, readers, value, adds, absolute, folded, found, scales);
            if (foldsAny(address))
            {
                found.commit(folded);
            }
            return address;
        }
    }

    namespace
    {
        // Demand::Address::Sum of the i32 addition at, whose flags nothing takes: a base,
        // an index shifted left by 0 to 3 bits and a displacement, where more than one
        // instruction's worth folds. Under a constant added, the address its other
        // operand is, folded as an access's with a base; of two values, one a left shift
        // of 1 to 3 bits used only there, the other plus a constant used only there.
        // None otherwise, folded is left as it was.
        Demand::Address foldSum(const bil::Block& code, std::span<const Form* const> chosen, const Readers& readers, std::uint32_t at, std::vector<bool>& folded)
        {
            const std::vector<std::uint32_t>& uses = readers.Count;
            const bil::Operation& sum = code.Operations[at];
            const auto constantOf = [&](std::uint32_t value) -> std::optional<std::uint32_t>
            {
                const bil::Operation& operation = code.Operations[value];
                return operation.Code == bil::Opcode::Const ? std::optional(static_cast<std::uint32_t>(operation.Immediate)) : std::nullopt;
            };
            const auto foldable = [&](std::uint32_t value, bil::Opcode opcode)
            {
                const bil::Operation& operation = code.Operations[value];
                return operation.Code == opcode && operation.DataType == bil::Type::I32 && uses[value] == 1 && chosen[value] != &GenericForm && !readers.FlagsTaken[value];
            };
            if (sum.Code != bil::Opcode::Add || sum.DataType != bil::Type::I32 || readers.FlagsTaken[at])
            {
                return {};
            }
            if (const std::optional<std::uint32_t> added = constantOf(sum.Operands[1]))
            {
                Interior found;
                Demand::Address address = findAddress(code, chosen, readers, sum.Operands[0], true, false, folded, found);
                if (address.Register == Demand::NoFold || address.Added == Demand::NoFold)
                {
                    return {};
                }
                found.commit(folded);
                address.Displacement = static_cast<std::int32_t>(static_cast<std::uint32_t>(address.Displacement) + *added);
                address.Sum = true;
                return address;
            }
            for (std::uint32_t side = 0; side < 2; side++)
            {
                const std::uint32_t shifted = sum.Operands[1 - side];
                const bil::Operation& shift = code.Operations[shifted];
                const std::optional<std::uint32_t> by = foldable(shifted, bil::Opcode::ShiftLeft) ? constantOf(shift.Operands[1]) : std::nullopt;
                if (!by || *by < 1 || *by > 3)
                {
                    continue;
                }
                Demand::Address address{ .Register = shift.Operands[0], .Scale = static_cast<std::uint8_t>(*by), .Added = sum.Operands[side], .Sum = true };
                folded[shifted] = true;
                const bil::Operation& base = code.Operations[address.Added];
                if (foldable(address.Added, bil::Opcode::Add) && constantOf(base.Operands[1]) && !constantOf(base.Operands[0]))
                {
                    folded[address.Added] = true;
                    address.Displacement = static_cast<std::int32_t>(*constantOf(base.Operands[1]));
                    address.Added = base.Operands[0];
                }
                return address;
            }
            return {};
        }

        // The value a store's address is at constants from, and the sum of those, in 32
        // bits: through additions and subtractions of constants; a constant itself is
        // NoFold's.
        std::pair<std::uint32_t, std::uint32_t> offsetOf(const bil::Block& code, std::uint32_t value)
        {
            const auto constantOf = [&](std::uint32_t at) -> std::optional<std::uint32_t>
            {
                const bil::Operation& operation = code.Operations[at];
                return operation.Code == bil::Opcode::Const ? std::optional(static_cast<std::uint32_t>(operation.Immediate)) : std::nullopt;
            };
            std::uint32_t offset = 0;
            std::uint32_t at = value;
            for (;;)
            {
                const bil::Operation& operation = code.Operations[at];
                if (operation.DataType != bil::Type::I32 || (operation.Code != bil::Opcode::Add && operation.Code != bil::Opcode::Sub))
                {
                    break;
                }
                const std::optional<std::uint32_t> right = constantOf(operation.Operands[1]);
                const std::optional<std::uint32_t> left = constantOf(operation.Operands[0]);
                if (right)
                {
                    offset = operation.Code == bil::Opcode::Add ? offset + *right : offset - *right;
                    at = operation.Operands[0];
                }
                else if (left && operation.Code == bil::Opcode::Add)
                {
                    offset += *left;
                    at = operation.Operands[1];
                }
                else
                {
                    break;
                }
            }
            if (const std::optional<std::uint32_t> constant = constantOf(at))
            {
                return { Demand::NoFold, offset + *constant };
            }
            return { at, offset };
        }

        // Demand::Marks: the stores that share their marks, gathered by the value they
        // are at constants from, which is no addition, subtraction or shift that an
        // address might fold, so that it has a register where the last of them marks.
        void shareMarks(const CoverSource& source, std::span<const Form* const> chosen, Demand& demanded)
        {
            constexpr std::int64_t PageSize = std::int64_t{ 1 } << GuestWrites::PageShift;
            const std::vector<bil::Operation>& operations = source.Code.Operations;

            struct Gathered
            {
                std::uint32_t Base = Demand::NoFold;
                std::int64_t First = 0;
                std::int64_t End = 0;
                std::uint32_t Last = 0;
            };

            std::vector<Gathered> open;
            const auto close = [&](const Gathered& gathered)
            {
                demanded.Marks[gathered.Last] = { .Mark = Demand::Marked::Kind::Span, .Base = gathered.Base, .First = static_cast<std::int32_t>(gathered.First), .Size = static_cast<std::int32_t>(gathered.End - gathered.First) };
            };
            const auto closeAll = [&]
            {
                for (const Gathered& gathered : open)
                {
                    close(gathered);
                }
                open.clear();
            };
            std::size_t marker = 0;
            for (std::uint32_t index = 0; index < operations.size(); index++)
            {
                const bil::Operation& operation = operations[index];
                // A hook or a watch before the operation's instruction may see the marks.
                bool seen = false;
                for (; marker < source.Markers.size() && source.Markers[marker].At <= operation.Source; marker++)
                {
                    seen = seen || source.Markers[marker].Hooked || source.Markers[marker].Watched;
                }
                const bil::Effects effects = bil::effects(operation.Code);
                const bool accesses = operation.Code == bil::Opcode::Load || operation.Code == bil::Opcode::Store;
                if (seen || chosen[index] == &GenericForm || bil::has(effects, bil::Effect::Leaves) || (bil::has(effects, bil::Effect::AccessesMemory) && !accesses))
                {
                    closeAll();
                }
                if (operation.Code != bil::Opcode::Store || !chosen[index]->SharesMarks || !leavesMarks(operation, true))
                {
                    continue;
                }
                const auto [base, offset] = offsetOf(source.Code, operation.Operands[0]);
                if (base != Demand::NoFold)
                {
                    const bil::Opcode code = operations[base].Code;
                    if (code == bil::Opcode::Add || code == bil::Opcode::Sub || code == bil::Opcode::ShiftLeft)
                    {
                        continue;
                    }
                }
                // Within a page of base's value, the stores' offsets are signed; at a
                // constant address, they are the address.
                const std::int64_t first = base == Demand::NoFold ? std::int64_t{ offset } : std::int64_t{ static_cast<std::int32_t>(offset) };
                const std::int64_t end = first + bil::bitWidth(operation.DataType) / 8;
                demanded.Marks[index].Mark = Demand::Marked::Kind::Later;
                const auto same = std::ranges::find(open, base, &Gathered::Base);
                if (same != open.end() && std::max(same->End, end) - std::min(same->First, first) <= PageSize)
                {
                    same->First = std::min(same->First, first);
                    same->End = std::max(same->End, end);
                    same->Last = index;
                    continue;
                }
                if (same != open.end())
                {
                    close(*same);
                    open.erase(same);
                }
                open.push_back({ .Base = base, .First = first, .End = end, .Last = index });
            }
            closeAll();
        }

        // Demand::Marks as the markers plan them: each store of an instruction planned
        // Later is, and the last of one planned Span marks the span from the value its
        // address is at a constant from; the others of it are Later. A span that its store
        // cannot mark, or one of no store, leaves the plan Unplanned.
        void planMarks(const CoverSource& source, std::span<const Form* const> chosen, Demand& demanded)
        {
            const std::vector<bil::Operation>& operations = source.Code.Operations;
            std::vector<std::uint32_t> lastStore(source.Markers.size(), Demand::NoFold);
            std::size_t marker = 0;
            for (std::uint32_t index = 0; index < operations.size(); index++)
            {
                const bil::Operation& operation = operations[index];
                while (marker + 1 < source.Markers.size() && source.Markers[marker + 1].At <= operation.Source)
                {
                    marker++;
                }
                if (marker >= source.Markers.size() || source.Markers[marker].At != operation.Source || operation.Code != bil::Opcode::Store || !leavesMarks(operation, true))
                {
                    continue;
                }
                const Marker::Marking planned = source.Markers[marker].Marks;
                if (planned == Marker::Marking::Later || planned == Marker::Marking::Span)
                {
                    demanded.Marks[index].Mark = Demand::Marked::Kind::Later;
                    lastStore[marker] = index;
                }
            }
            for (std::size_t at = 0; at < source.Markers.size(); at++)
            {
                const Marker& planned = source.Markers[at];
                if (planned.Marks != Marker::Marking::Span)
                {
                    continue;
                }
                const std::uint32_t index = lastStore[at];
                if (index == Demand::NoFold || !chosen[index]->SharesMarks)
                {
                    demanded.Unplanned = true;
                    return;
                }
                const auto [base, offset] = offsetOf(source.Code, operations[index].Operands[0]);
                demanded.Marks[index] = { .Mark = Demand::Marked::Kind::Span, .Base = base, .First = static_cast<std::int32_t>(offset + static_cast<std::uint32_t>(planned.SpanFirst)), .Size = planned.SpanSize };
            }
        }

        // Whether a store's update reads its operation's other operand as an immediate:
        // where the operation's own form would.
        bool updatedImmediate(const CoverSource& source, std::span<const Form* const> chosen, bool immediates, const Demand::Update& update)
        {
            const Form& form = *chosen[update.Operation];
            return immediates && form.ImmediatesRead != nullptr && (form.ImmediatesRead(source, update.Operation) & (1u << update.Other)) != 0;
        }

        // The value a store's update reads as its operation's other operand: the one whose
        // low bits that operand extracts, where the operation's form reads it so.
        std::uint32_t updatedValue(const CoverSource& source, const Demand& demanded, const Demand::Update& update)
        {
            const std::uint32_t narrowed = demanded.Narrowed[update.Operation][update.Other];
            return narrowed != Demand::NoFold ? narrowed : source.Code.Operations[update.Operation].Operands[update.Other];
        }

        // The flags before that an update's instruction keeps CF of, an inc's or a dec's
        // whose flags are read: its flagsof's operand 1. NoFold of the others.
        std::uint32_t updatedBefore(const CoverSource& source, const Demand::Update& update)
        {
            if (update.Flags == Demand::NoFold)
            {
                return Demand::NoFold;
            }
            const bil::Operation& flags = source.Code.Operations[update.Flags];
            const bil::FlagsKind kind = bil::kindOf(flags.Auxiliary);
            return kind == bil::FlagsKind::Increment || kind == bil::FlagsKind::Decrement ? flags.Operands[1] : Demand::NoFold;
        }

        // Of each copy or fill whose form advances its addresses, the additions after it
        // of an address of its and its count's 32 bits in bytes, Demand::Advanced: each
        // folded, given its value by the form.
        void foldAdvanced(const CoverSource& source, std::span<const Form* const> chosen, Demand& demanded)
        {
            const std::span<const bil::Operation> operations = source.Code.Operations;
            for (std::size_t index = 0; index < operations.size(); index++)
            {
                const bil::Operation& operation = operations[index];
                if (!chosen[index]->Advances || demanded.Folded[index])
                {
                    continue;
                }
                const std::uint32_t count = operation.Operands[2];
                const auto shift = static_cast<std::uint64_t>(std::countr_zero(bil::bitWidth(operation.DataType) / 8));
                // The count truncated to 32 bits, shifted left by the log of an element's
                // bytes, where it is not 0.
                const auto moved = [&](std::uint32_t value)
                {
                    const bil::Operation& by = operations[value];
                    std::uint32_t truncated = value;
                    if (shift != 0 || by.Code == bil::Opcode::ShiftLeft)
                    {
                        const bool shifted = by.Code == bil::Opcode::ShiftLeft && operations[by.Operands[1]].Code == bil::Opcode::Const && operations[by.Operands[1]].Immediate == shift;
                        if (!shifted)
                        {
                            return false;
                        }
                        truncated = by.Operands[0];
                    }
                    const bil::Operation& narrowed = operations[truncated];
                    return narrowed.Code == bil::Opcode::Truncate && narrowed.DataType == bil::Type::I32 && narrowed.Operands[0] == count;
                };
                const std::size_t addresses = operation.Code == bil::Opcode::CopyMemory ? 2 : 1;
                for (std::size_t after = index + 1; after < operations.size(); after++)
                {
                    const bil::Operation& sum = operations[after];
                    if (sum.Code != bil::Opcode::Add || sum.DataType != bil::Type::I32 || demanded.Folded[after])
                    {
                        continue;
                    }
                    for (std::size_t address = 0; address < addresses; address++)
                    {
                        const std::uint32_t base = operation.Operands[address];
                        const bool advances = (sum.Operands[0] == base && moved(sum.Operands[1])) || (sum.Operands[1] == base && moved(sum.Operands[0]));
                        if (advances && demanded.Advanced[index][address] == Demand::NoFold)
                        {
                            demanded.Advanced[index][address] = static_cast<std::uint32_t>(after);
                            demanded.Folded[after] = true;
                            break;
                        }
                    }
                }
            }
        }

        // Of each division whose form divides, Form::Divides, the remainder of the same
        // operands, the check of its quotient and the truncations of the two,
        // Demand::Divided: each folded, the remainder and the truncations given their
        // values by the form, the check the host division's own fault.
        void foldDivided(const CoverSource& source, std::span<const Form* const> chosen, Demand& demanded)
        {
            const std::span<const bil::Operation> operations = source.Code.Operations;
            for (std::uint32_t index = 0; index < operations.size(); index++)
            {
                if (!chosen[index]->Divides || demanded.Folded[index])
                {
                    continue;
                }
                const NarrowDivision division = narrowDivisionOf(source.Code, index);
                if (!division.Found || division.Quotient != index)
                {
                    continue;
                }
                demanded.Divided[index] = { .Remainder = division.Remainder, .Check = division.Check, .QuotientLow = division.QuotientLow, .RemainderLow = division.RemainderLow };
                for (const std::uint32_t folded : { division.Remainder, division.Check, division.QuotientLow, division.RemainderLow })
                {
                    if (folded != NoNarrow)
                    {
                        demanded.Folded[folded] = true;
                    }
                }
            }
        }

        // Of Demand::Imaged: each tree that a form gathers from the image of its flags, its
        // inner operations folded, from the last, as a tree inside another is the
        // other's; then each store of an i1 slot of a bit of flags that are imaged, or
        // that two or more such stores have, reads the image, where its form takes it,
        // Form::TakesImage.
        void foldImaged(const CoverSource& source, std::span<const Form* const> chosen, Demand& demanded)
        {
            const std::span<const bil::Operation> operations = source.Code.Operations;
            for (std::uint32_t index = static_cast<std::uint32_t>(operations.size()); index-- > 0;)
            {
                if (!chosen[index]->Gathers || demanded.Folded[index])
                {
                    continue;
                }
                const GatheredBits gathered = gatheredBitsOf(source.Code, index);
                if (!gathered.Found || (gathered.Mask & ~source.Target.ImageBits) != 0)
                {
                    continue;
                }
                demanded.Imaged[gathered.Flags] = true;
                for (std::uint32_t inner = 0; inner < gathered.InnerCount; inner++)
                {
                    demanded.Folded[gathered.Inner[inner]] = true;
                }
            }
            // The flags whose bit a store of an i1 slot has, and how many such stores.
            const auto storedBit = [&](std::uint32_t index) -> std::uint32_t
            {
                const bil::Operation& operation = operations[index];
                if (operation.Code != bil::Opcode::SetState || !chosen[index]->TakesImage || demanded.Folded[index] || source.Code.Layout->slot(static_cast<std::uint32_t>(operation.Immediate)).DataType != bil::Type::I1)
                {
                    return Demand::NoFold;
                }
                const bil::Operation& bit = operations[operation.Operands[0]];
                const bool held = bit.Immediate < 64 && (source.Target.ImageBits & (std::uint64_t{ 1 } << bit.Immediate)) != 0;
                return bit.Code == bil::Opcode::FlagBit && held ? bit.Operands[0] : Demand::NoFold;
            };
            thread_local std::vector<std::uint8_t> s_Stored;
            std::vector<std::uint8_t>& stored = s_Stored;
            stored.assign(operations.size(), 0);
            for (std::uint32_t index = 0; index < operations.size(); index++)
            {
                if (const std::uint32_t flags = storedBit(index); flags != Demand::NoFold && stored[flags] < 2)
                {
                    stored[flags]++;
                }
            }
            for (std::uint32_t index = 0; index < operations.size(); index++)
            {
                const std::uint32_t flags = storedBit(index);
                if (flags == Demand::NoFold || (!demanded.Imaged[flags] && stored[flags] < 2))
                {
                    continue;
                }
                demanded.Imaged[flags] = true;
                demanded.ImageRead[index] = flags;
            }
        }

        // Folds the operations whose values nothing reads, from the last: those that
        // only compute, reading guest state at most, where no form reads them, an
        // access's folded address reading what it folds to, an operand its form takes
        // as an immediate read by none, or one it does not read, such as a rounding
        // control the host's own holds.
        void foldUnread(const CoverSource& source, std::span<const Form* const> chosen, bool immediates, Demand& demanded)
        {
            const std::size_t count = source.Code.Operations.size();
            std::vector<bool> read(count, false);
            for (std::size_t index = count; index-- > 0;)
            {
                const bil::Operation& operation = source.Code.Operations[index];
                const Form& form = *chosen[index];
                const bil::Effects effects = static_cast<bil::Effects>(bil::effects(operation.Code) & ~static_cast<bil::Effects>(bil::Effect::ReadsState));
                if (demanded.Folded[index])
                {
                    continue;
                }
                if (!read[index] && effects == 0 && bil::info(operation.Code).HasResult)
                {
                    demanded.Folded[index] = true;
                    continue;
                }
                const Demand::Address& address = demanded.Addresses[index];
                // The marks of the stores before it, made after it, read what they are at
                // constants from.
                const Demand::Marked& marked = demanded.Marks[index];
                if (marked.Mark == Demand::Marked::Kind::Span && marked.Base != Demand::NoFold)
                {
                    read[marked.Base] = true;
                }
                if (address.Sum)
                {
                    read[address.Register] = true;
                    read[address.Added] = true;
                    continue;
                }
                // A store of a bit of an image reads the image, which is the flags'.
                if (const std::uint32_t flags = demanded.ImageRead[index]; flags != Demand::NoFold)
                {
                    read[flags] = true;
                    continue;
                }
                // What the form reads in place of its operands, which it then does not read.
                ReadInstead instead{};
                const std::uint32_t replaced = form.ReadsInstead != nullptr ? form.ReadsInstead(source, static_cast<std::uint32_t>(index), instead) : 0;
                for (std::uint32_t value = 0; value < replaced; value++)
                {
                    read[instead[value]] = true;
                }
                const std::uint32_t operands = replaced != 0 ? 0 : bil::operandCount(operation);
                const std::uint8_t immediate = immediates && form.ImmediatesRead != nullptr ? form.ImmediatesRead(source, static_cast<std::uint32_t>(index)) : std::uint8_t{ 0 };
                for (std::uint32_t operand = 0; operand < operands; operand++)
                {
                    if ((immediate & (1u << operand)) != 0 || (form.Unread & (1u << operand)) != 0)
                    {
                        continue;
                    }
                    if (operand < 2 && demanded.Narrowed[index][operand] != Demand::NoFold)
                    {
                        read[demanded.Narrowed[index][operand]] = true;
                        continue;
                    }
                    if (operand == 0 && (address.Absolute || address.Register != Demand::NoFold))
                    {
                        if (address.Register != Demand::NoFold)
                        {
                            read[address.Register] = true;
                        }
                        if (address.Added != Demand::NoFold)
                        {
                            read[address.Added] = true;
                        }
                        continue;
                    }
                    read[operation.Operands[operand]] = true;
                }
                // An update it takes reads its operation's other operand here.
                if (const Demand::Update& update = demanded.Updates[index]; update.Operation != Demand::NoFold)
                {
                    if (!updatedImmediate(source, chosen, immediates, update))
                    {
                        read[updatedValue(source, demanded, update)] = true;
                    }
                    if (const std::uint32_t before = updatedBefore(source, update); before != Demand::NoFold)
                    {
                        read[before] = true;
                    }
                }
                // A load it takes reads its address here.
                const std::uint32_t load = demanded.Loads[index];
                if (load != Demand::NoFold)
                {
                    const Demand::Address& loaded = demanded.Addresses[load];
                    if (loaded.Register != Demand::NoFold)
                    {
                        read[loaded.Register] = true;
                    }
                    if (loaded.Added != Demand::NoFold)
                    {
                        read[loaded.Added] = true;
                    }
                    if (!loaded.Absolute && loaded.Register == Demand::NoFold)
                    {
                        read[source.Code.Operations[load].Operands[0]] = true;
                    }
                }
            }
        }

        // Whether no operation between the two has an effect but a read of guest state,
        // such as the environment's, which orders nothing against a load.
        bool aloneBetween(const std::vector<bil::Operation>& operations, std::uint32_t first, std::uint32_t last)
        {
            return std::ranges::none_of(operations.begin() + first + 1, operations.begin() + last, [](const bil::Operation& between)
            {
                const bil::Effects effects = bil::effects(between.Code);
                return effects != 0 && effects != bil::effectsOf({ bil::Effect::ReadsState });
            });
        }

        // Whether the insert at index puts all the load's bits at bit 0 of an i32 or an
        // i64, and every other reader of the load, after it, reads it as operand 0 or 1 of
        // a form that reads only its type's bits there, Form::FoldsLowBits: each may read
        // the insert's low bits in its place, Demand::Narrowed, which commit makes so.
        bool mergesLoad(const CoverSource& source, std::span<const Form* const> chosen, std::uint32_t index, std::uint32_t load, bool commit, Demand& demanded)
        {
            const std::vector<bil::Operation>& operations = source.Code.Operations;
            const bil::Operation& inserted = operations[index];
            const bool wide = inserted.DataType == bil::Type::I32 || inserted.DataType == bil::Type::I64;
            if (inserted.Code != bil::Opcode::Insert || !wide || inserted.Immediate != 0 || inserted.Operands[1] != load || inserted.Operands[0] == load || inserted.Auxiliary != bil::bitWidth(operations[load].DataType))
            {
                return false;
            }
            // Not where the address is of the value inserted into, as MOV BL, [EBX+0x11]'s:
            // the insert's register cannot be that value's while the access reads it, and
            // is copied to and from.
            std::uint32_t address = operations[load].Operands[0];
            for (std::uint32_t links = 0; links < 8; links++)
            {
                const bil::Operation& computed = operations[address];
                const bool sum = computed.Code == bil::Opcode::Add || computed.Code == bil::Opcode::Sub || computed.Code == bil::Opcode::ShiftLeft;
                if (address == inserted.Operands[0] || (sum && computed.Operands[1] == inserted.Operands[0]))
                {
                    return false;
                }
                if (!sum)
                {
                    break;
                }
                address = computed.Operands[0];
            }
            for (std::uint32_t reader = load + 1; reader < operations.size(); reader++)
            {
                const bil::Operation& operation = operations[reader];
                const std::uint32_t operands = bil::operandCount(operation);
                for (std::uint32_t operand = 0; reader != index && operand < operands; operand++)
                {
                    if (operation.Operands[operand] != load)
                    {
                        continue;
                    }
                    const bool narrows = reader > index && operand < 2 && (chosen[reader]->FoldsLowBits & (1u << operand)) != 0 && !demanded.Folded[reader] && demanded.Narrowed[reader][operand] == Demand::NoFold;
                    // Nor where what it computes of the load is inserted in turn, as AND AL,
                    // 0x03 after MOV AL, [ESI+0x12] is: computed in place in the insert's
                    // register from the load's, it would be copied out of the merged one.
                    const auto inserted = [&]
                    {
                        return std::any_of(operations.begin() + reader + 1, operations.end(), [&](const bil::Operation& later)
                        {
                            return later.Code == bil::Opcode::Insert && later.Operands[1] == reader;
                        });
                    };
                    if (!narrows || inserted())
                    {
                        return false;
                    }
                    if (commit)
                    {
                        demanded.Narrowed[reader][operand] = index;
                    }
                }
            }
            return true;
        }

        // Demand::Loads: each load a form takes as its memory operand. With merged, one
        // others read too, where mergesLoad has them read the insert that takes it.
        void foldLoads(const CoverSource& source, std::span<const Form* const> chosen, std::span<const std::uint32_t> uses, bool merged, Demand& demanded)
        {
            const std::vector<bil::Operation>& operations = source.Code.Operations;
            // Of each operation, the reads of it by forms that read other values in its
            // place, Form::ReadsInstead: where those are all its reads, it has no
            // instruction, and takes no load.
            std::vector<std::uint32_t> passed(operations.size(), 0);
            for (std::uint32_t index = 0; index < operations.size(); index++)
            {
                ReadInstead instead{};
                const std::uint32_t replaced = chosen[index]->ReadsInstead != nullptr ? chosen[index]->ReadsInstead(source, index, instead) : 0;
                for (std::uint32_t operand = 0; replaced != 0 && operand < bil::operandCount(operations[index]); operand++)
                {
                    const std::uint32_t value = operations[index].Operands[operand];
                    if (std::find(instead.begin(), instead.begin() + replaced, value) == instead.begin() + replaced)
                    {
                        passed[value]++;
                    }
                }
            }
            for (std::uint32_t index = 0; index < operations.size(); index++)
            {
                const bil::Operation& operation = operations[index];
                // None into an update's operation, which has no instruction of its own, nor
                // into one read only in place of others.
                const bool unread = passed[index] != 0 && passed[index] == uses[index];
                const std::uint8_t folds = demanded.Folded[index] || unread ? std::uint8_t{ 0 } : chosen[index]->FoldsLoad;
                for (std::uint32_t operand = 0; folds != 0 && operand < bil::operandCount(operation); operand++)
                {
                    const std::uint32_t load = operation.Operands[operand];
                    const bil::Operation& loaded = operations[load];
                    if ((folds & (1u << operand)) == 0 || loaded.Code != bil::Opcode::Load || !chosen[load]->FoldsAddress || loaded.Source != operation.Source || demanded.Folded[load])
                    {
                        continue;
                    }
                    const bool shared = uses[load] != 1;
                    if ((shared && !(merged && mergesLoad(source, chosen, index, load, false, demanded))) || !aloneBetween(operations, load, index))
                    {
                        continue;
                    }
                    if (shared)
                    {
                        mergesLoad(source, chosen, index, load, true, demanded);
                    }
                    demanded.Loads[index] = load;
                    demanded.Folded[load] = true;
                    break;
                }
            }
        }

        // Demand::Narrowed: each operand Form::FoldsLowBits names that is an extraction
        // of an i32's or an i64's low bits, as many as its type has.
        void foldLowBits(const CoverSource& source, std::span<const Form* const> chosen, Demand& demanded)
        {
            const std::vector<bil::Operation>& operations = source.Code.Operations;
            for (std::uint32_t index = 0; index < operations.size(); index++)
            {
                const std::uint8_t folds = chosen[index]->FoldsLowBits;
                const bil::Operation& operation = operations[index];
                for (std::uint32_t operand = 0; folds != 0 && operand < 2 && operand < bil::operandCount(operation); operand++)
                {
                    const bil::Operation& extracted = operations[operation.Operands[operand]];
                    if ((folds & (1u << operand)) == 0 || extracted.Code != bil::Opcode::Extract || extracted.Immediate != 0 || extracted.Auxiliary != bil::bitWidth(extracted.DataType))
                    {
                        continue;
                    }
                    // Of 8, 16 or 32 bits, which an instruction has a width of.
                    const bil::Type from = operations[extracted.Operands[0]].DataType;
                    const bool sized = extracted.DataType == bil::Type::I8 || extracted.DataType == bil::Type::I16 || (extracted.DataType == bil::Type::I32 && from == bil::Type::I64);
                    if (sized && (from == bil::Type::I32 || from == bil::Type::I64))
                    {
                        demanded.Narrowed[index][operand] = extracted.Operands[0];
                    }
                }
            }
        }

        // Whether the operation is one an instruction on memory computes: an addition, a
        // subtraction of its operand 1 from the load, or a logical operation.
        bool updatesMemory(bil::Opcode code)
        {
            return code == bil::Opcode::Add || code == bil::Opcode::Sub || code == bil::Opcode::And || code == bil::Opcode::Or || code == bil::Opcode::Xor;
        }

        // The flagsof of the guest's flags an update's instruction leaves, after its
        // operation and before its store, of the same guest instruction and width: of the
        // operation's kind over its operands, of a logical operation's value, or an
        // increment's or a decrement's of the load, the operation's by one. NoFold where
        // there is none.
        std::uint32_t updateFlags(const bil::Block& code, std::uint32_t computed, std::uint32_t load, std::uint32_t store)
        {
            const bil::Operation& operation = code.Operations[computed];
            const bil::Operation& other = code.Operations[operation.Operands[1]];
            const bool logic = operation.Code == bil::Opcode::And || operation.Code == bil::Opcode::Or || operation.Code == bil::Opcode::Xor;
            const bool byOne = operation.Operands[0] == load && other.Code == bil::Opcode::Const && other.Immediate == 1;
            for (std::uint32_t later = computed + 1; later < store; later++)
            {
                const bil::Operation& flags = code.Operations[later];
                if (flags.Code != bil::Opcode::FlagsOf || flags.Source != operation.Source || bil::widthOf(flags.Auxiliary) != operation.DataType)
                {
                    continue;
                }
                const bil::FlagsKind kind = bil::kindOf(flags.Auxiliary);
                const bool operands = flags.Operands[0] == operation.Operands[0] && flags.Operands[1] == operation.Operands[1];
                const bool summed = (operation.Code == bil::Opcode::Add && kind == bil::FlagsKind::Add) || (operation.Code == bil::Opcode::Sub && kind == bil::FlagsKind::Sub);
                const bool stepped = (operation.Code == bil::Opcode::Add && kind == bil::FlagsKind::Increment) || (operation.Code == bil::Opcode::Sub && kind == bil::FlagsKind::Decrement);
                if ((summed && operands) || (logic && kind == bil::FlagsKind::Logic && flags.Operands[0] == computed) || (stepped && byOne && flags.Operands[0] == load))
                {
                    return later;
                }
            }
            return Demand::NoFold;
        }

        // Whether nothing between the two but reads and writes guest state: no access to
        // the guest's memory, nor what may leave.
        bool stateBetween(const std::vector<bil::Operation>& operations, std::uint32_t first, std::uint32_t last)
        {
            const bil::Effects allowed = bil::effectsOf({ bil::Effect::ReadsState, bil::Effect::WritesState });
            return std::ranges::none_of(operations.begin() + first + 1, operations.begin() + last, [&](const bil::Operation& between)
            {
                return (bil::effects(between.Code) & ~allowed) != 0;
            });
        }

        // Demand::Updates: each store whose form takes one, of an operation updatesMemory()
        // has, of 8, 16 or 32 bits, on a load of the store's address, all three of one
        // guest instruction and of one type, the load's form one that folds its address,
        // and the load and the operation read by nothing else: the instruction faults where
        // the load would, before it writes. With fused, where the flags the instruction
        // leaves are read, by a flagsof updateFlags finds, which reads the load or the
        // operation too: the instruction made where the flagsof is, nothing between the
        // load and it with an effect, and nothing between it and the store but what reads
        // or writes guest state. Else nothing between the load and the store with an
        // effect.
        void foldUpdates(const CoverSource& source, std::span<const Form* const> chosen, std::span<const std::uint32_t> uses, bool fused, Demand& demanded)
        {
            const std::vector<bil::Operation>& operations = source.Code.Operations;
            for (std::uint32_t index = 0; index < operations.size(); index++)
            {
                const bil::Operation& store = operations[index];
                if (!chosen[index]->FoldsUpdate || store.Code != bil::Opcode::Store || bil::orderingOf(store.Auxiliary) == bil::Ordering::Device)
                {
                    continue;
                }
                const bool sized = store.DataType == bil::Type::I8 || store.DataType == bil::Type::I16 || store.DataType == bil::Type::I32;
                const std::uint32_t computed = store.Operands[1];
                const bil::Operation& operation = operations[computed];
                if (!sized || !updatesMemory(operation.Code) || operation.DataType != store.DataType || operation.Source != store.Source || demanded.Folded[computed])
                {
                    continue;
                }
                const std::uint32_t sides = operation.Code == bil::Opcode::Sub ? 1 : 2;
                for (std::uint32_t side = 0; side < sides; side++)
                {
                    const std::uint32_t load = operation.Operands[side];
                    const bil::Operation& loaded = operations[load];
                    const bool same = loaded.Code == bil::Opcode::Load && loaded.Operands[0] == store.Operands[0] && loaded.DataType == store.DataType && loaded.Source == store.Source;
                    if (!same || bil::orderingOf(loaded.Auxiliary) == bil::Ordering::Device || !chosen[load]->FoldsAddress || demanded.Folded[load])
                    {
                        continue;
                    }
                    const std::uint32_t flags = fused ? updateFlags(source.Code, computed, load, index) : Demand::NoFold;
                    const bool flagged = flags != Demand::NoFold;
                    const bool ofValue = flagged && bil::kindOf(operations[flags].Auxiliary) == bil::FlagsKind::Logic;
                    if (uses[load] != (flagged && !ofValue ? 2u : 1u) || uses[computed] != (ofValue ? 2u : 1u))
                    {
                        continue;
                    }
                    const bool alone = flagged ? aloneBetween(operations, load, flags) && stateBetween(operations, flags, index) : aloneBetween(operations, load, index);
                    if (!alone)
                    {
                        continue;
                    }
                    demanded.Updates[index] = { .Operation = computed, .Other = static_cast<std::uint8_t>(1 - side), .Flags = flags };
                    demanded.Folded[load] = true;
                    demanded.Folded[computed] = true;
                    if (flagged)
                    {
                        demanded.Folded[flags] = true;
                        demanded.UpdateAt[flags] = index;
                    }
                    break;
                }
            }
        }
    }

    void Demand::start(std::size_t count, bool plain)
    {
        Conditional.assign(count, false);
        Registered.assign(count, plain);
        Folded.assign(count, false);
        Addresses.assign(count, Address{});
        Marks.assign(count, Marked{});
        Loads.assign(count, NoFold);
        Narrowed.assign(count, { NoFold, NoFold });
        Updates.assign(count, Update{});
        UpdateAt.assign(count, NoFold);
        Advanced.assign(count, { NoFold, NoFold });
        Divided.assign(count, Division{});
        Imaged.assign(count, false);
        ImageRead.assign(count, NoFold);
        Unplanned = false;
    }

    void demand(const CoverSource& source, std::span<const Form* const> chosen, Demand& demanded, bool plain, bool immediates, bool addresses, bool marks, bool indexed, bool absolute, bool updates, bool fused, bool merged, bool advanced, bool divided, bool imaged)
    {
        const std::size_t count = source.Code.Operations.size();
        demanded.start(count, plain);
        const bool planned = !source.Markers.empty() && source.Markers.front().Marks != Marker::Marking::Unplanned;
        if (marks && planned)
        {
            planMarks(source, chosen, demanded);
        }
        else if (marks)
        {
            shareMarks(source, chosen, demanded);
        }
        if (addresses)
        {
            thread_local Readers s_Readers;
            Readers& readers = s_Readers;
            readers.find(source.Code);
            std::vector<std::uint32_t>& uses = readers.Count;
            // A span's marks read its base too, which no access folds so.
            for (const Demand::Marked& marked : demanded.Marks)
            {
                if (marked.Mark == Demand::Marked::Kind::Span && marked.Base != Demand::NoFold)
                {
                    uses[marked.Base]++;
                }
            }
            // Before the loads others take: an update's load is its store's.
            if (updates)
            {
                foldUpdates(source, chosen, uses, fused, demanded);
            }
            foldLoads(source, chosen, uses, merged && !plain, demanded);
            for (std::size_t index = 0; index < count; index++)
            {
                const Form& form = *chosen[index];
                const bil::Operation& operation = source.Code.Operations[index];
                // Folded by now but for a load: an update's operation, which has no
                // instruction, and so no address of its own, nor folds its operands'.
                if (demanded.Folded[index] && operation.Code != bil::Opcode::Load)
                {
                    continue;
                }
                if (form.FoldsAddress || (form.FoldsUnmarkedAddress && (!leavesMarks(operation, marks) || demanded.Marks[index].Mark != Demand::Marked::Kind::Own)))
                {
                    demanded.Addresses[index] = foldAddress(source.Code, chosen, readers, operation.Operands[0], indexed, absolute, demanded.Folded);
                }
                else if (form.FoldsOffset && operation.DataType == bil::Type::I32)
                {
                    const Demand::Address sum = indexed ? foldSum(source.Code, chosen, readers, static_cast<std::uint32_t>(index), demanded.Folded) : Demand::Address{};
                    if (sum.Sum)
                    {
                        demanded.Addresses[index] = sum;
                    }
                    else if (source.Code.Operations[operation.Operands[1]].Code == bil::Opcode::Const)
                    {
                        demanded.Addresses[index] = foldAddress(source.Code, chosen, readers, operation.Operands[0], false, false, demanded.Folded, false);
                    }
                }
            }
        }
        if (!plain)
        {
            if (advanced)
            {
                foldAdvanced(source, chosen, demanded);
            }
            if (divided)
            {
                foldDivided(source, chosen, demanded);
            }
            if (imaged && source.Target.ImageFlags != nullptr)
            {
                foldImaged(source, chosen, demanded);
            }
            foldLowBits(source, chosen, demanded);
            foldUnread(source, chosen, immediates, demanded);
        }
        // In bIL's order, an operand's before its user's. A folded operation reads
        // nothing; the access that folds it reads the register its address is of.
        for (std::size_t index = 0; index < count; index++)
        {
            if (demanded.Folded[index])
            {
                continue;
            }
            const bil::Operation& operation = source.Code.Operations[index];
            const Form& form = *chosen[index];
            demanded.Conditional[index] = form.Left == ConditionLeft::Own || (form.Left == ConditionLeft::Operand && demanded.Conditional[operation.Operands[0]]);
            if (const Demand::Address& sum = demanded.Addresses[index]; sum.Sum)
            {
                demanded.Registered[sum.Register] = true;
                demanded.Registered[sum.Added] = true;
                continue;
            }
            // A store of a bit of an image reads the image, no register of the bit's.
            if (demanded.ImageRead[index] != Demand::NoFold)
            {
                continue;
            }
            // What the form reads in place of its operands, in registers; it reads none of
            // those then.
            ReadInstead instead{};
            const std::uint32_t replaced = form.ReadsInstead != nullptr ? form.ReadsInstead(source, static_cast<std::uint32_t>(index), instead) : 0;
            for (std::uint32_t value = 0; value < replaced; value++)
            {
                demanded.Registered[instead[value]] = true;
            }
            const std::uint32_t operands = replaced != 0 ? 0 : bil::operandCount(operation);
            const std::uint8_t immediate = immediates && form.ImmediatesRead != nullptr ? form.ImmediatesRead(source, static_cast<std::uint32_t>(index)) : std::uint8_t{ 0 };
            const Demand::Update& update = demanded.Updates[index];
            for (std::uint32_t operand = 0; operand < operands; operand++)
            {
                std::uint32_t value = operation.Operands[operand];
                if ((operand == 0 && demanded.Addresses[index].Absolute) || value == demanded.Loads[index])
                {
                    continue;
                }
                // An update's value is its operation's, which reads its other operand here.
                if (operand == 1 && update.Operation != Demand::NoFold)
                {
                    if (!updatedImmediate(source, chosen, immediates, update))
                    {
                        demanded.Registered[updatedValue(source, demanded, update)] = true;
                    }
                    if (const std::uint32_t before = updatedBefore(source, update); before != Demand::NoFold)
                    {
                        demanded.Registered[before] = true;
                    }
                    continue;
                }
                if (operand < 2 && demanded.Narrowed[index][operand] != Demand::NoFold)
                {
                    demanded.Registered[demanded.Narrowed[index][operand]] = true;
                    continue;
                }
                if (operand == 0 && demanded.Addresses[index].Register != Demand::NoFold)
                {
                    value = demanded.Addresses[index].Register;
                    if (demanded.Addresses[index].Added != Demand::NoFold)
                    {
                        demanded.Registered[demanded.Addresses[index].Added] = true;
                    }
                }
                if (!plain && (form.Unread & (1u << operand)) != 0)
                {
                    continue;
                }
                const bool read = (form.ConditionsRead & (1u << operand)) != 0;
                if ((immediate & (1u << operand)) != 0)
                {
                    continue;
                }
                if (!read || !demanded.Conditional[value])
                {
                    demanded.Registered[value] = true;
                }
            }
            const Demand::Marked& marked = demanded.Marks[index];
            if (marked.Mark == Demand::Marked::Kind::Span && marked.Base != Demand::NoFold)
            {
                demanded.Registered[marked.Base] = true;
            }
            // A load it takes reads its address here, in a register but where it is a
            // constant alone.
            const std::uint32_t load = demanded.Loads[index];
            if (load != Demand::NoFold && !demanded.Addresses[load].Absolute)
            {
                const Demand::Address& loaded = demanded.Addresses[load];
                demanded.Registered[loaded.Register != Demand::NoFold ? loaded.Register : source.Code.Operations[load].Operands[0]] = true;
                if (loaded.Added != Demand::NoFold)
                {
                    demanded.Registered[loaded.Added] = true;
                }
            }
        }
    }
}

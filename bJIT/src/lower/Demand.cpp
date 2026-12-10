#include "lower/Demand.hpp"

#include "lower/Form.hpp"
#include "lower/StackCover.hpp"

#include <array>
#include <cstddef>
#include <optional>
#include <utility>

namespace bjit::lower
{
    namespace
    {
        // The address the value is, as an access folds it: the constants added to it, an
        // addition of two values under them, and a left shift of 1 to 3 bits of one of
        // those, or under the constants where nothing is added, each of 32 bits, its
        // operations marked folded where they are used only there. An addition of a
        // constant that others use too is folded through, and stays: what is under it is
        // then marked folded by none, as it reads that. With scales, a left shift folds.
        // None where nothing folds, or where the address is a constant, which needs a
        // register.
        Demand::Address foldAddress(const bil::Block& code, std::span<const Form* const> chosen, std::span<const std::uint32_t> uses, std::uint32_t value, bool adds, bool absolute, std::vector<bool>& folded, bool scales = true)
        {
            const auto computes = [&](std::uint32_t at)
            {
                const bil::Operation& operation = code.Operations[at];
                const bool folds = operation.Code == bil::Opcode::Add || operation.Code == bil::Opcode::Sub || operation.Code == bil::Opcode::ShiftLeft;
                return folds && operation.DataType == bil::Type::I32 && chosen[at] != &GenericForm;
            };
            // Whether every user of the value at is one that folds it: an access, by its
            // address, or an addition or a subtraction of a constant of 32 bits. Folded
            // through, such a value has no user left.
            const auto foldsOnly = [&](std::uint32_t at)
            {
                for (std::size_t index = at + 1; index < code.Operations.size(); index++)
                {
                    const bil::Operation& user = code.Operations[index];
                    const std::uint32_t operands = bil::operandCount(user);
                    for (std::uint32_t operand = 0; operand < operands; operand++)
                    {
                        if (user.Operands[operand] != at)
                        {
                            continue;
                        }
                        const bool addressed = (user.Code == bil::Opcode::Load || user.Code == bil::Opcode::Store) && operand == 0;
                        const bool offset = (user.Code == bil::Opcode::Add || user.Code == bil::Opcode::Sub) && operand == 0 && user.DataType == bil::Type::I32 && code.Operations[user.Operands[1]].Code == bil::Opcode::Const;
                        if (!addressed && !offset)
                        {
                            return false;
                        }
                    }
                }
                return true;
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
            std::array<std::uint32_t, 8> interior{};
            std::size_t interiors = 0;
            std::size_t links = 0;
            std::uint32_t at = value;
            // Through an addition others use only where those fold it too, so that it goes:
            // else the address is its value, which stays.
            while (interiors < interior.size() && links < interior.size() * 2 && computes(at) && (uses[at] == 1 || foldsOnly(at)))
            {
                const bil::Operation& operation = code.Operations[at];
                const std::optional<std::uint32_t> right = constantOf(operation.Operands[1]);
                const std::optional<std::uint32_t> left = constantOf(operation.Operands[0]);
                if (operation.Code == bil::Opcode::Add && right)
                {
                    displacement += *right;
                    at = operation.Operands[0];
                }
                else if (operation.Code == bil::Opcode::Add && left)
                {
                    displacement += *left;
                    at = operation.Operands[1];
                }
                else if (operation.Code == bil::Opcode::Sub && right)
                {
                    displacement -= *right;
                    at = operation.Operands[0];
                }
                else
                {
                    break;
                }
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
                for (std::size_t i = 0; i < interiors; i++)
                {
                    folded[interior[i]] = true;
                }
                return { .Displacement = static_cast<std::int32_t>(address), .Absolute = true };
            }
            // Folded through an addition others use, it reads what is under it, which
            // another access may fold where that addition is its only user: not then.
            if ((interiors == 0 && links == 0) || constantOf(at) || (!alone && computes(at) && uses[at] == 1))
            {
                return {};
            }
            for (std::size_t i = 0; i < interiors; i++)
            {
                folded[interior[i]] = true;
            }
            return { .Register = at, .Displacement = static_cast<std::int32_t>(displacement), .Scale = scale, .Added = added };
        }
    }

    namespace
    {
        // Whether value is one of the host's stack's, with a role in its cover.
        bool ofStack(const CoverSource& source, std::uint32_t value)
        {
            return source.Stack != nullptr && source.Stack->Of[value] != NoStackRole;
        }

        // Folds the operations whose values nothing reads, from the last: those that
        // only compute, reading guest state at most, where no form reads them, an
        // access's folded address reading what it folds to, an operand its form takes
        // as an immediate read by none. An operation in place on the host's stack keeps
        // its role, and reads every operand of the stack's; one its form does not read
        // that is none of the stack's, such as a rounding control the host's own holds,
        // it does not.
        void foldUnread(const CoverSource& source, std::span<const Form* const> chosen, bool immediates, Demand& demanded)
        {
            const std::size_t count = source.Code.Operations.size();
            std::vector<bool> read(count, false);
            for (std::size_t index = count; index-- > 0;)
            {
                const bil::Operation& operation = source.Code.Operations[index];
                const Form& form = *chosen[index];
                const bil::Effects effects = static_cast<bil::Effects>(bil::effects(operation.Code) & ~static_cast<bil::Effects>(bil::Effect::ReadsState));
                const bool kept = form.InPlace || (source.Stack != nullptr && source.Stack->Of[index] != NoStackRole);
                if (demanded.Folded[index])
                {
                    continue;
                }
                if (!read[index] && !kept && effects == 0 && bil::info(operation.Code).HasResult)
                {
                    demanded.Folded[index] = true;
                    continue;
                }
                const Demand::Address& address = demanded.Addresses[index];
                const std::uint32_t operands = bil::operandCount(operation);
                const std::uint8_t immediate = immediates && !kept && form.ImmediatesRead != nullptr ? form.ImmediatesRead(source, static_cast<std::uint32_t>(index)) : std::uint8_t{ 0 };
                for (std::uint32_t operand = 0; operand < operands; operand++)
                {
                    if ((immediate & (1u << operand)) != 0 || ((form.Unread & (1u << operand)) != 0 && (!kept || !ofStack(source, operation.Operands[operand]))))
                    {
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
            }
        }
    }

    Demand demand(const CoverSource& source, std::span<const Form* const> chosen, bool plain, bool immediates, bool addresses, bool marks, bool indexed, bool absolute)
    {
        const std::size_t count = source.Code.Operations.size();
        Demand demanded{ .Conditional = std::vector<bool>(count, false), .Registered = std::vector<bool>(count, plain), .Folded = std::vector<bool>(count, false), .Addresses = std::vector<Demand::Address>(count) };
        if (addresses)
        {
            std::vector<std::uint32_t> uses(count, 0);
            for (const bil::Operation& operation : source.Code.Operations)
            {
                const std::uint32_t operands = bil::operandCount(operation);
                for (std::uint32_t operand = 0; operand < operands; operand++)
                {
                    uses[operation.Operands[operand]]++;
                }
            }
            for (std::size_t index = 0; index < count; index++)
            {
                const Form& form = *chosen[index];
                const bil::Operation& operation = source.Code.Operations[index];
                if (form.FoldsAddress || (form.FoldsUnmarkedAddress && !leavesMarks(operation, marks)))
                {
                    demanded.Addresses[index] = foldAddress(source.Code, chosen, uses, operation.Operands[0], indexed, absolute, demanded.Folded);
                }
                else if (form.FoldsOffset && operation.DataType == bil::Type::I32 && source.Code.Operations[operation.Operands[1]].Code == bil::Opcode::Const)
                {
                    demanded.Addresses[index] = foldAddress(source.Code, chosen, uses, operation.Operands[0], false, false, demanded.Folded, false);
                }
            }
        }
        if (!plain)
        {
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
            const std::uint32_t operands = bil::operandCount(operation);
            const std::uint8_t immediate = immediates && form.ImmediatesRead != nullptr ? form.ImmediatesRead(source, static_cast<std::uint32_t>(index)) : std::uint8_t{ 0 };
            for (std::uint32_t operand = 0; operand < operands; operand++)
            {
                std::uint32_t value = operation.Operands[operand];
                if (operand == 0 && demanded.Addresses[index].Absolute)
                {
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
                if (!plain && (form.Unread & (1u << operand)) != 0 && (!form.InPlace || !ofStack(source, operation.Operands[operand])))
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
        }
        return demanded;
    }
}

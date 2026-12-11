#include "lower/Verifier.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <format>
#include <optional>
#include <string_view>
#include <vector>

namespace bjit::lower
{
    namespace
    {
        // Why the rule last found broken on the thread is: kept here, so that a check
        // that finds none returns a flag alone, in a register.
        std::string& reason()
        {
            thread_local std::string s_Reason;
            return s_Reason;
        }

        // A rule a check finds broken, if it finds one, said in reason.
        class Problem
        {
        public:
            Problem(std::nullopt_t) noexcept
            {
            }

            Problem(std::string text) :
                m_Found(true)
            {
                reason() = std::move(text);
            }

            Problem(const char* text) :
                m_Found(true)
            {
                reason() = text;
            }

            explicit operator bool() const noexcept
            {
                return m_Found;
            }

        private:
            bool m_Found = false;
        };

        // A host instruction's name, as nameOf gives it, made only where a problem is
        // written of it.
        struct InstructionName
        {
            const Host& Target;
            const Instruction& Named;
        };
    }
}

template <>
struct std::formatter<bjit::lower::InstructionName> : std::formatter<std::string_view>
{
    auto format(const bjit::lower::InstructionName& name, std::format_context& context) const
    {
        return std::formatter<std::string_view>::format(bjit::lower::nameOf(name.Target, name.Named), context);
    }
};

namespace bjit::lower
{
    namespace
    {

        // Whether the flags are as a host instruction left them, and the flags register
        // they are, where it named one.
        struct HeldFlags
        {
            bool Held = false;
            std::uint32_t Standing = NoRegister;
        };

        // Where two ways meet, the flags both have.
        void meetFlags(std::optional<HeldFlags>& into, HeldFlags flags)
        {
            if (!into)
            {
                into = flags;
                return;
            }
            into->Held = into->Held && flags.Held;
            into->Standing = into->Standing == flags.Standing ? into->Standing : NoRegister;
        }

        // Virtual registers, a bit each, in words.
        constexpr std::uint32_t WordBits = 64;

        struct RegisterSet
        {
            std::vector<std::uint64_t> Words;

            bool has(std::uint32_t reg) const
            {
                return ((Words[reg / WordBits] >> (reg % WordBits)) & 1) != 0;
            }

            void add(std::uint32_t reg)
            {
                Words[reg / WordBits] |= std::uint64_t{ 1 } << (reg % WordBits);
            }
        };

        // What the verifier has seen of a block where it checks an instruction.
        struct Progress
        {
            // The virtual registers written so far.
            RegisterSet Written;
            // Whether the flags are as a host instruction left them, and the flags register
            // they are, where that instruction named one.
            bool FlagsHeld = false;
            std::uint32_t Standing = NoRegister;
            // Whether the block is settled: a read of a flags register is of the flags
            // that stand.
            bool Settled = false;
            // Whether the block is stacked: no instruction is of x87 values.
            bool Stacked = false;
            // How many registers of the host's x87 stack hold a value.
            std::uint32_t Depth = 0;
            // Whether the host's exit target register is as a copy left it.
            bool TargetHeld = false;
            // Each label: whether it is bound, whether an instruction that goes to it has
            // been seen, and the registers written wherever one is, the label's words of
            // ReachingWords.
            std::vector<bool> Bound;
            std::vector<bool> Reached;
            std::vector<std::uint64_t> ReachingWords;
            // Each label: the flags wherever an instruction that goes to it is, none
            // until one does.
            std::vector<std::optional<HeldFlags>> FlagsReaching;

            // Of a block of registers and labels, nothing seen yet; kept from block to
            // block, so that a check allocates nothing once the thread has checked a
            // block as large.
            void start(std::size_t registers, std::size_t labels, bool settled, bool stacked)
            {
                const std::size_t words = (registers + WordBits - 1) / WordBits;
                Written.Words.assign(words, 0);
                FlagsHeld = false;
                Standing = NoRegister;
                Settled = settled;
                Stacked = stacked;
                Depth = 0;
                TargetHeld = false;
                Bound.assign(labels, false);
                Reached.assign(labels, false);
                ReachingWords.assign(labels * words, 0);
                FlagsReaching.assign(labels, std::nullopt);
            }
        };

        // The registers written whichever way the label is reached: those of the ways
        // before, and of the one where the walk is.
        void meet(Progress& progress, std::uint32_t label)
        {
            const std::size_t words = progress.Written.Words.size();
            const auto into = progress.ReachingWords.begin() + static_cast<std::ptrdiff_t>(label * words);
            if (!progress.Reached[label])
            {
                progress.Reached[label] = true;
                std::ranges::copy(progress.Written.Words, into);
                return;
            }
            for (std::size_t word = 0; word < words; word++)
            {
                into[static_cast<std::ptrdiff_t>(word)] &= progress.Written.Words[word];
            }
        }

        // Whether the instruction before the one at index goes on into it.
        bool fallsInto(const Block& block, std::uint32_t index)
        {
            if (index == 0)
            {
                return true;
            }
            const Instruction& before = block.Instructions[index - 1];
            return before.Kind != InstructionKind::Exit || before.Condition != ExitCondition::Always;
        }

        // The class of the register an operand is, if it is one.
        std::optional<RegisterClass> registerClass(const Block& block, const Operand& operand)
        {
            if (operand.Kind == OperandKind::Virtual)
            {
                return block.Registers[operand.Virtual].Class;
            }
            if (operand.Kind == OperandKind::Host)
            {
                return operand.Host.Class;
            }
            return std::nullopt;
        }

        Problem checkCopy(const Block& block, const Host&, std::uint32_t index, const Progress&)
        {
            const Instruction& instruction = block.Instructions[index];
            if (instruction.OperandCount != 2)
            {
                return std::format("a copy has {} operands, not 2", instruction.OperandCount);
            }
            const Operand& to = instruction.Operands[0];
            const Operand& from = instruction.Operands[1];
            if (to.Access != Access::Write || from.Access != Access::Read)
            {
                return "a copy writes operand 0 and reads operand 1";
            }
            if (to.Kind == OperandKind::Immediate || from.Kind == OperandKind::Immediate)
            {
                return "a copy has an immediate";
            }
            if (to.Kind == OperandKind::Label || from.Kind == OperandKind::Label)
            {
                return "a copy has a label";
            }
            const auto addressed = [](const Operand& operand)
            {
                return operand.Kind == OperandKind::Memory && (operand.Memory.Base.Virtual || operand.Memory.Adds);
            };
            if (addressed(to) || addressed(from))
            {
                return "a copy's memory is addressed by a register of the block's own";
            }
            const auto guests = [](const Operand& operand)
            {
                return operand.Kind == OperandKind::Memory && operand.Memory.Guest;
            };
            if (guests(to) || guests(from))
            {
                return "a copy is of the guest's memory";
            }
            const std::optional<RegisterClass> toClass = registerClass(block, to);
            const std::optional<RegisterClass> fromClass = registerClass(block, from);
            if (!toClass && !fromClass)
            {
                return "a copy has no register";
            }
            if (toClass && fromClass && *toClass != *fromClass)
            {
                return "a copy is between registers of two classes";
            }
            return std::nullopt;
        }

        Problem checkMarker(const Block& block, const Host&, std::uint32_t index, const Progress&)
        {
            const Instruction& instruction = block.Instructions[index];
            if (instruction.OperandCount != 0)
            {
                return "a marker has operands";
            }
            if (instruction.Detail >= block.Markers.size())
            {
                return std::format("marker {} is not in the block", instruction.Detail);
            }
            return std::nullopt;
        }

        Problem checkCall(const Block& block, const Host&, std::uint32_t index, const Progress&)
        {
            const Instruction& instruction = block.Instructions[index];
            if (instruction.Detail >= block.Calls.size())
            {
                return std::format("call {} is not in the block", instruction.Detail);
            }
            if (block.Calls[instruction.Detail].Run == nullptr)
            {
                return "a call has no handler";
            }
            for (std::uint32_t i = 0; i < instruction.OperandCount; i++)
            {
                const Operand& operand = instruction.Operands[i];
                if (operand.Kind != OperandKind::Virtual && operand.Kind != OperandKind::Slot)
                {
                    return std::format("a call's operand {} is neither a virtual register nor a spill slot", i);
                }
                if (operand.Access == Access::ReadWrite || (operand.Access == Access::Write && i != 0))
                {
                    return std::format("a call writes operand {}", i);
                }
            }
            return std::nullopt;
        }

        // Whether an exit of each code is taken only always, in ExitCode's order, and what
        // it is in what the verifier says.
        constexpr std::array<bool, ExitCodeCount> AlwaysTable = { false, true, true, true, true, true, true, true, true, true };
        constexpr std::array<std::string_view, ExitCodeCount> ExitNameTable = { "as recorded", "with the stop the thread's", "by a linked jump", "to a computed address", "through the dispatcher", "that stops the thread", "by a call", "by a call to a computed address", "by a return", "by the stubs' exit" };

        Problem checkExit(const Block& block, const Host&, std::uint32_t index, const Progress& progress)
        {
            const Instruction& instruction = block.Instructions[index];
            if (instruction.OperandCount != 0)
            {
                return "an exit has operands";
            }
            if (static_cast<std::size_t>(instruction.Exit) >= ExitCodeCount)
            {
                return "an exit leaves in no way known";
            }
            // Only a label goes on after one: what follows is reached by what names it.
            const bool last = index + 1 == block.Instructions.size();
            if (instruction.Condition == ExitCondition::Always && !last && block.Instructions[index + 1].Kind != InstructionKind::Label)
            {
                return "instructions follow an exit always taken";
            }
            const auto code = static_cast<std::size_t>(instruction.Exit);
            if (AlwaysTable[code] && instruction.Condition != ExitCondition::Always)
            {
                return std::format("an exit {} is not always taken", ExitNameTable[code]);
            }
            if (instruction.Exit == ExitCode::Stop && instruction.Detail >= block.Stops.size())
            {
                return std::format("stop {} is not in the block", instruction.Detail);
            }
            if ((instruction.Exit == ExitCode::Indirect || instruction.Exit == ExitCode::CallIndirect || instruction.Exit == ExitCode::Return) && !progress.TargetHeld)
            {
                return std::format("an exit {} finds none: no copy before it left one in the host's register for it", ExitNameTable[code]);
            }
            if (instruction.Condition == ExitCondition::Ended && (index == 0 || block.Instructions[index - 1].Kind != InstructionKind::Call))
            {
                return "an exit taken where a call ended the block follows no call";
            }
            const auto called = [](const Instruction& earlier)
            {
                return earlier.Kind == InstructionKind::Call;
            };
            if (instruction.Exit == ExitCode::Recorded && std::none_of(block.Instructions.begin(), block.Instructions.begin() + index, called))
            {
                return "an exit as recorded has no call before it to record it";
            }
            return std::nullopt;
        }

        // What an operand of each kind is to a host instruction, in OperandKind's order: a
        // spill slot is what the instruction takes it as, see checkHost.
        constexpr std::array<OperandKinds, OperandKindCount> OperandKindTable = { 0, RegisterKind, RegisterKind, MemoryKind, ImmediateKind, 0, LabelKind };

        // Whether an instruction may be of the bits: an integer's, an f80's, or a vector
        // register's.
        constexpr bool isWidth(std::uint8_t width) noexcept
        {
            switch (width)
            {
            case 8:
            case 16:
            case 32:
            case 64:
            case 80:
            case 128:
                return true;
            default:
                return false;
            }
        }

        // The bits an instruction is of: those of its operands, none where it has only
        // labels.
        Problem checkWidth(const Instruction& instruction, const InstructionName& name)
        {
            const auto isLabel = [](const Operand& operand)
            {
                return operand.Kind == OperandKind::Label;
            };
            if (std::all_of(instruction.Operands.begin(), instruction.Operands.begin() + instruction.OperandCount, isLabel))
            {
                return instruction.Width == 0 ? std::nullopt : Problem(std::format("{} is of {} bits, and has nothing of bits", name, instruction.Width));
            }
            if (!isWidth(instruction.Width))
            {
                return std::format("{} is of {} bits", name, instruction.Width);
            }
            return std::nullopt;
        }

        // Whether the block has the flags register: one of its registers, of that class.
        bool isFlagsRegister(const Block& block, std::uint32_t number)
        {
            return number < block.Registers.size() && block.Registers[number].Class == RegisterClass::Flags;
        }

        // The flags a host instruction reads are an instruction's: those of the flags
        // register it names, which an instruction before it left, and once the block is
        // settled, which the host's flags still are; or with none named, whatever the
        // instruction before it left. The flags register it leaves is left once.
        Problem checkFlags(const Block& block, const Instruction& instruction, const HostInstruction& known, const InstructionName& name, const Progress& progress)
        {
            const std::uint32_t read = instruction.FlagsRead;
            const std::uint32_t written = instruction.FlagsWritten;
            if (read == NoRegister && readsFlags(known.Flags) && !progress.FlagsHeld)
            {
                return std::format("{} reads flags that no instruction of the host's left", name);
            }
            // One that is not conditional reads them whole, and an access that may fault
            // names those its landing has.
            if (read != NoRegister)
            {
                if (!readsFlags(known.Flags) && instruction.Landing == NoLabel)
                {
                    return std::format("{} names a flags register to read, and reads no flags", name);
                }
                if (!isFlagsRegister(block, read))
                {
                    return std::format("{} reads v{} as a flags register, which it is not", name, read);
                }
                if (!progress.Written.has(read))
                {
                    return std::format("{} reads f{} before an instruction leaves it", name, read);
                }
                if (progress.Settled && progress.Standing != read)
                {
                    return std::format("{} reads f{}, which the host's flags no longer are", name, read);
                }
            }
            if (written != NoRegister)
            {
                if (!writesFlags(known.Flags))
                {
                    return std::format("{} names a flags register to leave, and leaves the flags as they were", name);
                }
                if (!isFlagsRegister(block, written))
                {
                    return std::format("{} leaves v{} as a flags register, which it is not", name, written);
                }
                if (progress.Written.has(written))
                {
                    return std::format("f{} is left twice", written);
                }
            }
            return std::nullopt;
        }

        Problem checkHost(const Block& block, const Host& host, std::uint32_t index, const Progress& progress)
        {
            const Instruction& instruction = block.Instructions[index];
            if (instruction.Code >= host.Instructions.size())
            {
                return std::format("{} has no instruction {}", host.Name, instruction.Code);
            }
            const HostInstruction& known = host.Instructions[instruction.Code];
            if (known.Conditional && (!readsFlags(known.Flags) || instruction.FlagCondition >= host.Conditions.size()))
            {
                return std::format("{} reads the flags by condition {}, which {} has none of", known.Name, instruction.FlagCondition, host.Name);
            }
            if (!known.Conditional && instruction.FlagCondition != 0)
            {
                return std::format("{} has a condition, and reads the flags by none", known.Name);
            }
            const InstructionName name{ .Target = host, .Named = instruction };
            if (instruction.OperandCount != known.OperandCount)
            {
                return std::format("{} has {} operands, not {}", name, instruction.OperandCount, known.OperandCount);
            }
            if (Problem problem = checkWidth(instruction, name))
            {
                return problem;
            }
            if (Problem problem = checkFlags(block, instruction, known, name, progress))
            {
                return problem;
            }
            bool addressed = false;
            bool guarded = false;
            // Whether an operand is the host's x87 stack as one, and whether one is a label.
            bool stacked = false;
            bool labelled = false;
            for (std::uint32_t i = 0; i < instruction.OperandCount; i++)
            {
                const Operand& operand = instruction.Operands[i];
                stacked = stacked || (operand.Kind == OperandKind::Host && operand.Host.Class == RegisterClass::FloatStack);
                labelled = labelled || operand.Kind == OperandKind::Label;
                if (operand.Kind == OperandKind::Memory && operand.Memory.Guest)
                {
                    guarded = true;
                    if (operand.Memory.Scale > 3)
                    {
                        return std::format("{}'s operand {} is the guest's memory at a scale of {} bits", name, i, operand.Memory.Scale);
                    }
                    std::optional<std::uint32_t> wide;
                    forEachAddressing(operand.Memory, [&](const AddressRegister& address)
                    {
                        if (address.Virtual && address.Number < block.Registers.size() && block.Registers[address.Number].Type != bil::Type::I32)
                        {
                            wide = address.Number;
                        }
                    });
                    if (wide)
                    {
                        return std::format("v{} addresses the guest's memory, and is not an i32", *wide);
                    }
                }
                if (operand.Access != known.Accesses[i])
                {
                    return std::format("{}'s operand {} is not accessed as the instruction does", name, i);
                }
                if (operand.Kind == OperandKind::Immediate && writes(operand.Access))
                {
                    return std::format("{} writes an immediate", name);
                }
                // A spill slot is the x87 value it holds where the instruction takes one,
                // until Stacking has the value on the host's stack, and its cell as memory
                // anywhere else.
                const bool valued = operand.Kind == OperandKind::Slot && known.Classes[i] == RegisterClass::Float && (known.Kinds[i] & RegisterKind) != 0;
                if (valued && progress.Stacked)
                {
                    return std::format("{}'s operand {} is an x87 value, which is not on the host's stack", name, i);
                }
                const bool stored = operand.Kind == OperandKind::Memory || (operand.Kind == OperandKind::Slot && !valued);
                const OperandKinds kind = valued ? RegisterKind : stored ? MemoryKind
                                                                         : OperandKindTable[static_cast<std::size_t>(operand.Kind)];
                if (known.Kinds[i] != AnyKind && (known.Kinds[i] & kind) == 0)
                {
                    return std::format("{}'s operand {} is of a kind the instruction does not take there", name, i);
                }
                // A label is an operand only where the instruction says so, and is after
                // what goes to it: a block has no way back.
                if (operand.Kind == OperandKind::Label)
                {
                    if ((known.Kinds[i] & LabelKind) == 0)
                    {
                        return std::format("{}'s operand {} is a label, which the instruction does not go to", name, i);
                    }
                    if (operand.Label >= block.LabelCount)
                    {
                        return std::format("L{} is not in the block", operand.Label);
                    }
                    if (progress.Bound[operand.Label])
                    {
                        return std::format("{} goes to L{}, which is before it", name, operand.Label);
                    }
                }
                if (stored && addressed)
                {
                    return std::format("{} has two operands in memory", name);
                }
                addressed = addressed || stored;
                // An operand read too has the rest of its register as it was.
                const bool isRegister = operand.Kind == OperandKind::Virtual || operand.Kind == OperandKind::Host;
                // A register is of the class the instruction takes there.
                if (isRegister)
                {
                    const bool exists = operand.Kind == OperandKind::Host || operand.Virtual < block.Registers.size();
                    const RegisterClass held = operand.Kind == OperandKind::Host ? operand.Host.Class : exists ? block.Registers[operand.Virtual].Class
                                                                                                               : known.Classes[i];
                    if (held != known.Classes[i])
                    {
                        return std::format("{}'s operand {} is a register of a class the instruction does not take there", name, i);
                    }
                }
                if (isRegister && operand.Access == Access::Write && known.widthOf(i, instruction.Width) < NarrowestRegisterWrite)
                {
                    return std::format("{} writes {} bits of a register, and leaves the rest", name, known.widthOf(i, instruction.Width));
                }
            }
            // The x87 stack has what the instruction takes off it and room for what it
            // leaves, and nothing where the block may go on elsewhere.
            if (known.Popped > progress.Depth)
            {
                return std::format("{} takes {} registers off the x87 stack, which holds {}", name, known.Popped, progress.Depth);
            }
            if (progress.Depth - known.Popped + known.Pushed > host.StackDepth)
            {
                return std::format("{} leaves the x87 stack more than its {} registers", name, host.StackDepth);
            }
            // One of the host's stack as one is of the guest's entries, which are where
            // it numbers them only with none of the block's own values above them.
            if (progress.Depth != 0 && stacked)
            {
                return std::format("{} is of the guest's entries, with {} values of the block's on the x87 stack", name, progress.Depth);
            }
            const bool leaves = instruction.Landing != NoLabel || labelled;
            if (leaves && progress.Depth != 0)
            {
                return std::format("{} may go on elsewhere, with {} values on the x87 stack", name, progress.Depth);
            }
            // An access to the guest's memory may fault, and goes on at a label after it.
            if (guarded != (instruction.Landing != NoLabel))
            {
                return guarded ? std::format("{} accesses the guest's memory and names no landing", name) : std::format("{} names a landing and accesses none of the guest's memory", name);
            }
            if (guarded && instruction.Landing >= block.LabelCount)
            {
                return std::format("L{} is not in the block", instruction.Landing);
            }
            if (guarded && progress.Bound[instruction.Landing])
            {
                return std::format("{}'s landing L{} is before it", name, instruction.Landing);
            }
            return std::nullopt;
        }

        Problem checkLabel(const Block& block, const Host&, std::uint32_t index, const Progress& progress)
        {
            const Instruction& instruction = block.Instructions[index];
            if (instruction.OperandCount != 0)
            {
                return "a label has operands";
            }
            if (instruction.Detail >= block.LabelCount)
            {
                return std::format("L{} is not in the block", instruction.Detail);
            }
            if (progress.Bound[instruction.Detail])
            {
                return std::format("L{} is bound twice", instruction.Detail);
            }
            if (!progress.Reached[instruction.Detail] && !fallsInto(block, index))
            {
                return std::format("nothing goes to L{}", instruction.Detail);
            }
            return std::nullopt;
        }

        // What the verifier has seen once past an instruction that holds, before the
        // registers it writes are counted as written. A copy leaves the flags as a host
        // instruction left them, but one of the flags themselves.
        // And it is what leaves an exit's target in the host's register for it, which
        // other copies leave too.
        void advanceCopy(const Block& block, const Host& host, std::uint32_t index, Progress& progress)
        {
            const Instruction& instruction = block.Instructions[index];
            const auto isFlags = [](const Operand& operand)
            {
                return operand.Kind == OperandKind::Host && operand.Host.Class == RegisterClass::Flags;
            };
            progress.FlagsHeld = progress.FlagsHeld && !isFlags(instruction.Operands[0]) && !isFlags(instruction.Operands[1]);
            progress.Standing = progress.FlagsHeld ? progress.Standing : NoRegister;
            const Operand& to = instruction.Operands[0];
            progress.TargetHeld = progress.TargetHeld || (to.Kind == OperandKind::Host && to.Host == host.ExitTarget);
        }

        // What a hooked or watched marker's, a call's and an exit's code does with the flags is its own, and
        // so is what it does with the exit target register.
        void advanceOwn(const Block&, const Host&, std::uint32_t, Progress& progress)
        {
            progress.FlagsHeld = false;
            progress.Standing = NoRegister;
            progress.TargetHeld = false;
        }

        // A marker that stores its address at most leaves the flags and the target, a MOV
        // to the context; a hook's and a watch's code is their own.
        void advanceMarker(const Block& block, const Host& host, std::uint32_t index, Progress& progress)
        {
            const Instruction& instruction = block.Instructions[index];
            const bool plain = instruction.Detail < block.Markers.size() && !block.Markers[instruction.Detail].Hooked && !block.Markers[instruction.Detail].Watched;
            if (!plain)
            {
                advanceOwn(block, host, index, progress);
            }
        }

        // A faulting access goes to its landing with what was written before it, and so
        // does an instruction that jumps to its label.
        void advanceHost(const Block& block, const Host& host, std::uint32_t index, Progress& progress)
        {
            const Instruction& instruction = block.Instructions[index];
            const HostInstruction& known = host.Instructions[instruction.Code];
            progress.Depth = progress.Depth - known.Popped + known.Pushed;
            // An access faults before it writes anything: its landing has the flags as
            // they were.
            if (instruction.Landing != NoLabel)
            {
                meetFlags(progress.FlagsReaching[instruction.Landing], { .Held = progress.FlagsHeld, .Standing = progress.Standing });
            }
            const bool leaves = writesFlags(known.Flags);
            progress.FlagsHeld = progress.FlagsHeld || leaves;
            progress.Standing = leaves ? instruction.FlagsWritten : progress.Standing;
            if (instruction.Landing != NoLabel)
            {
                meet(progress, instruction.Landing);
            }
            // One that writes the target leaves it there; no other writes it.
            for (std::uint32_t i = 0; i < instruction.OperandCount; i++)
            {
                const Operand& operand = instruction.Operands[i];
                if (operand.Kind == OperandKind::Host && operand.Host == host.ExitTarget && operand.Access != Access::Read)
                {
                    progress.TargetHeld = true;
                }
                else if (operand.Kind == OperandKind::Label)
                {
                    meet(progress, operand.Label);
                    meetFlags(progress.FlagsReaching[operand.Label], { .Held = progress.FlagsHeld, .Standing = progress.Standing });
                }
            }
            // A flags register is left where its instruction goes on: not at the landing
            // of one that faults.
            if (instruction.FlagsWritten != NoRegister)
            {
                progress.Written.add(instruction.FlagsWritten);
            }
        }

        // Past a label, a register is written if it is whichever way the label is
        // reached, and the flags are what every way has.
        void advanceLabel(const Block& block, const Host&, std::uint32_t index, Progress& progress)
        {
            const std::uint32_t label = block.Instructions[index].Detail;
            if (fallsInto(block, index))
            {
                meet(progress, label);
                meetFlags(progress.FlagsReaching[label], { .Held = progress.FlagsHeld, .Standing = progress.Standing });
            }
            const std::size_t words = progress.Written.Words.size();
            const auto reaching = progress.ReachingWords.begin() + static_cast<std::ptrdiff_t>(label * words);
            std::copy(reaching, reaching + static_cast<std::ptrdiff_t>(words), progress.Written.Words.begin());
            progress.Bound[label] = true;
            const HeldFlags flags = progress.FlagsReaching[label].value_or(HeldFlags{});
            progress.FlagsHeld = flags.Held;
            progress.Standing = flags.Standing;
            progress.TargetHeld = false;
        }

        // Checks an instruction of a known kind by its kind, and where it holds, takes the
        // progress past it.
        Problem step(const Block& block, const Host& host, std::uint32_t index, Progress& progress)
        {
            switch (block.Instructions[index].Kind)
            {
            case InstructionKind::Copy:
                if (Problem problem = checkCopy(block, host, index, progress))
                {
                    return problem;
                }
                advanceCopy(block, host, index, progress);
                break;
            case InstructionKind::Marker:
                if (Problem problem = checkMarker(block, host, index, progress))
                {
                    return problem;
                }
                advanceMarker(block, host, index, progress);
                break;
            case InstructionKind::Call:
                if (Problem problem = checkCall(block, host, index, progress))
                {
                    return problem;
                }
                advanceOwn(block, host, index, progress);
                break;
            case InstructionKind::Exit:
                if (Problem problem = checkExit(block, host, index, progress))
                {
                    return problem;
                }
                advanceOwn(block, host, index, progress);
                break;
            case InstructionKind::Host:
                if (Problem problem = checkHost(block, host, index, progress))
                {
                    return problem;
                }
                advanceHost(block, host, index, progress);
                break;
            case InstructionKind::Label:
                if (Problem problem = checkLabel(block, host, index, progress))
                {
                    return problem;
                }
                advanceLabel(block, host, index, progress);
                break;
            }
            return std::nullopt;
        }

        // The operands every kind's must be: of a kind, virtual registers that exist and are
        // read only once written, and spill slots only once placed, with no virtual
        // register left.
        Problem checkOperands(const Block& block, const Instruction& instruction, bool placed, const RegisterSet& written)
        {
            if (instruction.OperandCount > MaxOperandCount)
            {
                return std::format("{} operands", instruction.OperandCount);
            }
            for (std::uint32_t i = 0; i < instruction.OperandCount; i++)
            {
                const Operand& operand = instruction.Operands[i];
                if (operand.Kind == OperandKind::None || operand.Kind > OperandKind::Label)
                {
                    return std::format("operand {} is of no kind", i);
                }
                if (operand.Kind == OperandKind::Slot && !placed)
                {
                    return std::format("operand {} is a spill slot before placement", i);
                }
                if (operand.Kind == OperandKind::Memory && operand.Memory.Absolute && (!operand.Memory.Guest || operand.Memory.Adds || operand.Memory.Scale != 0 || operand.Memory.Displacement < 0))
                {
                    return std::format("operand {} is absolute, and not the guest's memory below 2 GB alone", i);
                }
                // The registers of the block's own that the operand names, and whether the
                // instruction reads each: one that addresses memory always is.
                std::array<std::uint32_t, 2> names{};
                std::uint32_t count = 0;
                const bool addresses = operand.Kind == OperandKind::Memory;
                if (addresses)
                {
                    forEachAddressing(operand.Memory, [&](const AddressRegister& address)
                    {
                        if (address.Virtual)
                        {
                            names[count++] = address.Number;
                        }
                    });
                }
                else if (operand.Kind == OperandKind::Virtual)
                {
                    names[count++] = operand.Virtual;
                }
                for (std::uint32_t at = 0; at < count; at++)
                {
                    const std::uint32_t named = names[at];
                    if (placed)
                    {
                        return std::format("v{} has no place", named);
                    }
                    if (named >= block.Registers.size())
                    {
                        return std::format("v{} is not in the block", named);
                    }
                    if (block.Registers[named].Class == RegisterClass::Flags)
                    {
                        return std::format("f{} is an operand, and a flags register has no place", named);
                    }
                    if ((addresses || reads(operand.Access)) && !written.has(named))
                    {
                        return std::format("v{} is read before it is written", named);
                    }
                    if (addresses && block.Registers[named].Class != RegisterClass::General)
                    {
                        return std::format("v{} addresses memory, and is not a general register", named);
                    }
                }
            }
            return std::nullopt;
        }
    }

    std::expected<void, Violation> verify(const Block& block, const Host& host, BlockStage stage)
    {
        const bool placed = stage == BlockStage::Placed || stage == BlockStage::Stacked;
        for (const Truth& truth : block.Truths)
        {
            const bool general = truth.Value < block.Registers.size() && block.Registers[truth.Value].Class == RegisterClass::General;
            // Or the flags whole, WholeFlags.
            if (!isFlagsRegister(block, truth.Flags) || !general || (truth.Condition >= host.Conditions.size() && truth.Condition != WholeFlags))
            {
                return std::unexpected(Violation{ .Instruction = 0, .Reason = std::format("a truth has v{} hold what v{} says by condition {}: a general register, a flags register and a condition of {}'s they are not", truth.Value, truth.Flags, truth.Condition, host.Name) });
            }
        }
        thread_local Progress s_Progress;
        Progress& progress = s_Progress;
        progress.start(block.Registers.size(), block.LabelCount, stage != BlockStage::Covered, stage == BlockStage::Stacked);
        for (std::uint32_t index = 0; index < block.Instructions.size(); index++)
        {
            const Instruction& instruction = block.Instructions[index];
            if (static_cast<std::size_t>(instruction.Kind) >= InstructionKindCount)
            {
                return std::unexpected(Violation{ .Instruction = index, .Reason = "its kind is unknown" });
            }
            if (instruction.Kind != InstructionKind::Host && (instruction.FlagsRead != NoRegister || instruction.FlagsWritten != NoRegister))
            {
                return std::unexpected(Violation{ .Instruction = index, .Reason = "it names a flags register, and is no instruction of the host's" });
            }
            Problem problem = checkOperands(block, instruction, placed, progress.Written);
            // Only the host's instructions and copies are between two of its x87 stack's,
            // and markers nothing may run at. A copy of the stack itself is none of
            // those: the guest's takes its place, or is taken from it.
            const auto passed = [&]()
            {
                return instruction.Kind == InstructionKind::Marker && instruction.Detail < block.Markers.size() && !block.Markers[instruction.Detail].Hooked && !block.Markers[instruction.Detail].Watched;
            };
            const auto own = [&]()
            {
                return instruction.Kind == InstructionKind::Host || (instruction.Kind == InstructionKind::Copy && !movesStack(instruction));
            };
            if (!problem && progress.Depth != 0 && !own() && !passed())
            {
                problem = std::format("{} values are on the x87 stack where the block may be left, or code that is not its own runs", progress.Depth);
            }
            if (!problem)
            {
                problem = step(block, host, index, progress);
            }
            if (problem)
            {
                return std::unexpected(Violation{ .Instruction = index, .Reason = std::move(reason()) });
            }
            for (std::uint32_t i = 0; i < instruction.OperandCount; i++)
            {
                const Operand& operand = instruction.Operands[i];
                if (operand.Kind == OperandKind::Virtual && writes(operand.Access))
                {
                    progress.Written.add(operand.Virtual);
                }
            }
        }
        for (std::uint32_t label = 0; label < block.LabelCount; label++)
        {
            if (progress.Reached[label] && !progress.Bound[label])
            {
                const auto last = static_cast<std::uint32_t>(block.Instructions.empty() ? 0 : block.Instructions.size() - 1);
                return std::unexpected(Violation{ .Instruction = last, .Reason = std::format("L{} is named and not bound", label) });
            }
        }
        if (block.Instructions.empty() || block.Instructions.back().Kind != InstructionKind::Exit || block.Instructions.back().Condition != ExitCondition::Always)
        {
            const auto last = static_cast<std::uint32_t>(block.Instructions.empty() ? 0 : block.Instructions.size() - 1);
            return std::unexpected(Violation{ .Instruction = last, .Reason = "the block does not end with an exit always taken" });
        }
        return {};
    }
}

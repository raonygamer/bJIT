#include "lower/Placement.hpp"

#include "lower/Builder.hpp"

#include <array>
#include <cstddef>
#include <format>
#include <optional>
#include <string>

namespace bjit::lower
{
    namespace
    {
        constexpr std::string_view Stage = "placement";

        using Problem = std::optional<std::string>;

        // Places one block: each instruction of from, by its kind, into to.
        class PlainPlacement
        {
        public:
            PlainPlacement(const Block& from, const Host& host, Block& to) :
                m_From(from),
                m_Host(host),
                m_To(to),
                m_Out(to)
            {
            }

            std::optional<Failure> run()
            {
                for (std::uint32_t index = 0; index < m_From.Instructions.size(); index++)
                {
                    const Instruction& instruction = m_From.Instructions[index];
                    if (Problem problem = (this->*KindTable[static_cast<std::size_t>(instruction.Kind)])(instruction))
                    {
                        return Failure{ .Stage = Stage, .Operation = instruction.Operation, .Form = {}, .Reason = std::format("instruction {}: {}", index, *problem) };
                    }
                }
                return std::nullopt;
            }

        private:
            // The spill slot of a virtual register: its own.
            static std::uint32_t slotOf(std::uint32_t reg) noexcept
            {
                return reg;
            }

            // The host's temporary for the operand'th of an instruction's virtual registers.
            std::optional<HostRegister> temporary(std::uint32_t reg, std::uint32_t operand) const
            {
                const std::span<const HostRegister> temporaries = m_Host.Temporaries[static_cast<std::size_t>(m_From.Registers[reg].Class)];
                if (operand >= temporaries.size())
                {
                    return std::nullopt;
                }
                return temporaries[operand];
            }

            // Whether the register is in its slot and nowhere else, an instruction's operand
            // there: the host has no temporary of its class.
            bool isSlotBound(std::uint32_t reg) const
            {
                return m_Host.Temporaries[static_cast<std::size_t>(m_From.Registers[reg].Class)].empty();
            }

            Problem unchanged(const Instruction& instruction)
            {
                m_To.Instructions.push_back(instruction);
                return std::nullopt;
            }

            Problem copy(const Instruction& instruction)
            {
                const Operand& to = instruction.Operands[0];
                const Operand& from = instruction.Operands[1];
                const bool toVirtual = to.Kind == OperandKind::Virtual;
                const bool fromVirtual = from.Kind == OperandKind::Virtual;
                if (!toVirtual && !fromVirtual)
                {
                    return unchanged(instruction);
                }
                // Between a slot and a register of the host's, the copy itself.
                if (toVirtual && from.Kind == OperandKind::Host)
                {
                    m_Out.copy(slotOperand(slotOf(to.Virtual), Access::Write), from, instruction.Operation);
                    return std::nullopt;
                }
                if (fromVirtual && to.Kind == OperandKind::Host)
                {
                    m_Out.copy(to, slotOperand(slotOf(from.Virtual), Access::Read), instruction.Operation);
                    return std::nullopt;
                }
                // Else through a temporary: a host copies from memory to memory in no one
                // instruction.
                const std::optional<HostRegister> through = temporary(toVirtual ? to.Virtual : from.Virtual, 0);
                if (!through)
                {
                    return "the host has no temporary of the register's class";
                }
                m_Out.copy(hostOperand(*through, Access::Write), fromVirtual ? slotOperand(slotOf(from.Virtual), Access::Read) : from, instruction.Operation);
                m_Out.copy(toVirtual ? slotOperand(slotOf(to.Virtual), Access::Write) : to, hostOperand(*through, Access::Read), instruction.Operation);
                return std::nullopt;
            }

            Problem call(const Instruction& instruction)
            {
                Instruction placed = instruction;
                for (std::uint32_t i = 0; i < placed.OperandCount; i++)
                {
                    Operand& operand = placed.Operands[i];
                    if (operand.Kind == OperandKind::Virtual)
                    {
                        operand = slotOperand(slotOf(operand.Virtual), operand.Access);
                    }
                }
                m_To.Instructions.push_back(placed);
                return std::nullopt;
            }

            Problem host(const Instruction& instruction)
            {
                Instruction placed = instruction;
                // The virtual registers the instruction names, each once, and the
                // temporary each is in.
                std::array<std::uint32_t, MaxNamedCount> named{};
                std::array<HostRegister, MaxNamedCount> held{};
                std::array<bool, MaxNamedCount> read{};
                std::array<bool, MaxNamedCount> written{};
                std::uint32_t count = 0;
                // The temporary of the virtual register reg, which the instruction reads or
                // writes so: its own from the first time it is named.
                const auto hold = [&](std::uint32_t reg, Access access) -> std::optional<HostRegister>
                {
                    std::uint32_t at = 0;
                    while (at < count && named[at] != reg)
                    {
                        at++;
                    }
                    if (at == count)
                    {
                        const std::optional<HostRegister> temporary = this->temporary(reg, count);
                        if (!temporary)
                        {
                            return std::nullopt;
                        }
                        named[count] = reg;
                        held[count] = *temporary;
                        count++;
                    }
                    read[at] = read[at] || reads(access);
                    written[at] = written[at] || writes(access);
                    return held[at];
                };
                for (std::uint32_t i = 0; i < placed.OperandCount; i++)
                {
                    Operand& operand = placed.Operands[i];
                    // A register that addresses memory is read, whatever is done with the
                    // memory.
                    if (operand.Kind == OperandKind::Memory)
                    {
                        bool holds = true;
                        forEachAddressing(operand.Memory, [&](AddressRegister& address)
                        {
                            if (!address.Virtual)
                            {
                                return;
                            }
                            const std::optional<HostRegister> reg = hold(address.Number, Access::Read);
                            holds = holds && reg.has_value();
                            if (reg)
                            {
                                address = { .Virtual = false, .Host = *reg, .Number = 0 };
                            }
                        });
                        if (!holds)
                        {
                            return "the host has too few temporaries of the register's class";
                        }
                        continue;
                    }
                    if (operand.Kind != OperandKind::Virtual)
                    {
                        continue;
                    }
                    // A register of a class the host has no temporary of is its slot to
                    // the instruction, as an x87 value is: what the host makes of the
                    // instruction reads and writes it there. One of another class only
                    // where the instruction takes memory for it.
                    if (isSlotBound(operand.Virtual))
                    {
                        const OperandKinds kinds = m_Host.Instructions[instruction.Code].Kinds[i];
                        if (m_From.Registers[operand.Virtual].Class != RegisterClass::Float && kinds != AnyKind && (kinds & MemoryKind) == 0)
                        {
                            return "the host has no temporary of the register's class, and the instruction takes no memory for it";
                        }
                        operand = slotOperand(slotOf(operand.Virtual), operand.Access);
                        continue;
                    }
                    const std::optional<HostRegister> reg = hold(operand.Virtual, operand.Access);
                    if (!reg)
                    {
                        return "the host has too few temporaries of the register's class";
                    }
                    operand = hostOperand(*reg, operand.Access);
                }
                for (std::uint32_t i = 0; i < count; i++)
                {
                    if (read[i])
                    {
                        m_Out.copy(hostOperand(held[i], Access::Write), slotOperand(slotOf(named[i]), Access::Read), instruction.Operation);
                    }
                }
                m_To.Instructions.push_back(placed);
                for (std::uint32_t i = 0; i < count; i++)
                {
                    if (written[i])
                    {
                        m_Out.copy(slotOperand(slotOf(named[i]), Access::Write), hostOperand(held[i], Access::Read), instruction.Operation);
                    }
                }
                return std::nullopt;
            }

            using KindPlacement = Problem (PlainPlacement::*)(const Instruction&);

            // In InstructionKind's order.
            static constexpr std::array<KindPlacement, InstructionKindCount> KindTable = { &PlainPlacement::copy, &PlainPlacement::unchanged, &PlainPlacement::call, &PlainPlacement::unchanged, &PlainPlacement::host, &PlainPlacement::unchanged };

            const Block& m_From;
            const Host& m_Host;
            Block& m_To;
            Builder m_Out;
        };
    }

    std::expected<Placed, Failure> place(const Block& block, const Host& host)
    {
        Placed placed{ .Code = { .Start = block.Start, .Registers = block.Registers, .Instructions = {}, .Markers = block.Markers, .Calls = block.Calls, .Stops = block.Stops, .Truths = block.Truths, .LabelCount = block.LabelCount }, .SlotCount = static_cast<std::uint32_t>(block.Registers.size()) };
        placed.Code.Instructions.reserve(block.Instructions.size());
        PlainPlacement placement(block, host, placed.Code);
        if (std::optional<Failure> failure = placement.run())
        {
            return std::unexpected(std::move(*failure));
        }
        return placed;
    }
}

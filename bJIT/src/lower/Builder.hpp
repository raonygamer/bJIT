#pragma once

#include "lower/Block.hpp"

#include <cstdint>
#include <initializer_list>
#include <optional>
#include <span>

namespace bjit::lower
{
    // Appends virtual registers and instructions to a block. What it appends is as the
    // caller gave it: Verifier says whether the block holds.
    class Builder
    {
    public:
        explicit Builder(Block& block) noexcept :
            m_Block(block)
        {
        }

        // A new virtual register for a bIL value of type, and its number.
        std::uint32_t add(bil::Type type);

        // to becomes from.
        void copy(Operand to, Operand from, std::uint32_t operation = NoOperation);

        void marker(const Marker& marker);

        // The generic form of a bIL operation: its handler's call, with its result's and its
        // operands' virtual registers.
        void call(const GenericCall& call, std::optional<std::uint32_t> result, std::span<const std::uint32_t> operands, std::uint32_t operation);

        // An exit, for target where its code has one; statusLeft as Instruction::StatusLeft.
        void exit(ExitCode code, ExitCondition condition, std::uint32_t operation = NoOperation, Address target = 0, Address returns = 0, bool statusLeft = false);

        // The exit that stops the thread as the record says.
        void stop(const StopRecord& record, std::uint32_t operation = NoOperation, bool statusLeft = false);

        // An instruction of the host's, by its code there, on operands of width bits. One
        // that accesses the guest's memory names the label it goes on at if it faults.
        void host(std::uint16_t code, std::uint8_t width, std::initializer_list<Operand> operands, std::uint32_t operation = NoOperation, std::uint32_t landing = NoLabel);

        // A new flags register, and its number: the flags as the instruction that names it
        // leaves them.
        std::uint32_t flags();

        // An instruction of the host's that leaves the flags as the flags register is,
        // from here.
        void leaving(std::uint32_t flags, std::uint16_t code, std::uint8_t width, std::initializer_list<Operand> operands, std::uint32_t operation = NoOperation, std::uint32_t landing = NoLabel);

        // A conditional one, which reads the flags by the host's condition: those of the
        // flags register, or with none, as the instruction before it left them.
        void conditional(std::uint16_t code, std::uint8_t condition, std::uint8_t width, std::initializer_list<Operand> operands, std::uint32_t operation = NoOperation, std::uint32_t flags = NoRegister, std::uint32_t landing = NoLabel);

        // One that is not conditional and needs the flags to be the flags register where it
        // runs: one that reads them whole, or one whose landing finds them there.
        void needing(std::uint32_t flags, std::uint16_t code, std::uint8_t width, std::initializer_list<Operand> operands, std::uint32_t operation = NoOperation, std::uint32_t landing = NoLabel);

        // One that needs the flags to be the flags register read where it runs, keeps some
        // of them, and leaves them as written from here. One that accesses the guest's
        // memory names its landing, as host's do.
        void passing(std::uint32_t read, std::uint32_t written, std::uint16_t code, std::uint8_t width, std::initializer_list<Operand> operands, std::uint32_t operation = NoOperation, std::uint32_t landing = NoLabel);

        // The general register value holds what the flags register says by condition.
        void truth(std::uint32_t flags, std::uint8_t condition, std::uint32_t value);

        // A new label, and its number: for instructions to name, until bind places it.
        std::uint32_t label();

        // The label is here, before the next instruction.
        void bind(std::uint32_t label);

    private:
        Block& m_Block;
    };
}

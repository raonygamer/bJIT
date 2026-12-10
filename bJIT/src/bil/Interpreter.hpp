#pragma once

#include "bil/Block.hpp"

#include <bjit/Error.hpp>
#include <bjit/Execution.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace bjit::bil
{
    // How a block ended, and where the guest goes on.
    enum class ExitKind : std::uint8_t
    {
        // At Target, through a jump that may be linked: jump, and branch either way.
        Jump,
        // At Target, through the dispatcher.
        Exit,
        // At Target, computed.
        Indirect,
        // A call of Target, whose return goes on at Next.
        Call,
        // A return to Target.
        Return,
        // The thread stops, for Reason, at the instruction Source.
        Stop
    };

    struct BlockExit
    {
        ExitKind Kind = ExitKind::Stop;
        Address Target = 0;
        Address Next = 0;
        StopReason Reason = StopReason::None;
        FaultKind Fault = FaultKind::AccessViolation;
        Address Source = 0;
    };

    // A value while a block runs. Integers and floats are in Low, zero-extended from their
    // width; a v128 fills both. A flags value holds, in High, its undefined bits in the low
    // half, and in the high half the guest instruction whose operation left them so.
    struct Cell
    {
        std::uint64_t Low = 0;
        std::uint64_t High = 0;
    };

    // The guest memory a run of blocks accessed: each store's bytes as they were before it,
    // so that the stores can be undone, latest first; and where NotesLoads, what each load
    // read.
    struct MemoryJournal
    {
        struct Store
        {
            Address At;
            std::uint32_t Size;
            std::array<std::byte, 16> Before;
        };

        struct Load
        {
            Address At;
            std::uint32_t Size;
        };

        std::vector<Store> Stores;
        std::vector<Load> Loads;
        bool NotesLoads = false;
        // The store noted last, until it is made.
        Store Pending{};

        // Notes the size bytes at at, before a store to them. The store is one of Stores
        // once stored tells it was made: one that faulted, reading the bytes or writing
        // them, changed nothing, and is not there to be undone.
        void noteStore(Address at, std::uint32_t size) noexcept;
        void stored() noexcept;

        void noteLoad(Address at, std::uint32_t size)
        {
            if (NotesLoads)
            {
                Loads.push_back({ .At = at, .Size = size });
            }
        }

        // Puts the memory back as it was before the stores noted, and forgets them; the
        // loads noted stay.
        void undo() noexcept;
    };

    // A read of flags that no definition gave a value: a condition or a flag bit of them.
    struct UnspecifiedRead
    {
        // The guest instruction that read them, and the one whose operation left them so.
        Address Reader = 0;
        Address LeftBy = 0;
        std::uint32_t Flags = 0;
    };

    struct Frame;
    struct Instruction;

    // Runs one operation and returns the next, or null where the block ends.
    using Handler = const Instruction* (*)(const Instruction*, Frame&);

    // An operation as the interpreter runs it: its handler, chosen for its opcode and types when
    // the block is prepared, with its slots resolved to their homes.
    struct Instruction
    {
        Handler Run;
        std::uint32_t Result;
        std::array<std::uint32_t, MaxOperandCount> Operands;
        std::uint64_t Immediate;
        std::uint32_t Auxiliary;
        Address Source;
    };

    struct Frame
    {
        Cell* Values;
        // The state the layout's homes are offsets into.
        std::byte* State;
        BlockExit* Exit;
        // The instruction running.
        const Instruction* Current;
        // Where accesses to guest memory are noted, if anywhere.
        MemoryJournal* Journal;
        // The flags slot's undefined bits, as a flags value's High holds them: none where the
        // block is entered.
        std::uint64_t StatusUndefined;
        // The block's first read of undefined flags, where they are noted.
        UnspecifiedRead* Unspecified;
    };

    // A block made ready to interpret.
    struct PreparedBlock
    {
        Address Start = 0;
        std::vector<Instruction> Instructions;
    };

    // Runs bIL blocks without generating code: each operation by a handler from a table, chosen
    // for it once when its block is prepared, each handler handing on to the next as an
    // execution unit dispatches, never through one switch over all opcodes.
    //
    // Guest state lives at its homes throughout: getstate reads it there and setstate
    // writes it there, so that at every operation, and at a barrier, a host function sees it as
    // the guest left it.
    //
    // One Interpreter runs blocks on one thread at a time.
    class Interpreter
    {
    public:
        // Verifies block and resolves its slots to the homes its layout gives them.
        static Result<PreparedBlock> prepare(const Block& block);

        // Runs block against state, the base of the layout's homes.
        //
        // An access to guest memory that faults does not return here: the host's fault
        // handling takes the thread elsewhere, with guest state as the operations before it left it.
        // With a journal, each access to guest memory is noted there, a store before it.
        BlockExit run(const PreparedBlock& block, void* state, MemoryJournal* journal = nullptr);

        // The guest instruction of the operation that ran last: after a fault, the faulting one's.
        Address source() const noexcept
        {
            return m_Frame.Current != nullptr ? m_Frame.Current->Source : 0;
        }

        // Of the block that ran last: the flags its flags slot holds that no definition gave
        // a value, and the guest instruction that left them so.
        std::uint32_t undefinedStatus() const noexcept
        {
            return static_cast<std::uint32_t>(m_Frame.StatusUndefined);
        }

        Address undefinedStatusSource() const noexcept
        {
            return static_cast<Address>(m_Frame.StatusUndefined >> 32);
        }

        // Its first read of flags no definition gave a value, where it made one.
        const UnspecifiedRead& unspecifiedRead() const noexcept
        {
            return m_Unspecified;
        }

    private:
        std::vector<Cell> m_Values;
        Frame m_Frame{};
        BlockExit m_Exit;
        UnspecifiedRead m_Unspecified;
    };
}

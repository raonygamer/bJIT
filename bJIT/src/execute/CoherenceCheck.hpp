#pragma once

#include "bil/Interpreter.hpp"
#include "execute/CapturedBlock.hpp"
#include "execute/ThreadContext.hpp"
#include "translate/CodeCache.hpp"

#include <bjit/Memory.hpp>

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace bjit
{
    struct ExecutionEnvironment;

    // Checks a thread's lowered blocks against the interpreter, for
    // CoherenceReference::Interpreted: see there. One per dispatcher, on its thread.
    class CoherenceCheck
    {
    public:
        explicit CoherenceCheck(const ExecutionEnvironment& environment);

        // Before checked, the block at address, is entered with context: interprets the
        // block on a copy of context, and undoes its stores, for verify. Not every run of a
        // block is checked, nor any where checkable is false, as where host code runs first.
        void prepare(const ThreadContext& context, Address address, const TranslatedBlock& checked, bool checkable);

        // Where the thread goes on at address after the block prepare saw: where the
        // interpreter's went on there too, logs what differs and makes it the
        // interpreter's.
        void verify(ThreadContext& context, Address address);

        // Whether the thread may go from the block it ran last to next, the block at address,
        // without coming back to the dispatcher: where both have been checked as often as
        // they are, and run on unchecked.
        bool linkable(Address address, const TranslatedBlock& next) const;

        // The table of indirect entries the block prepare saw runs with: the linker's, but
        // where its run is checked, one with no block in it. A checked block then comes
        // back to the dispatcher wherever it leaves for, a computed address too, and
        // verify sees what it left and nothing a block after it did.
        std::uintptr_t indirectTable() const noexcept;

    private:
        // The interpreter's form of a block, lifted for the translation it checks.
        struct Reference
        {
            std::uintptr_t Checked = 0;
            std::optional<TranslatedBlock> Block;
            std::uint32_t Runs = 0;
            std::uint32_t Reports = 0;
            // Whether a read of flags no definition gave a value was logged.
            bool ReadUnspecified = false;
            // The bIL Block was prepared from, where blocks that differ are captured.
            std::optional<bil::Block> Code;
            // TranslatedBlock::Vendor of the block checked.
            bool Vendor = false;
        };

        // What a line of a difference ends with, where the block is TranslatedBlock::Vendor.
        static std::string_view vendorOf(const Reference& reference) noexcept;

        // A store of the interpreter's: where, and what it left there.
        struct Stored
        {
            Address At;
            std::uint32_t Size;
            std::array<std::byte, 16> After;
        };

        // Runs the reference block on m_Expected's state, its faults recovered; whether it
        // left the block.
        bool settled(Address address, std::uintptr_t checked) const;
        bool interpret(const bil::PreparedBlock& code, bil::BlockExit& exit);
        bool slotsDiffer(ThreadContext& context, Reference& reference, Address address);
        bool memoryDiffers(Reference& reference, Address address);
        // The guest memory the reference read or stored, as it is now: before its stores, or after
        // they are undone.
        void noteAccessed();
        void capture(const Reference& reference);

        const ExecutionEnvironment& m_Environment;
        bil::Interpreter m_Interpreter;
        bil::MemoryJournal m_Journal;
        std::unordered_map<Address, Reference> m_References;
        // A table of indirect entries as the linker's is with no block in it: every
        // address leads to the code that leaves for the dispatcher.
        std::vector<std::uintptr_t> m_NoBlocks;
        // The block the thread entered last, and its translation.
        Address m_Last = 0;
        std::uintptr_t m_LastChecked = 0;
        // The block prepared, where it goes on, and the state and stores it leaves there.
        Reference* m_Pending = nullptr;
        Address m_Block = 0;
        Address m_Next = 0;
        std::unique_ptr<ThreadContext> m_Expected;
        std::vector<Stored> m_Stored;
        // Where blocks are captured, what the block prepared was entered with, and the memory
        // it accessed then.
        std::filesystem::path m_Capture;
        std::unique_ptr<ThreadContext> m_Entry;
        std::vector<CapturedBlock::Bytes> m_Accessed;
    };
}

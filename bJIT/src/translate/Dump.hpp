#pragma once

#include "translate/CodeCache.hpp"

#include <bjit/guest/Memory.hpp>

#include <array>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace bjit::translate
{
    /// A guest instruction as it was translated: its bytes, read when it was.
    struct DumpedInstruction
    {
        bjit::guest::Address Address = 0;     ///< Its guest address.
        std::uint8_t Length = 0;              ///< Its length in bytes.
        std::array<std::uint8_t, 15> Bytes{}; ///< Its bytes, the first Length of them used.
        bool Rewritten = false;               ///< Made by Magnum T1, not the guest's own.
    };

    /// What one translation was made of: the guest's instructions and the host code as it was
    /// placed, before links patched its exits.
    struct DumpedBlock
    {
        guest::Address Entry = 0; ///< The guest address of its first instruction.
        /// Where the host code starts, its indirect entry included.
        std::uintptr_t CodeStart = 0;
        std::uintptr_t HostStart = 0;   ///< Where the block is entered directly.
        std::vector<std::uint8_t> Code; ///< The host code, from CodeStart.
        /// Host code offset and guest address of each instruction, as Block has them.
        std::vector<std::pair<std::uint32_t, guest::Address>> Instructions;
        std::vector<CodeSpan> Spans;          ///< As Block has them.
        std::vector<DumpedInstruction> Guest; ///< The instructions translated, after Magnum T1.
        /// The guest's own instructions, where Magnum T1 changed them; else empty.
        std::vector<DumpedInstruction> BeforeT1;
        bool Again = false; ///< Translated again for Magnum.
    };

    /// An exit of one translated block linked to another's code, or left to the dispatcher
    /// where the jump could not reach it: the host address of its jump, and the code it leads
    /// to.
    struct DumpedLink
    {
        std::uintptr_t Jump = 0;            ///< The host address of the exit's jump.
        guest::Address Target = 0;          ///< The guest address of the block it leads to.
        std::uintptr_t TargetHostStart = 0; ///< That block's HostStart.
        bool Linked = false;                ///< Whether the jump was linked.
    };

    /// Writes translations to a folder as they are made.
    ///
    /// Each goes in a folder of its own named after its entry (0x00011370, and 0x00011370.2 for
    /// its next translation): source.asm, the guest's code, and target.asm, the host's. Each
    /// instruction names its lines in the other files (file:line). A translation another
    /// thread made first is written too, though never run. linkings.json lists every
    /// translation, the guest addresses its code exits to, and the exits linked to other
    /// translations as the guest ran; it is written again a second at most after it changes.
    ///
    /// Translation threads never wait for it: Submit queues what a block was made of, and a
    /// thread of its own formats and writes it. Past Backlog bytes queued, blocks are left out,
    /// and their count written to dropped.txt.
    class Dump
    {
    public:
        /// How many bytes of blocks may be queued before more are left out.
        static constexpr std::size_t Backlog = std::size_t{ 256 } << 20;

        Dump() = default;
        Dump(const Dump&) = delete;
        Dump& operator=(const Dump&) = delete;
        /// Writes what is queued, then stops.
        ~Dump();

        /// Starts writing to a folder, made if missing, removing the block folders of earlier
        /// dumps. Once only.
        ///
        /// @param folder The folder.
        /// @return Whether it is written to: false where it cannot be, or was opened before.
        bool Open(const std::filesystem::path& folder);

        /// Queues a translation to be written, or counts it dropped past Backlog.
        ///
        /// @param block What it was made of.
        void Submit(DumpedBlock block);

        /// Queues a link for linkings.json.
        ///
        /// @param link The link.
        void Submit(const DumpedLink& link);

    private:
        /// What the writer keeps of a translation for linkings.json.
        struct Written
        {
            guest::Address Entry = 0;     ///< The guest address of its first instruction.
            std::string Folder;           ///< Its folder's name.
            std::uintptr_t CodeStart = 0; ///< Where its host code starts, its indirect entry included.
            std::size_t CodeSize = 0;     ///< The size of its host code, in bytes.
            std::uintptr_t HostStart = 0; ///< Where it is entered directly.
            /// Host code offset and guest address of each instruction.
            std::vector<std::pair<std::uint32_t, guest::Address>> Instructions;
            std::vector<guest::Address> Exits; ///< The guest addresses its code exits to.
        };

        /// The writer thread's loop: writes queued blocks and links until stopped and drained.
        void Run();

        /// Writes a translation's folder, and keeps what linkings.json tells of it.
        ///
        /// @param block What it was made of.
        void Write(const DumpedBlock& block);

        /// Writes linkings.json whole, through a temporary file.
        void WriteLinkings() const;

        /// @param block A queued block.
        /// @return The bytes it counts against Backlog.
        static std::size_t GetSize(const DumpedBlock& block) noexcept;

        std::filesystem::path rootFolder; ///< The folder written to.
        /// The writer's: how many translations of each entry it wrote.
        std::unordered_map<guest::Address, std::uint32_t> count;
        std::vector<Written> writtenBlocks; ///< The writer's: what it wrote.
        /// The writer's: writtenBlocks' indexes by CodeStart.
        std::map<std::uintptr_t, std::size_t> byCode;
        /// The writer's: writtenBlocks' indexes by HostStart.
        std::unordered_map<std::uintptr_t, std::size_t> byHostStart;
        std::vector<DumpedLink> linked; ///< The writer's: the links made.
        /// Guards the queue and what follows it.
        std::mutex mutex;
        /// Wakes the writer when something is queued or it is to stop.
        std::condition_variable ready;
        std::deque<DumpedBlock> queue;       ///< Blocks waiting to be written.
        std::vector<DumpedLink> queuedLinks; ///< Links waiting to be written.
        /// The bytes queued, as GetSize counts them.
        std::size_t queued = 0;
        /// Blocks dropped since dropped.txt was last written.
        std::uint64_t droppedCount = 0;
        /// Set when the writer is to drain and stop.
        bool writerStopping = false;
        std::jthread writer; ///< The writer thread.
    };
}

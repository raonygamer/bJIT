#pragma once

#include "bil/Block.hpp"
#include "translate/CodeCache.hpp"

#include <bjit/Memory.hpp>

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

namespace bjit
{
    // A guest instruction as it was translated: its bytes, read when it was.
    struct DumpedInstruction
    {
        bjit::Address Address = 0;
        std::uint8_t Length = 0;
        std::array<std::uint8_t, 15> Bytes{};
    };

    // bIL a block's instructions were lifted to, as lifted and after Magnum's passes.
    struct DumpedSegment
    {
        bil::Block Lifted;
        bil::Block Optimized;
    };

    // A lowered block as one of the lowering's stages left it, in lower::Printer's text.
    struct DumpedStage
    {
        std::string Name;
        std::string Text;
    };

    // What one translation was made of: the guest's instructions, the bIL, the block after
    // each of the lowering's stages where it was lowered, and the host code as it was
    // placed, before links patched its exits.
    struct DumpedBlock
    {
        Address Entry = 0;
        // Where the host code starts, its indirect entry included, and where the block is
        // entered directly.
        std::uintptr_t CodeStart = 0;
        std::uintptr_t HostStart = 0;
        std::vector<std::uint8_t> Code;
        // As TranslatedBlock has them.
        std::vector<std::pair<std::uint32_t, Address>> Instructions;
        std::vector<CodeSpan> Spans;
        std::vector<DumpedInstruction> Guest;
        std::vector<DumpedSegment> Segments;
        std::vector<DumpedStage> Stages;
        // Run by the interpreter, without host code; or translated again for Magnum.
        bool Interpreted = false;
        bool Again = false;
    };

    // An exit of one translated block linked to another's code, or left to the dispatcher
    // where the jump could not reach it: the host address of its jump, and the code it leads
    // to.
    struct DumpedLink
    {
        std::uintptr_t Jump = 0;
        Address Target = 0;
        std::uintptr_t TargetHostStart = 0;
        bool Linked = false;
    };

    // Writes translations to a folder as they are made, each in a folder of its own named
    // after its entry (0x00011370, and 0x00011370.2 for its next translation): source.asm,
    // the guest's code; lifted.bil and optimized.bil, its bIL before and after Magnum's
    // passes, where it was lifted; a file for each of the lowering's stages that changed
    // the block, named after it (cover.lowered), where it was lowered; and target.asm, the
    // host's code, where it has some. Each instruction names its lines in the other files
    // but the stages' (file:line). A translation another
    // thread made first is written too, though never run. linkings.json lists every
    // translation, the guest addresses its code exits to, and the exits linked to other
    // translations as the guest ran; it is written again a second at most after it changes.
    //
    // Translation threads never wait for it: submit queues what a block was made of, and a
    // thread of its own formats and writes it. Past Backlog bytes queued, blocks are left out,
    // and their count written to dropped.txt.
    class TranslationDump
    {
    public:
        static constexpr std::size_t Backlog = std::size_t{ 256 } << 20;

        TranslationDump() = default;
        TranslationDump(const TranslationDump&) = delete;
        TranslationDump& operator=(const TranslationDump&) = delete;
        // Writes what is queued, then stops.
        ~TranslationDump();

        // Starts writing to folder, made if missing, removing the block folders of earlier
        // dumps; false where it cannot be written. Once only.
        bool open(const std::filesystem::path& folder);

        void submit(DumpedBlock block);
        void submit(const DumpedLink& link);

    private:
        struct FileCloser
        {
            void operator()(std::FILE* file) const noexcept
            {
                std::fclose(file);
            }
        };

        using File = std::unique_ptr<std::FILE, FileCloser>;

        // What the writer keeps of a translation for linkings.json.
        struct Written
        {
            Address Entry = 0;
            std::string Folder;
            std::uintptr_t CodeStart = 0;
            std::size_t CodeSize = 0;
            std::uintptr_t HostStart = 0;
            std::vector<std::pair<std::uint32_t, Address>> Instructions;
            std::vector<Address> Exits;
            bool Interpreted = false;
        };

        void run();
        void write(const DumpedBlock& block);
        void writeLinkings() const;
        static std::size_t sizeOf(const DumpedBlock& block) noexcept;

        std::filesystem::path m_Folder;
        // The writer's: how many translations of each entry it wrote, what it wrote, by
        // where their code starts and where they are entered, and the links made.
        std::unordered_map<Address, std::uint32_t> m_Count;
        std::vector<Written> m_Written;
        std::map<std::uintptr_t, std::size_t> m_ByCode;
        std::unordered_map<std::uintptr_t, std::size_t> m_ByHostStart;
        std::vector<DumpedLink> m_Linked;
        std::mutex m_Mutex;
        std::condition_variable m_Ready;
        std::deque<DumpedBlock> m_Queue;
        std::vector<DumpedLink> m_Links;
        std::size_t m_Queued = 0;
        std::uint64_t m_Dropped = 0;
        bool m_Stopping = false;
        std::jthread m_Writer;
    };
}

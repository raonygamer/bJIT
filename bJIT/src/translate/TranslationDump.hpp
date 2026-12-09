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
#include <memory>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace bjit
{
    // A title instruction as it was translated: its bytes, read when it was.
    struct DumpedInstruction
    {
        bjit::Address Address = 0;
        std::uint8_t Length = 0;
        std::array<std::uint8_t, 15> Bytes{};
    };

    // bIL a block's instructions were lowered from, after Magnum's passes, and the
    // instructions among them that got the generic lowering.
    struct DumpedSegment
    {
        bil::Block Code;
        std::vector<Address> GenericLowering;
    };

    // What one translation was made of: the title's instructions, the bIL, and the host code
    // as it was placed, before links patched its exits.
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
        std::vector<DumpedInstruction> Title;
        std::vector<DumpedSegment> Segments;
        // Run by the interpreter, without host code; or translated again for Magnum.
        bool Interpreted = false;
        bool Again = false;
    };

    // Writes translations to a folder as they are made, in three files whose blocks have the
    // same heading and whose instructions name each other's lines (file:line): i386.asm, the
    // title's code; bil.txt, the bIL lowered; and the host's code, amd64.asm or aarch64.asm.
    // A translation another thread made first is written too, though never run.
    //
    // Translation threads never wait for it: submit queues what a block was made of, and a
    // thread of its own formats and writes it. Past Backlog bytes queued, blocks are left out,
    // and their count written where they would have been.
    class TranslationDump
    {
    public:
        static constexpr std::size_t Backlog = std::size_t{ 256 } << 20;

        TranslationDump() = default;
        TranslationDump(const TranslationDump&) = delete;
        TranslationDump& operator=(const TranslationDump&) = delete;
        // Writes what is queued, then stops.
        ~TranslationDump();

        // Starts writing to folder, made if missing, replacing earlier dumps; false where its
        // files cannot be written. Once only.
        bool open(const std::filesystem::path& folder);

        void submit(DumpedBlock block);

    private:
        struct FileCloser
        {
            void operator()(std::FILE* file) const noexcept
            {
                std::fclose(file);
            }
        };

        using File = std::unique_ptr<std::FILE, FileCloser>;

        // Where a file's next line is, counted from 1.
        struct Output
        {
            File Stream;
            std::uint64_t Line = 1;
        };

        void run();
        void write(const DumpedBlock& block);
        static std::size_t sizeOf(const DumpedBlock& block) noexcept;

        Output m_Title;
        Output m_IL;
        Output m_Host;
        std::mutex m_Mutex;
        std::condition_variable m_Ready;
        std::deque<DumpedBlock> m_Queue;
        std::size_t m_Queued = 0;
        std::uint64_t m_Dropped = 0;
        bool m_Stopping = false;
        std::jthread m_Writer;
    };
}

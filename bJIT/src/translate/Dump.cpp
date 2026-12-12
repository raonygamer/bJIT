#include "translate/Dump.hpp"

#include "support/ThreadName.hpp"

#include <Zydis/Zydis.h>

#include <algorithm>
#include <chrono>
#include <format>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>

namespace bjit::translate
{
    namespace
    {
        constexpr std::string_view SourceFile = "source.asm";      ///< A translation's guest code.
        constexpr std::string_view TargetFile = "target.asm";      ///< A translation's host code.
        constexpr std::string_view GuestFile = "guest.asm";        ///< The guest's own code, where Magnum T1 changed it.
        constexpr std::string_view LinkingsFile = "linkings.json"; ///< The translations and their links.
        constexpr std::string_view DroppedFile = "dropped.txt";    ///< How many blocks were left out.
#if defined(__x86_64__) || defined(_M_X64)
        /// Whether the host code can be disassembled with Zydis: only where the host is x86-64.
        constexpr bool TargetDecodes = true;
#else
        /// Whether the host code can be disassembled with Zydis: only where the host is x86-64.
        constexpr bool TargetDecodes = false;
#endif
        /// How long linkings.json may lag behind what changed.
        constexpr auto LinkingsInterval = std::chrono::seconds(1);

        /// The names of CodePart's values in target.asm, by value.
        constexpr std::string_view PartNameTable[] = { "write marks", "lookup", "return check", "rule" };

        /// A file's lines, and the line of each guest instruction in them, counted from 0.
        struct Lines
        {
            std::string_view Name;                                  ///< The file's name.
            std::vector<std::string> Text;                          ///< Its lines.
            std::vector<std::pair<guest::Address, std::size_t>> At; ///< Each instruction's line.

            /// Records that the next line is the instruction's.
            ///
            /// @param address The instruction's guest address.
            void Mark(guest::Address address)
            {
                At.emplace_back(address, Text.size());
            }

            /// @param address An instruction's guest address.
            /// @return The instruction's line, or nothing where it has none.
            std::optional<std::size_t> GetLine(guest::Address address) const
            {
                const auto found = std::ranges::find(At, address, &std::pair<guest::Address, std::size_t>::first);
                return found == At.end() ? std::nullopt : std::optional<std::size_t>(found->second);
            }
        };

        /// Formats bytes in hexadecimal, each followed by a space.
        ///
        /// @param bytes The bytes.
        /// @param width How many bytes' room to pad the text to.
        /// @return The text.
        std::string Hex(std::span<const std::uint8_t> bytes, std::size_t width)
        {
            std::string text;
            for (const std::uint8_t byte : bytes)
            {
                text += std::format("{:02X} ", byte);
            }
            text.resize(std::max(text.size(), width * 3), ' ');
            return text;
        }

        /// The guest addresses a block's last instruction goes on to: its branch's target,
        /// and the next instruction unless it always branches.
        ///
        /// @param decoder Decodes guest code.
        /// @param last The block's last instruction.
        /// @return The addresses; empty where it cannot be decoded.
        std::vector<guest::Address> GetExits(const ZydisDecoder& decoder, const DumpedInstruction& last)
        {
            ZydisDecodedInstruction decoded;
            ZydisDecodedOperand operands[ZYDIS_MAX_OPERAND_COUNT];
            const guest::Address next = last.Address + last.Length;
            if (!ZYAN_SUCCESS(ZydisDecoderDecodeFull(&decoder, last.Bytes.data(), last.Length, &decoded, operands)))
            {
                return {};
            }
            std::vector<guest::Address> exits;
            const ZydisInstructionCategory category = decoded.meta.category;
            const bool branches = category == ZYDIS_CATEGORY_UNCOND_BR || category == ZYDIS_CATEGORY_COND_BR || category == ZYDIS_CATEGORY_CALL;
            if (branches && decoded.operand_count_visible > 0 && operands[0].type == ZYDIS_OPERAND_TYPE_IMMEDIATE && operands[0].imm.is_relative)
            {
                ZyanU64 target = 0;
                if (ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(&decoded, &operands[0], last.Address, &target)))
                {
                    exits.push_back(static_cast<guest::Address>(target));
                }
            }
            if (category != ZYDIS_CATEGORY_UNCOND_BR && category != ZYDIS_CATEGORY_RET)
            {
                exits.push_back(next);
            }
            return exits;
        }

        /// @param entry A translation's entry.
        /// @param translation Which translation of @p entry it is, counted from 1.
        /// @return The name of its folder: the entry, with .2 and on after the first.
        std::string GetFolderName(guest::Address entry, std::uint32_t translation)
        {
            return translation == 1 ? std::format("0x{:08X}", entry) : std::format("0x{:08X}.{}", entry, translation);
        }
    }

    Dump::~Dump()
    {
        {
            std::scoped_lock lock(mutex);
            writerStopping = true;
        }
        ready.notify_all();
        if (writer.joinable())
        {
            writer.join();
        }
    }

    bool Dump::Open(const std::filesystem::path& folder)
    {
        if (writer.joinable())
        {
            return false;
        }
        std::error_code error;
        std::filesystem::create_directories(folder, error);
        if (!std::filesystem::is_directory(folder, error))
        {
            return false;
        }
        // An earlier dump's blocks, which this one's would mix with.
        for (const std::filesystem::directory_entry& entry : std::filesystem::directory_iterator(folder, error))
        {
            const std::string name = entry.path().filename().string();
            if ((entry.is_directory(error) && name.starts_with("0x")) || name == LinkingsFile || name == DroppedFile)
            {
                std::filesystem::remove_all(entry.path(), error);
            }
        }
        rootFolder = folder;
        writer = std::jthread([this]
        {
            nameThisThread("bJIT dump");
            Run();
        });
        return true;
    }

    void Dump::Submit(DumpedBlock block)
    {
        const std::size_t size = GetSize(block);
        {
            std::scoped_lock lock(mutex);
            if (queued + size > Backlog)
            {
                droppedCount++;
                return;
            }
            queued += size;
            queue.push_back(std::move(block));
        }
        ready.notify_one();
    }

    void Dump::Submit(const DumpedLink& link)
    {
        {
            std::scoped_lock lock(mutex);
            queuedLinks.push_back(link);
        }
        ready.notify_one();
    }

    std::size_t Dump::GetSize(const DumpedBlock& block) noexcept
    {
        return sizeof(DumpedBlock) + block.Code.size() + block.Instructions.size() * sizeof(block.Instructions[0]) + block.Spans.size() * sizeof(CodeSpan) + (block.Guest.size() + block.BeforeT1.size()) * sizeof(DumpedInstruction);
    }

    void Dump::Run()
    {
        bool changed = false;
        auto written = std::chrono::steady_clock::now();
        for (;;)
        {
            std::optional<DumpedBlock> block;
            std::vector<DumpedLink> links;
            std::uint64_t dropped = 0;
            bool stopping = false;
            {
                std::unique_lock lock(mutex);
                const auto pending = [this]
                {
                    return !queue.empty() || !queuedLinks.empty() || writerStopping;
                };
                if (changed)
                {
                    ready.wait_until(lock, written + LinkingsInterval, pending);
                }
                else
                {
                    ready.wait(lock, pending);
                }
                if (!queue.empty())
                {
                    block = std::move(queue.front());
                    queue.pop_front();
                    queued -= GetSize(*block);
                }
                links.swap(queuedLinks);
                dropped = std::exchange(droppedCount, 0);
                stopping = writerStopping && queue.empty() && queuedLinks.empty();
            }
            if (dropped != 0)
            {
                std::FILE* file = std::fopen((rootFolder / DroppedFile).string().c_str(), "a");
                if (file)
                {
                    std::fprintf(file, "dropped %llu blocks: backlog full\n", static_cast<unsigned long long>(dropped));
                    std::fclose(file);
                }
            }
            if (block)
            {
                Write(*block);
                changed = true;
            }
            if (!links.empty())
            {
                linked.insert(linked.end(), links.begin(), links.end());
                changed = true;
            }
            const auto now = std::chrono::steady_clock::now();
            if (changed && (stopping || now - written >= LinkingsInterval))
            {
                WriteLinkings();
                changed = false;
                written = now;
            }
            if (stopping)
            {
                return;
            }
        }
    }

    void Dump::Write(const DumpedBlock& block)
    {
        const std::uint32_t translation = ++count[block.Entry];
        const std::string folder = GetFolderName(block.Entry, translation);
        const std::filesystem::path path = rootFolder / folder;
        std::error_code error;
        std::filesystem::create_directories(path, error);

        // The guest's instructions as translated, after Magnum T1, and its own where T1
        // changed them.
        ZydisDecoder decoder;
        ZydisDecoderInit(&decoder, ZYDIS_MACHINE_MODE_LEGACY_32, ZYDIS_STACK_WIDTH_32);
        ZydisFormatter formatter;
        ZydisFormatterInit(&formatter, ZYDIS_FORMATTER_STYLE_INTEL);
        const auto list = [&](std::span<const DumpedInstruction> instructions, Lines& lines)
        {
            for (const DumpedInstruction& instruction : instructions)
            {
                ZydisDecodedInstruction decoded;
                ZydisDecodedOperand operands[ZYDIS_MAX_OPERAND_COUNT];
                char text[256] = "(undecodable)";
                if (ZYAN_SUCCESS(ZydisDecoderDecodeFull(&decoder, instruction.Bytes.data(), instruction.Length, &decoded, operands)))
                {
                    ZydisFormatterFormatInstruction(&formatter, &decoded, operands, decoded.operand_count_visible, text, sizeof(text), instruction.Address, nullptr);
                }
                lines.Mark(instruction.Address);
                lines.Text.push_back(std::format("0x{:08X}  {} {}{}", instruction.Address, Hex(std::span(instruction.Bytes).first(instruction.Length), 8), text, instruction.Rewritten ? "  ; Magnum T1" : ""));
            }
        };
        Lines source{ .Name = SourceFile, .Text = {}, .At = {} };
        list(block.Guest, source);
        Lines guest{ .Name = GuestFile, .Text = {}, .At = {} };
        list(block.BeforeT1, guest);

        // The host's code, each instruction's after a line naming its address, and the parts
        // of it that are not its own work after lines naming them.
        Lines target{ .Name = TargetFile, .Text = {}, .At = {} };
        const std::int64_t entryOffset = static_cast<std::int64_t>(block.HostStart - block.CodeStart);
        if (entryOffset > 0)
        {
            target.Text.emplace_back("; indirect entry");
        }
        auto instruction = block.Instructions.begin();
        auto span = block.Spans.begin();
        const auto annotate = [&](std::int64_t offset)
        {
            for (; instruction != block.Instructions.end() && static_cast<std::int64_t>(instruction->first) <= offset; ++instruction)
            {
                target.Mark(instruction->second);
                target.Text.push_back(std::format("; 0x{:08X}", instruction->second));
            }
            for (; span != block.Spans.end() && static_cast<std::int64_t>(span->Start) <= offset; ++span)
            {
                target.Text.push_back(std::format(";   {} to +{:#x}", PartNameTable[static_cast<std::size_t>(span->Part)], span->End));
            }
        };
        if constexpr (TargetDecodes)
        {
            ZydisDecoder hostDecoder;
            ZydisDecoderInit(&hostDecoder, ZYDIS_MACHINE_MODE_LONG_64, ZYDIS_STACK_WIDTH_64);
            for (std::size_t at = 0; at < block.Code.size();)
            {
                const std::int64_t offset = static_cast<std::int64_t>(at) - entryOffset;
                if (offset >= 0)
                {
                    annotate(offset);
                }
                ZydisDecodedInstruction decoded;
                ZydisDecodedOperand operands[ZYDIS_MAX_OPERAND_COUNT];
                char text[256] = "(undecodable)";
                std::size_t length = 1;
                if (ZYAN_SUCCESS(ZydisDecoderDecodeFull(&hostDecoder, block.Code.data() + at, block.Code.size() - at, &decoded, operands)))
                {
                    ZydisFormatterFormatInstruction(&formatter, &decoded, operands, decoded.operand_count_visible, text, sizeof(text), block.CodeStart + at, nullptr);
                    length = decoded.length;
                }
                target.Text.push_back(std::format("  {:#x}  {:<+6x} {}", block.CodeStart + at, offset, text));
                at += length;
            }
        }
        else
        {
            for (std::size_t at = 0; at + 4 <= block.Code.size(); at += 4)
            {
                const std::int64_t offset = static_cast<std::int64_t>(at) - entryOffset;
                if (offset >= 0)
                {
                    annotate(offset);
                }
                target.Text.push_back(std::format("  {:#x}  {}", block.CodeStart + at, Hex(std::span(block.Code).subspan(at, 4), 4)));
            }
        }
        annotate(INT64_MAX);

        // Each file's heading on its first line, then its lines, each instruction's with its
        // lines in the others.
        const std::string heading = std::format("; block 0x{:08X}, translation {}, at {:#x}, {} bytes{}", block.Entry, translation, block.HostStart, block.Code.size(), block.Again ? ", again" : "");
        std::vector<const Lines*> files{ &source, &target };
        if (!block.BeforeT1.empty())
        {
            files.push_back(&guest);
        }
        for (const Lines* lines : files)
        {
            std::FILE* file = std::fopen((path / lines->Name).string().c_str(), "w");
            if (!file)
            {
                continue;
            }
            std::fprintf(file, "%s\n", heading.c_str());
            for (std::size_t i = 0; i < lines->Text.size(); i++)
            {
                std::string suffix;
                if (const auto marked = std::ranges::find(lines->At, i, &std::pair<guest::Address, std::size_t>::second); marked != lines->At.end())
                {
                    for (const Lines* other : files)
                    {
                        if (other == lines)
                        {
                            continue;
                        }
                        if (const std::optional<std::size_t> line = other->GetLine(marked->first))
                        {
                            suffix += std::format("  {}:{}", other->Name, *line + 2);
                        }
                    }
                }
                std::fprintf(file, "%s%s\n", lines->Text[i].c_str(), suffix.c_str());
            }
            std::fclose(file);
        }

        // What linkings.json tells of it.
        Written& record = writtenBlocks.emplace_back();
        record.Entry = block.Entry;
        record.Folder = folder;
        record.CodeStart = block.CodeStart;
        record.CodeSize = block.Code.size();
        record.HostStart = block.HostStart;
        record.Instructions = block.Instructions;
        if (!block.Guest.empty())
        {
            record.Exits = GetExits(decoder, block.Guest.back());
        }
        byCode[block.CodeStart] = writtenBlocks.size() - 1;
        byHostStart[block.HostStart] = writtenBlocks.size() - 1;
    }

    void Dump::WriteLinkings() const
    {
        // The translation whose code holds host address code.
        const auto holding = [&](std::uintptr_t code) -> const Written*
        {
            auto found = byCode.upper_bound(code);
            if (found == byCode.begin())
            {
                return nullptr;
            }
            const Written& written = writtenBlocks[(--found)->second];
            return code < written.CodeStart + written.CodeSize ? &written : nullptr;
        };

        std::string text = "{\n  \"translations\": [";
        for (std::size_t i = 0; i < writtenBlocks.size(); i++)
        {
            const Written& written = writtenBlocks[i];
            std::string exits;
            for (const guest::Address exit : written.Exits)
            {
                exits += std::format("{}\"0x{:08X}\"", exits.empty() ? "" : ", ", exit);
            }
            text += std::format("{}\n    {{ \"entry\": \"0x{:08X}\", \"folder\": \"{}\", ", i == 0 ? "" : ",", written.Entry, written.Folder);
            text += std::format("\"host\": \"{:#x}\", \"size\": {}, ", written.HostStart, written.CodeSize);
            text += std::format("\"exits\": [{}] }}", exits);
        }
        text += "\n  ],\n  \"links\": [";
        for (std::size_t i = 0; i < linked.size(); i++)
        {
            const DumpedLink& link = linked[i];
            const Written* from = holding(link.Jump);
            const auto to = byHostStart.find(link.TargetHostStart);
            text += std::format("{}\n    {{ ", i == 0 ? "" : ",");
            if (from)
            {
                // The guest instruction whose code the jump is in.
                guest::Address source = from->Entry;
                for (const auto& [offset, address] : from->Instructions)
                {
                    if (from->HostStart + offset > link.Jump)
                    {
                        break;
                    }
                    source = address;
                }
                text += std::format("\"from\": \"{}\", \"instruction\": \"0x{:08X}\", ", from->Folder, source);
            }
            text += std::format("\"jump\": \"{:#x}\", \"to\": \"{}\", \"target\": \"0x{:08X}\", \"linked\": {} }}", link.Jump, to != byHostStart.end() ? writtenBlocks[to->second].Folder : std::string(), link.Target, link.Linked ? "true" : "false");
        }
        text += "\n  ]\n}\n";

        // Whole or not at all, for whoever reads it while the guest runs.
        const std::filesystem::path path = rootFolder / LinkingsFile;
        std::filesystem::path temporary = path;
        temporary += ".new";
        std::FILE* file = std::fopen(temporary.string().c_str(), "w");
        if (!file)
        {
            return;
        }
        const bool whole = std::fwrite(text.data(), 1, text.size(), file) == text.size();
        std::fclose(file);
        std::error_code error;
        if (whole)
        {
            std::filesystem::rename(temporary, path, error);
        }
    }
}

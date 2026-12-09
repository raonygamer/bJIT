#include "translate/TranslationDump.hpp"

#include "bil/Printer.hpp"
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

namespace bjit
{
    namespace
    {
        constexpr std::string_view SourceFile = "source.asm";
        constexpr std::string_view LiftedFile = "lifted.bil";
        constexpr std::string_view OptimizedFile = "optimized.bil";
        constexpr std::string_view TargetFile = "target.asm";
        constexpr std::string_view StageExtension = ".lowered";
        constexpr std::string_view LinkingsFile = "linkings.json";
        constexpr std::string_view DroppedFile = "dropped.txt";
#if defined(__x86_64__) || defined(_M_X64)
        constexpr bool TargetDecodes = true;
#else
        constexpr bool TargetDecodes = false;
#endif
        // How long linkings.json may lag behind what changed.
        constexpr auto LinkingsInterval = std::chrono::seconds(1);

        constexpr std::string_view PartNameTable[] = { "write marks", "lookup", "return check", "rule" };

        // A file's lines, and the line of each guest instruction in them, counted from 0.
        struct Lines
        {
            std::string_view Name;
            std::vector<std::string> Text;
            std::vector<std::pair<Address, std::size_t>> At;

            void mark(Address address)
            {
                At.emplace_back(address, Text.size());
            }

            std::optional<std::size_t> lineOf(Address address) const
            {
                const auto found = std::ranges::find(At, address, &std::pair<Address, std::size_t>::first);
                return found == At.end() ? std::nullopt : std::optional<std::size_t>(found->second);
            }
        };

        std::string hex(std::span<const std::uint8_t> bytes, std::size_t width)
        {
            std::string text;
            for (const std::uint8_t byte : bytes)
            {
                text += std::format("{:02X} ", byte);
            }
            text.resize(std::max(text.size(), width * 3), ' ');
            return text;
        }

        // bIL's lines, each instruction's operations after a line naming its address.
        void printIL(Lines& lines, const bil::Block& block)
        {
            const std::string printed = bil::print(block);
            for (std::size_t at = 0; at < printed.size();)
            {
                std::size_t end = printed.find('\n', at);
                end = end == std::string::npos ? printed.size() : end;
                const std::string_view line(printed.data() + at, end - at);
                Address address = 0;
                if (const std::size_t marker = line.find("; 0x"); marker != std::string_view::npos && std::sscanf(std::string(line.substr(marker + 2)).c_str(), "%x", &address) == 1)
                {
                    lines.mark(address);
                }
                lines.Text.emplace_back(line);
                at = end + 1;
            }
        }

        // The guest addresses a block's last instruction goes on to: its branch's target,
        // and the next instruction unless it always branches.
        std::vector<Address> exitsOf(const ZydisDecoder& decoder, const DumpedInstruction& last)
        {
            ZydisDecodedInstruction decoded;
            ZydisDecodedOperand operands[ZYDIS_MAX_OPERAND_COUNT];
            const Address next = last.Address + last.Length;
            if (!ZYAN_SUCCESS(ZydisDecoderDecodeFull(&decoder, last.Bytes.data(), last.Length, &decoded, operands)))
            {
                return {};
            }
            std::vector<Address> exits;
            const ZydisInstructionCategory category = decoded.meta.category;
            const bool branches = category == ZYDIS_CATEGORY_UNCOND_BR || category == ZYDIS_CATEGORY_COND_BR || category == ZYDIS_CATEGORY_CALL;
            if (branches && decoded.operand_count_visible > 0 && operands[0].type == ZYDIS_OPERAND_TYPE_IMMEDIATE && operands[0].imm.is_relative)
            {
                ZyanU64 target = 0;
                if (ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(&decoded, &operands[0], last.Address, &target)))
                {
                    exits.push_back(static_cast<Address>(target));
                }
            }
            if (category != ZYDIS_CATEGORY_UNCOND_BR && category != ZYDIS_CATEGORY_RET)
            {
                exits.push_back(next);
            }
            return exits;
        }

        std::string folderName(Address entry, std::uint32_t translation)
        {
            return translation == 1 ? std::format("0x{:08X}", entry) : std::format("0x{:08X}.{}", entry, translation);
        }
    }

    TranslationDump::~TranslationDump()
    {
        {
            std::scoped_lock lock(m_Mutex);
            m_Stopping = true;
        }
        m_Ready.notify_all();
        if (m_Writer.joinable())
        {
            m_Writer.join();
        }
    }

    bool TranslationDump::open(const std::filesystem::path& folder)
    {
        if (m_Writer.joinable())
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
        m_Folder = folder;
        m_Writer = std::jthread([this]
        {
            nameThisThread("bJIT dump");
            run();
        });
        return true;
    }

    void TranslationDump::submit(DumpedBlock block)
    {
        const std::size_t size = sizeOf(block);
        {
            std::scoped_lock lock(m_Mutex);
            if (m_Queued + size > Backlog)
            {
                m_Dropped++;
                return;
            }
            m_Queued += size;
            m_Queue.push_back(std::move(block));
        }
        m_Ready.notify_one();
    }

    void TranslationDump::submit(const DumpedLink& link)
    {
        {
            std::scoped_lock lock(m_Mutex);
            m_Links.push_back(link);
        }
        m_Ready.notify_one();
    }

    std::size_t TranslationDump::sizeOf(const DumpedBlock& block) noexcept
    {
        std::size_t size = sizeof(DumpedBlock) + block.Code.size() + block.Instructions.size() * sizeof(block.Instructions[0]) + block.Spans.size() * sizeof(CodeSpan) + block.Guest.size() * sizeof(DumpedInstruction);
        for (const DumpedSegment& segment : block.Segments)
        {
            size += (segment.Lifted.Operations.size() + segment.Optimized.Operations.size()) * sizeof(bil::Operation);
        }
        for (const DumpedStage& stage : block.Stages)
        {
            size += sizeof(DumpedStage) + stage.Name.size() + stage.Text.size();
        }
        return size;
    }

    void TranslationDump::run()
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
                std::unique_lock lock(m_Mutex);
                const auto pending = [this]
                {
                    return !m_Queue.empty() || !m_Links.empty() || m_Stopping;
                };
                if (changed)
                {
                    m_Ready.wait_until(lock, written + LinkingsInterval, pending);
                }
                else
                {
                    m_Ready.wait(lock, pending);
                }
                if (!m_Queue.empty())
                {
                    block = std::move(m_Queue.front());
                    m_Queue.pop_front();
                    m_Queued -= sizeOf(*block);
                }
                links.swap(m_Links);
                dropped = std::exchange(m_Dropped, 0);
                stopping = m_Stopping && m_Queue.empty() && m_Links.empty();
            }
            if (dropped != 0)
            {
                std::FILE* file = std::fopen((m_Folder / DroppedFile).string().c_str(), "a");
                if (file)
                {
                    std::fprintf(file, "dropped %llu blocks: backlog full\n", static_cast<unsigned long long>(dropped));
                    std::fclose(file);
                }
            }
            if (block)
            {
                write(*block);
                changed = true;
            }
            if (!links.empty())
            {
                m_Linked.insert(m_Linked.end(), links.begin(), links.end());
                changed = true;
            }
            const auto now = std::chrono::steady_clock::now();
            if (changed && (stopping || now - written >= LinkingsInterval))
            {
                writeLinkings();
                changed = false;
                written = now;
            }
            if (stopping)
            {
                return;
            }
        }
    }

    void TranslationDump::write(const DumpedBlock& block)
    {
        const std::uint32_t translation = ++m_Count[block.Entry];
        const std::string folder = folderName(block.Entry, translation);
        const std::filesystem::path path = m_Folder / folder;
        std::error_code error;
        std::filesystem::create_directories(path, error);

        // The guest's instructions.
        Lines source{ .Name = SourceFile, .Text = {}, .At = {} };
        ZydisDecoder decoder;
        ZydisDecoderInit(&decoder, ZYDIS_MACHINE_MODE_LEGACY_32, ZYDIS_STACK_WIDTH_32);
        ZydisFormatter formatter;
        ZydisFormatterInit(&formatter, ZYDIS_FORMATTER_STYLE_INTEL);
        for (const DumpedInstruction& instruction : block.Guest)
        {
            ZydisDecodedInstruction decoded;
            ZydisDecodedOperand operands[ZYDIS_MAX_OPERAND_COUNT];
            char text[256] = "(undecodable)";
            if (ZYAN_SUCCESS(ZydisDecoderDecodeFull(&decoder, instruction.Bytes.data(), instruction.Length, &decoded, operands)))
            {
                ZydisFormatterFormatInstruction(&formatter, &decoded, operands, decoded.operand_count_visible, text, sizeof(text), instruction.Address, nullptr);
            }
            source.mark(instruction.Address);
            source.Text.push_back(std::format("0x{:08X}  {} {}", instruction.Address, hex(std::span(instruction.Bytes).first(instruction.Length), 8), text));
        }

        // The bIL, before and after Magnum's passes.
        Lines lifted{ .Name = LiftedFile, .Text = {}, .At = {} };
        Lines optimized{ .Name = OptimizedFile, .Text = {}, .At = {} };
        for (const DumpedSegment& segment : block.Segments)
        {
            printIL(lifted, segment.Lifted);
            printIL(optimized, segment.Optimized);
        }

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
                target.mark(instruction->second);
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
                target.Text.push_back(std::format("  {:#x}  {}", block.CodeStart + at, hex(std::span(block.Code).subspan(at, 4), 4)));
            }
        }
        annotate(INT64_MAX);

        // Each file's heading on its first line, then its lines, each instruction's with its
        // lines in the others.
        const std::string heading = std::format("; block 0x{:08X}, translation {}{}{}", block.Entry, translation, block.Interpreted ? ", interpreted" : std::format(", at {:#x}, {} bytes", block.HostStart, block.Code.size()), block.Again ? ", again" : "");
        std::vector<const Lines*> files{ &source };
        if (!block.Segments.empty())
        {
            files.push_back(&lifted);
            files.push_back(&optimized);
        }
        if (!block.Interpreted)
        {
            files.push_back(&target);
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
                if (const auto marked = std::ranges::find(lines->At, i, &std::pair<Address, std::size_t>::second); marked != lines->At.end())
                {
                    for (const Lines* other : files)
                    {
                        if (other == lines)
                        {
                            continue;
                        }
                        if (const std::optional<std::size_t> line = other->lineOf(marked->first))
                        {
                            suffix += std::format("  {}:{}", other->Name, *line + 2);
                        }
                    }
                }
                std::fprintf(file, "%s%s\n", lines->Text[i].c_str(), suffix.c_str());
            }
            std::fclose(file);
        }
        // The block after each of the lowering's stages, as the stage's printer wrote it.
        for (const DumpedStage& stage : block.Stages)
        {
            std::FILE* file = std::fopen((path / (stage.Name + std::string(StageExtension))).string().c_str(), "w");
            if (!file)
            {
                continue;
            }
            std::fprintf(file, "%s\n%s", heading.c_str(), stage.Text.c_str());
            std::fclose(file);
        }

        // What linkings.json tells of it.
        Written& record = m_Written.emplace_back();
        record.Entry = block.Entry;
        record.Folder = folder;
        record.CodeStart = block.CodeStart;
        record.CodeSize = block.Code.size();
        record.HostStart = block.HostStart;
        record.Instructions = block.Instructions;
        record.Interpreted = block.Interpreted;
        if (!block.Guest.empty())
        {
            record.Exits = exitsOf(decoder, block.Guest.back());
        }
        if (!block.Interpreted)
        {
            m_ByCode[block.CodeStart] = m_Written.size() - 1;
            m_ByHostStart[block.HostStart] = m_Written.size() - 1;
        }
    }

    void TranslationDump::writeLinkings() const
    {
        // The translation whose code holds host address code.
        const auto holding = [&](std::uintptr_t code) -> const Written*
        {
            auto found = m_ByCode.upper_bound(code);
            if (found == m_ByCode.begin())
            {
                return nullptr;
            }
            const Written& written = m_Written[(--found)->second];
            return code < written.CodeStart + written.CodeSize ? &written : nullptr;
        };

        std::string text = "{\n  \"translations\": [";
        for (std::size_t i = 0; i < m_Written.size(); i++)
        {
            const Written& written = m_Written[i];
            std::string exits;
            for (const Address exit : written.Exits)
            {
                exits += std::format("{}\"0x{:08X}\"", exits.empty() ? "" : ", ", exit);
            }
            text += std::format("{}\n    {{ \"entry\": \"0x{:08X}\", \"folder\": \"{}\", ", i == 0 ? "" : ",", written.Entry, written.Folder);
            text += written.Interpreted ? std::string("\"interpreted\": true, ") : std::format("\"host\": \"{:#x}\", \"size\": {}, ", written.HostStart, written.CodeSize);
            text += std::format("\"exits\": [{}] }}", exits);
        }
        text += "\n  ],\n  \"links\": [";
        for (std::size_t i = 0; i < m_Linked.size(); i++)
        {
            const DumpedLink& link = m_Linked[i];
            const Written* from = holding(link.Jump);
            const auto to = m_ByHostStart.find(link.TargetHostStart);
            text += std::format("{}\n    {{ ", i == 0 ? "" : ",");
            if (from)
            {
                // The guest instruction whose code the jump is in.
                Address source = from->Entry;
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
            text += std::format("\"jump\": \"{:#x}\", \"to\": \"{}\", \"target\": \"0x{:08X}\", \"linked\": {} }}", link.Jump, to != m_ByHostStart.end() ? m_Written[to->second].Folder : std::string(), link.Target, link.Linked ? "true" : "false");
        }
        text += "\n  ]\n}\n";

        // Whole or not at all, for whoever reads it while the guest runs.
        const std::filesystem::path path = m_Folder / LinkingsFile;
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

#include "translate/TranslationDump.hpp"

#include "bil/Printer.hpp"
#include "support/ThreadName.hpp"

#include <Zydis/Zydis.h>

#include <algorithm>
#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>

namespace bjit
{
    namespace
    {
#if defined(__x86_64__) || defined(_M_X64)
        constexpr std::string_view HostFile = "amd64.asm";
        constexpr bool HostDecodes = true;
#else
        constexpr std::string_view HostFile = "aarch64.asm";
        constexpr bool HostDecodes = false;
#endif
        constexpr std::string_view TitleFile = "i386.asm";
        constexpr std::string_view ILFile = "bil.txt";

        constexpr std::string_view PartNameTable[] = { "write marks", "lookup", "return check", "rule" };

        // A file's lines for one block, and the line of each title instruction in them.
        struct Lines
        {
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

        // An instruction's links to the other two files, where it is in them.
        std::string links(Address address, std::string_view firstName, const Lines& first, std::uint64_t firstBase, std::string_view secondName, const Lines& second, std::uint64_t secondBase)
        {
            std::string text;
            if (const std::optional<std::size_t> line = first.lineOf(address))
            {
                text += std::format("  {}:{}", firstName, firstBase + *line);
            }
            if (const std::optional<std::size_t> line = second.lineOf(address))
            {
                text += std::format("  {}:{}", secondName, secondBase + *line);
            }
            return text;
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
        std::error_code error;
        std::filesystem::create_directories(folder, error);
        const auto openFile = [&](std::string_view name)
        {
            return File(std::fopen((folder / name).string().c_str(), "w"));
        };
        File title = openFile(TitleFile);
        File il = openFile(ILFile);
        File host = openFile(HostFile);
        if (!title || !il || !host || m_Writer.joinable())
        {
            return false;
        }
        m_Title.Stream = std::move(title);
        m_IL.Stream = std::move(il);
        m_Host.Stream = std::move(host);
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

    std::size_t TranslationDump::sizeOf(const DumpedBlock& block) noexcept
    {
        std::size_t size = sizeof(DumpedBlock) + block.Code.size() + block.Instructions.size() * sizeof(block.Instructions[0]) + block.Spans.size() * sizeof(CodeSpan) + block.Title.size() * sizeof(DumpedInstruction);
        for (const DumpedSegment& segment : block.Segments)
        {
            size += segment.Code.Ops.size() * sizeof(bil::Op) + segment.GenericLowering.size() * sizeof(Address);
        }
        return size;
    }

    void TranslationDump::run()
    {
        for (;;)
        {
            DumpedBlock block;
            std::uint64_t dropped = 0;
            {
                std::unique_lock lock(m_Mutex);
                if (m_Queue.empty())
                {
                    // Read while the title still runs.
                    std::fflush(m_Title.Stream.get());
                    std::fflush(m_IL.Stream.get());
                    std::fflush(m_Host.Stream.get());
                }
                m_Ready.wait(lock, [this]
                {
                    return !m_Queue.empty() || m_Stopping;
                });
                if (m_Queue.empty())
                {
                    return;
                }
                block = std::move(m_Queue.front());
                m_Queue.pop_front();
                m_Queued -= sizeOf(block);
                dropped = std::exchange(m_Dropped, 0);
            }
            if (dropped != 0)
            {
                for (Output* output : { &m_Title, &m_IL, &m_Host })
                {
                    std::fprintf(output->Stream.get(), "dropped %llu blocks: backlog full\n\n", static_cast<unsigned long long>(dropped));
                    output->Line += 2;
                }
            }
            write(block);
        }
    }

    void TranslationDump::write(const DumpedBlock& block)
    {
        const auto generic = [&](Address address)
        {
            return std::ranges::any_of(block.Segments, [&](const DumpedSegment& segment)
            {
                return std::ranges::find(segment.GenericLowering, address) != segment.GenericLowering.end();
            });
        };

        // The title's instructions.
        Lines title;
        ZydisDecoder decoder;
        ZydisDecoderInit(&decoder, ZYDIS_MACHINE_MODE_LEGACY_32, ZYDIS_STACK_WIDTH_32);
        ZydisFormatter formatter;
        ZydisFormatterInit(&formatter, ZYDIS_FORMATTER_STYLE_INTEL);
        for (const DumpedInstruction& instruction : block.Title)
        {
            ZydisDecodedInstruction decoded;
            ZydisDecodedOperand operands[ZYDIS_MAX_OPERAND_COUNT];
            char text[256] = "(undecodable)";
            if (ZYAN_SUCCESS(ZydisDecoderDecodeFull(&decoder, instruction.Bytes.data(), instruction.Length, &decoded, operands)))
            {
                ZydisFormatterFormatInstruction(&formatter, &decoded, operands, decoded.operand_count_visible, text, sizeof(text), instruction.Address, nullptr);
            }
            title.mark(instruction.Address);
            title.Text.push_back(std::format("0x{:08X}  {} {}{}", instruction.Address, hex(std::span(instruction.Bytes).first(instruction.Length), 8), text, generic(instruction.Address) ? "  ; generic lowering" : ""));
        }

        // The bIL, each instruction's ops after a line naming its address.
        Lines il;
        for (const DumpedSegment& segment : block.Segments)
        {
            const std::string printed = bil::print(segment.Code);
            for (std::size_t at = 0; at < printed.size();)
            {
                std::size_t end = printed.find('\n', at);
                end = end == std::string::npos ? printed.size() : end;
                const std::string_view line(printed.data() + at, end - at);
                Address address = 0;
                if (const std::size_t marker = line.find("; 0x"); marker != std::string_view::npos && std::sscanf(std::string(line.substr(marker + 2)).c_str(), "%x", &address) == 1)
                {
                    il.mark(address);
                }
                il.Text.emplace_back(line);
                at = end + 1;
            }
        }

        // The host's code, each instruction's after a line naming its address, and the parts
        // of it that are not its own work after lines naming them.
        Lines host;
        const std::int64_t entryOffset = static_cast<std::int64_t>(block.HostStart - block.CodeStart);
        if (entryOffset > 0)
        {
            host.Text.emplace_back("; indirect entry");
        }
        auto instruction = block.Instructions.begin();
        auto span = block.Spans.begin();
        const auto annotate = [&](std::int64_t offset)
        {
            for (; instruction != block.Instructions.end() && static_cast<std::int64_t>(instruction->first) <= offset; ++instruction)
            {
                host.mark(instruction->second);
                host.Text.push_back(std::format("; 0x{:08X}", instruction->second));
            }
            for (; span != block.Spans.end() && static_cast<std::int64_t>(span->Start) <= offset; ++span)
            {
                host.Text.push_back(std::format(";   {} to +{:#x}", PartNameTable[static_cast<std::size_t>(span->Part)], span->End));
            }
        };
        if constexpr (HostDecodes)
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
                host.Text.push_back(std::format("  {:#x}  {:<+6x} {}", block.CodeStart + at, offset, text));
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
                host.Text.push_back(std::format("  {:#x}  {}", block.CodeStart + at, hex(std::span(block.Code).subspan(at, 4), 4)));
            }
        }
        annotate(INT64_MAX);

        // Each file's heading, the same in all three, then its lines with their links.
        const std::uint64_t titleBase = m_Title.Line + 1;
        const std::uint64_t ilBase = m_IL.Line + 1;
        const std::uint64_t hostBase = m_Host.Line + 1;
        const std::string heading = std::format("block 0x{:08X}{}{}  {}:{}  {}:{}  {}:{}", block.Entry, block.Interpreted ? " interpreted" : std::format(" at {:#x}, {} bytes", block.HostStart, block.Code.size()), block.Again ? " again" : "", TitleFile, m_Title.Line, ILFile, m_IL.Line, HostFile, m_Host.Line);
        const auto emit = [&](Output& output, const Lines& lines, const auto& linked)
        {
            std::fprintf(output.Stream.get(), "%s\n", heading.c_str());
            for (std::size_t i = 0; i < lines.Text.size(); i++)
            {
                const auto marked = std::ranges::find(lines.At, i, &std::pair<Address, std::size_t>::second);
                const std::string suffix = marked == lines.At.end() ? std::string() : linked(marked->first);
                std::fprintf(output.Stream.get(), "%s%s\n", lines.Text[i].c_str(), suffix.c_str());
            }
            std::fputc('\n', output.Stream.get());
            output.Line += lines.Text.size() + 2;
        };
        emit(m_Title, title, [&](Address address)
        {
            return links(address, ILFile, il, ilBase, HostFile, host, hostBase);
        });
        emit(m_IL, il, [&](Address address)
        {
            return links(address, TitleFile, title, titleBase, HostFile, host, hostBase);
        });
        emit(m_Host, host, [&](Address address)
        {
            return links(address, TitleFile, title, titleBase, ILFile, il, ilBase);
        });
    }
}

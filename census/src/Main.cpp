// bJITCensus: surveys every block of a title's code it can reach, lowered and translated
// directly, and writes tables of what the lowering makes of it, ranked by weight: the
// samples a profile has in each block where one is given, one a block otherwise.

#include <bjit/Recompiler.hpp>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <exception>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <ostream>
#include <print>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace
{
    struct Options
    {
        std::filesystem::path Image;
        std::filesystem::path Out = "census";
        std::vector<std::filesystem::path> Entries;
        std::optional<std::filesystem::path> Weights;
        bjit::LoweringOptimizations Without = 0;
        std::size_t Limit = 0;
        // The entries of the guest's x87 stack the host's holds as each block is entered.
        std::uint8_t Depth = 0;
        // Blocks to write whole, besides the heaviest.
        std::vector<bjit::Address> Shown;
        // Where the shown blocks' translations are dumped, stage by stage.
        std::optional<std::filesystem::path> Dump;
    };

    // Each guest address a line names as guest_XXXXXXXX or 0xXXXXXXXX, with the
    // percentage before it where weighted.
    struct Named
    {
        bjit::Address At;
        double Weight;
    };

    std::optional<bjit::Address> hexAt(std::string_view text)
    {
        std::uint32_t value = 0;
        const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value, 16);
        if (error != std::errc() || end == text.data())
        {
            return std::nullopt;
        }
        return value;
    }

    std::vector<Named> readNamed(const std::filesystem::path& path, bool weighted)
    {
        std::vector<Named> found;
        std::ifstream file(path);
        std::string line;
        while (std::getline(file, line))
        {
            std::optional<bjit::Address> at;
            if (const std::size_t guest = line.find("guest_"); guest != std::string::npos)
            {
                at = hexAt(std::string_view(line).substr(guest + 6, 8));
            }
            else if (!weighted)
            {
                if (const std::size_t hex = line.find("0x"); hex != std::string::npos)
                {
                    at = hexAt(std::string_view(line).substr(hex + 2));
                }
            }
            if (!at)
            {
                continue;
            }
            double weight = 1.0;
            if (weighted)
            {
                const std::size_t percent = line.find('%');
                if (percent == std::string::npos)
                {
                    continue;
                }
                std::size_t start = line.find_first_not_of(' ');
                weight = std::strtod(line.c_str() + start, nullptr);
            }
            found.push_back({ *at, weight });
        }
        return found;
    }

    // A guest instruction's shape: its mnemonic and its operands' kinds, as r32, m32, i, x
    // for an XMM register, st for an x87 one.
    std::string shapeOf(std::string_view text)
    {
        static const std::unordered_map<std::string_view, std::string_view> RegisterKindTable = {
            { "eax", "r32" },
            { "ecx", "r32" },
            { "edx", "r32" },
            { "ebx", "r32" },
            { "esp", "r32" },
            { "ebp", "r32" },
            { "esi", "r32" },
            { "edi", "r32" },
            { "ax", "r16" },
            { "cx", "r16" },
            { "dx", "r16" },
            { "bx", "r16" },
            { "sp", "r16" },
            { "bp", "r16" },
            { "si", "r16" },
            { "di", "r16" },
            { "al", "r8" },
            { "cl", "r8" },
            { "dl", "r8" },
            { "bl", "r8" },
            { "ah", "r8" },
            { "ch", "r8" },
            { "dh", "r8" },
            { "bh", "r8" },
        };
        std::string shape;
        std::size_t space = text.find(' ');
        std::string_view mnemonic = text.substr(0, space);
        while ((mnemonic == "rep" || mnemonic == "repe" || mnemonic == "repne" || mnemonic == "lock") && space != std::string_view::npos)
        {
            shape += mnemonic;
            shape += ' ';
            text.remove_prefix(space + 1);
            space = text.find(' ');
            mnemonic = text.substr(0, space);
        }
        shape += mnemonic;
        if (space == std::string_view::npos)
        {
            return shape;
        }
        std::string_view operands = text.substr(space + 1);
        bool first = true;
        while (!operands.empty())
        {
            const std::size_t comma = operands.find(", ");
            std::string_view operand = operands.substr(0, comma);
            operands = comma == std::string_view::npos ? std::string_view() : operands.substr(comma + 2);
            std::string kind;
            if (operand.find('[') != std::string_view::npos)
            {
                kind = "m";
                for (const auto& [prefix, bits] : { std::pair{ "byte", "8" }, std::pair{ "word", "16" }, std::pair{ "dword", "32" }, std::pair{ "qword", "64" }, std::pair{ "tbyte", "80" }, std::pair{ "xmmword", "128" } })
                {
                    if (operand.starts_with(prefix) && operand.substr(std::string_view(prefix).size()).starts_with(" ptr"))
                    {
                        kind += bits;
                    }
                }
            }
            else if (const auto known = RegisterKindTable.find(operand); known != RegisterKindTable.end())
            {
                kind = known->second;
            }
            else if (operand.starts_with("xmm"))
            {
                kind = "x";
            }
            else if (operand.starts_with("st"))
            {
                kind = operand == "st0" ? "st0" : "st";
            }
            else if (operand.starts_with("mm"))
            {
                kind = "mm";
            }
            else if (!operand.empty() && (std::isdigit(static_cast<unsigned char>(operand[0])) || operand[0] == '-'))
            {
                kind = "i";
            }
            else
            {
                kind = operand;
            }
            shape += first ? " " : ", ";
            shape += kind;
            first = false;
        }
        return shape;
    }

    // An operation's opcode, as bIL prints it: the word after its value's name.
    std::string opcodeOf(std::string_view text)
    {
        if (const std::size_t equals = text.find(" = "); equals != std::string_view::npos)
        {
            text.remove_prefix(equals + 3);
        }
        return std::string(text.substr(0, text.find(' ')));
    }

    // A host instruction's mnemonic, as the lowering's printer writes it.
    std::string mnemonicOf(std::string_view text)
    {
        if (const std::size_t equals = text.find(" = "); equals != std::string_view::npos && equals < text.find(' ', 0) + 4)
        {
            text.remove_prefix(equals + 3);
        }
        if (const std::size_t comment = text.find(" ;"); comment != std::string_view::npos)
        {
            text = text.substr(0, comment);
        }
        return std::string(text.substr(0, text.find(' ')));
    }

    std::string change(double lowered, double direct)
    {
        if (direct == 0)
        {
            return "n/a";
        }
        return std::format("{:+.0f}%", (lowered - direct) * 100.0 / direct);
    }

    struct Tally
    {
        std::uint64_t Count = 0;
        double Weight = 0;
        std::uint64_t LoweredBytes = 0;
        std::uint64_t DirectBytes = 0;
        bjit::Address Example = 0;
        std::set<std::string> Detail;

        void add(double weight, bjit::Address example)
        {
            if (Count == 0 || weight > Weight / static_cast<double>(Count))
            {
                Example = example;
            }
            Count++;
            Weight += weight;
        }
    };

    using TallyMap = std::map<std::string, Tally>;

    std::vector<const std::pair<const std::string, Tally>*> ranked(const TallyMap& tallies)
    {
        std::vector<const std::pair<const std::string, Tally>*> order;
        for (const auto& entry : tallies)
        {
            order.push_back(&entry);
        }
        std::ranges::sort(order, [](const auto* a, const auto* b)
        {
            if (a->second.Weight != b->second.Weight)
            {
                return a->second.Weight > b->second.Weight;
            }
            return a->second.Count > b->second.Count;
        });
        return order;
    }

    std::string joined(const std::set<std::string>& names, std::size_t most)
    {
        std::string text;
        std::size_t written = 0;
        for (const std::string& name : names)
        {
            if (written == most)
            {
                text += std::format(", +{}", names.size() - most);
                break;
            }
            text += written == 0 ? "" : ", ";
            text += name;
            written++;
        }
        return text;
    }

    struct Census
    {
        std::vector<bjit::BlockSurvey> Blocks;
        std::vector<double> Weights;
        std::uint64_t Unreadable = 0;
    };

    bool parse(int argc, char** argv, Options& options)
    {
        for (int index = 1; index < argc; index++)
        {
            const std::string_view argument = argv[index];
            const auto value = [&](std::string_view name) -> std::optional<std::string_view>
            {
                if (argument.starts_with(name) && argument.size() > name.size() && argument[name.size()] == '=')
                {
                    return argument.substr(name.size() + 1);
                }
                return std::nullopt;
            };
            if (const auto entries = value("--entries"))
            {
                options.Entries.emplace_back(*entries);
            }
            else if (const auto weights = value("--weights"))
            {
                options.Weights = *weights;
            }
            else if (const auto out = value("--out"))
            {
                options.Out = *out;
            }
            else if (const auto shown = value("--show"))
            {
                std::string_view addresses = *shown;
                while (!addresses.empty())
                {
                    const std::size_t comma = addresses.find(',');
                    std::string_view address = addresses.substr(0, comma);
                    if (address.starts_with("0x"))
                    {
                        address.remove_prefix(2);
                    }
                    if (const std::optional<bjit::Address> at = hexAt(address))
                    {
                        options.Shown.push_back(*at);
                    }
                    addresses = comma == std::string_view::npos ? std::string_view() : addresses.substr(comma + 1);
                }
            }
            else if (const auto dump = value("--dump"))
            {
                options.Dump = *dump;
            }
            else if (const auto limit = value("--limit"))
            {
                options.Limit = std::strtoull(std::string(*limit).c_str(), nullptr, 10);
            }
            else if (const auto depth = value("--depth"))
            {
                const unsigned long long entries = std::strtoull(std::string(*depth).c_str(), nullptr, 10);
                if (entries > 8)
                {
                    std::println(stderr, "bJITCensus: a depth of at most 8");
                    return false;
                }
                options.Depth = static_cast<std::uint8_t>(entries);
            }
            else if (const auto without = value("--without"))
            {
                std::string_view names = *without;
                while (!names.empty())
                {
                    const std::size_t comma = names.find(',');
                    const std::string_view name = names.substr(0, comma);
                    const bjit::LoweringOptimizations named = bjit::loweringOptimizationNamed(name);
                    if (named == 0)
                    {
                        std::println(stderr, "bJITCensus: unknown optimization {}", name);
                        return false;
                    }
                    options.Without |= named;
                    names = comma == std::string_view::npos ? std::string_view() : names.substr(comma + 1);
                }
            }
            else if (!argument.starts_with("--") && options.Image.empty())
            {
                options.Image = argument;
            }
            else
            {
                std::println(stderr, "bJITCensus: unknown option {}", argument);
                return false;
            }
        }
        return !options.Image.empty();
    }

    // Surveys the blocks reachable from the image's entry point, then from each listed
    // address no surveyed block covers, lowest first.
    Census take(bjit::Recompiler& recompiler, const Options& options, const std::vector<bjit::Address>& listed)
    {
        Census census;
        const bjit::XBEImage& image = *recompiler.image();
        const auto executable = [&](bjit::Address address)
        {
            for (const bjit::XBESection& section : image.sections())
            {
                if (section.has(bjit::XBESectionFlags::Executable) && address >= section.VirtualAddress && address < section.VirtualAddress + section.VirtualSize)
                {
                    return true;
                }
            }
            return false;
        };
        std::unordered_set<bjit::Address> seen;
        std::unordered_set<bjit::Address> covered;
        std::deque<bjit::Address> pending;
        const auto walk = [&]()
        {
            while (!pending.empty() && (options.Limit == 0 || census.Blocks.size() < options.Limit))
            {
                const bjit::Address entry = pending.front();
                pending.pop_front();
                auto survey = recompiler.survey(entry, options.Depth);
                if (!survey)
                {
                    census.Unreadable++;
                    continue;
                }
                for (const bjit::SurveyedInstruction& instruction : survey->Instructions)
                {
                    covered.insert(instruction.At);
                }
                for (const bjit::Address next : survey->Successors)
                {
                    if (executable(next) && seen.insert(next).second)
                    {
                        pending.push_back(next);
                    }
                }
                census.Blocks.push_back(std::move(*survey));
                if (census.Blocks.size() % 1000 == 0)
                {
                    std::println(stderr, "census: {} blocks", census.Blocks.size());
                }
            }
        };
        seen.insert(image.entryPoint());
        pending.push_back(image.entryPoint());
        walk();
        for (const bjit::Address address : listed)
        {
            if (executable(address) && !covered.contains(address) && seen.insert(address).second)
            {
                pending.push_back(address);
                walk();
            }
        }
        return census;
    }

    void weigh(Census& census, const std::vector<Named>& weights)
    {
        std::unordered_map<bjit::Address, std::size_t> blockOf;
        for (std::size_t index = 0; index < census.Blocks.size(); index++)
        {
            for (const bjit::SurveyedInstruction& instruction : census.Blocks[index].Instructions)
            {
                blockOf.emplace(instruction.At, index);
            }
        }
        census.Weights.assign(census.Blocks.size(), weights.empty() ? 1.0 : 0.0);
        for (const Named& named : weights)
        {
            if (const auto found = blockOf.find(named.At); found != blockOf.end())
            {
                census.Weights[found->second] += named.Weight;
            }
        }
    }

    // Why the block fails the census, if it does: it must lower, cover the instructions
    // direct does, and take no more bytes than direct.
    std::optional<std::string> verdictOf(const bjit::BlockSurvey& block)
    {
        const bjit::SurveyedLowering& lowered = block.Lowered;
        if (!block.Direct.Failure.empty())
        {
            return std::nullopt;
        }
        if (!lowered.Failure.empty())
        {
            return std::format("lowering failed: {}", lowered.Failure.substr(0, lowered.Failure.find('\n')));
        }
        const bjit::Address last = block.Instructions.empty() ? block.Entry : block.Instructions.back().At;
        if (lowered.InstructionCount != block.Instructions.size() || lowered.Last != last)
        {
            const auto at = std::ranges::find(block.Instructions, lowered.Last, &bjit::SurveyedInstruction::At);
            const std::string_view ending = at != block.Instructions.end() ? std::string_view(at->Text) : std::string_view("?");
            return std::format("extent: lowered {} instructions to 0x{:08X} ({}), direct {} to 0x{:08X}", lowered.InstructionCount, lowered.Last, ending, block.Instructions.size(), last);
        }
        if (lowered.Bytes > block.Direct.Bytes)
        {
            return std::format("larger: lowered {} B, direct {} B, {}", lowered.Bytes, block.Direct.Bytes, change(lowered.Bytes, block.Direct.Bytes));
        }
        return std::nullopt;
    }

    // The block whole: its guest instructions with direct's bytes, and its lowering's
    // host instructions with their bytes and forms.
    void describe(std::ostream& out, const bjit::BlockSurvey& block, double weight)
    {
        const bjit::SurveyedLowering& lowered = block.Lowered;
        std::println(out, "block 0x{:08X}: weight {:.2f}, lowered {} B (entry {}, frame {}, after {}), direct {} B (entry {}), {}{}", block.Entry, weight, lowered.Bytes, lowered.EntryBytes, lowered.FrameBytes, lowered.LeaveBytes, block.Direct.Bytes, block.Direct.EntryBytes, lowered.Residence, lowered.Refusal.empty() ? "" : std::format(", {}", lowered.Refusal));
        if (std::optional<std::string> verdict = verdictOf(block))
        {
            std::println(out, "  fails: {}", *verdict);
        }
        for (const bjit::SurveyedInstruction& instruction : block.Instructions)
        {
            std::println(out, "  0x{:08X} {:<40} direct {} B", instruction.At, instruction.Text, instruction.DirectBytes);
        }
        for (const bjit::SurveyedHostInstruction& host : lowered.HostInstructions)
        {
            const std::string_view form = host.Operation == bjit::NoSurveyedOperation ? "-" : lowered.Operations[host.Operation].Form;
            std::println(out, "    {:>3} B {:<24} {}", host.Bytes, form, host.Text);
        }
        if (!lowered.Failure.empty())
        {
            std::println(out, "  lowering failed: {}", lowered.Failure.substr(0, lowered.Failure.find('\n')));
        }
        const auto hex = [&](std::string_view name, std::span<const std::uint8_t> code)
        {
            std::print(out, "  {} code:", name);
            for (const std::uint8_t byte : code)
            {
                std::print(out, " {:02x}", byte);
            }
            std::println(out);
        };
        hex("lowered", lowered.Code);
        hex("direct", block.Direct.Code);
        std::println(out);
    }

    // Writes the census's tables to folder; the number of blocks that fail it.
    std::size_t write(const Census& census, const std::filesystem::path& folder, bool weighted, std::span<const bjit::Address> shown)
    {
        std::filesystem::create_directories(folder);
        TallyMap stored;
        TallyMap forms;
        TallyMap generic;
        TallyMap edges;
        TallyMap shapes;
        TallyMap failures;
        // Of the blocks larger than direct's: the shape each is most larger by, and the
        // shapes whose excess alone is the block's.
        std::map<std::string, std::pair<std::uint64_t, std::uint64_t>> blockers;
        std::map<std::string, bjit::Address> blockerExamples;
        std::map<std::string, std::pair<std::uint64_t, std::uint64_t>> blockerBytes;
        std::map<std::string, std::pair<std::uint64_t, double>> residence;
        std::uint64_t loweredBytes = 0;
        std::uint64_t directBytes = 0;
        double weightedLowered = 0;
        double weightedDirect = 0;
        std::uint64_t frameBytes = 0;
        std::uint64_t leaveBytes = 0;
        std::uint64_t loweredEntryBytes = 0;
        std::uint64_t directEntryBytes = 0;
        std::uint64_t edgeBytes = 0;
        bjit::SurveyedTime loweredTime;
        bjit::SurveyedTime directTime;
        std::uint64_t compared = 0;
        std::uint64_t vendor = 0;

        for (std::size_t index = 0; index < census.Blocks.size(); index++)
        {
            const bjit::BlockSurvey& block = census.Blocks[index];
            const double weight = census.Weights[index];
            const bjit::SurveyedLowering& lowered = block.Lowered;
            loweredTime.Nanoseconds += lowered.Time.Nanoseconds;
            directTime.Nanoseconds += block.Direct.Time.Nanoseconds;
            for (std::size_t stage = 0; stage < bjit::TranslationStageCount; stage++)
            {
                loweredTime.StageNanoseconds[stage] += lowered.Time.StageNanoseconds[stage];
                directTime.StageNanoseconds[stage] += block.Direct.Time.StageNanoseconds[stage];
            }
            if (!lowered.Failure.empty())
            {
                const std::string reason = lowered.Failure.substr(0, lowered.Failure.find('\n'));
                const std::size_t colon = reason.find(": ");
                failures[colon == std::string::npos ? reason : reason.substr(colon + 2)].add(weight, block.Entry);
                continue;
            }
            if (!block.Direct.Failure.empty())
            {
                continue;
            }
            compared++;
            vendor += lowered.Vendor ? 1 : 0;
            auto& [residenceCount, residenceWeight] = residence[std::string(lowered.Residence)];
            residenceCount++;
            residenceWeight += weight;
            if (!lowered.Refusal.empty())
            {
                const std::string_view refusal = lowered.Refusal;
                const std::size_t colon = refusal.find(": ");
                const std::string key = std::format("{}: {}", opcodeOf(refusal.substr(0, colon)), colon == std::string_view::npos ? std::string_view() : refusal.substr(colon + 2));
                stored[key].add(weight, block.Entry);
            }
            loweredBytes += lowered.Bytes;
            directBytes += block.Direct.Bytes;
            weightedLowered += weight * lowered.Bytes;
            weightedDirect += weight * block.Direct.Bytes;
            frameBytes += lowered.FrameBytes;
            leaveBytes += lowered.LeaveBytes;
            loweredEntryBytes += lowered.EntryBytes;
            directEntryBytes += block.Direct.EntryBytes;

            // Each guest instruction's lowered bytes, by its operations' host instructions.
            std::unordered_map<bjit::Address, std::uint64_t> loweredAt;
            std::unordered_map<bjit::Address, std::set<std::string>> formsAt;
            for (const bjit::SurveyedOperation& operation : lowered.Operations)
            {
                if (!operation.Form.empty())
                {
                    formsAt[operation.Source].insert(std::string(operation.Form));
                    Tally& form = forms[std::string(operation.Form)];
                    form.add(weight, block.Entry);
                    form.Detail.insert(opcodeOf(operation.Text));
                }
                if (operation.Form == "generic")
                {
                    generic[opcodeOf(operation.Text)].add(weight, block.Entry);
                }
            }
            for (const bjit::SurveyedHostInstruction& host : lowered.HostInstructions)
            {
                if (host.Operation == bjit::NoSurveyedOperation)
                {
                    Tally& edge = edges[mnemonicOf(host.Text)];
                    edge.add(weight, block.Entry);
                    edge.LoweredBytes += host.Bytes;
                    edgeBytes += host.Bytes;
                    continue;
                }
                const bjit::SurveyedOperation& operation = lowered.Operations[host.Operation];
                loweredAt[operation.Source] += host.Bytes;
                if (!operation.Form.empty())
                {
                    forms[std::string(operation.Form)].LoweredBytes += host.Bytes;
                }
            }
            if (lowered.InstructionCount == block.Instructions.size() && lowered.Bytes > block.Direct.Bytes)
            {
                std::map<std::string, std::int64_t> excessOf;
                std::int64_t attributedLowered = 0;
                std::int64_t attributedDirect = 0;
                for (const bjit::SurveyedInstruction& instruction : block.Instructions)
                {
                    const auto at = static_cast<std::int64_t>(loweredAt[instruction.At]);
                    excessOf[shapeOf(instruction.Text)] += at - static_cast<std::int64_t>(instruction.DirectBytes);
                    attributedLowered += at;
                    attributedDirect += instruction.DirectBytes;
                }
                // The zeros after the last instruction, to where the next block starts: direct
                // counts its with its last instruction.
                const auto padding = [](std::span<const std::uint8_t> code)
                {
                    return static_cast<std::int64_t>(std::ranges::find_if(code.rbegin(), code.rend(), [](std::uint8_t byte)
                    {
                        return byte != 0;
                    }) - code.rbegin());
                };
                const std::int64_t loweredPadding = padding(lowered.Code);
                const std::int64_t directPadding = padding(block.Direct.Code);
                excessOf["(padding)"] += loweredPadding - directPadding;
                if (!block.Instructions.empty())
                {
                    excessOf[shapeOf(block.Instructions.back().Text)] += directPadding;
                }
                excessOf["(edges)"] += (static_cast<std::int64_t>(lowered.Bytes) - attributedLowered - loweredPadding) - (static_cast<std::int64_t>(block.Direct.Bytes) - attributedDirect);
                const auto excess = static_cast<std::int64_t>(lowered.Bytes - block.Direct.Bytes);
                const auto worst = std::ranges::max_element(excessOf, {}, [](const auto& entry)
                {
                    return entry.second;
                });
                blockers[worst->first].first++;
                blockerExamples.try_emplace(worst->first, block.Entry);
                for (const auto& [shape, by] : excessOf)
                {
                    if (by >= excess)
                    {
                        blockers[shape].second++;
                    }
                    if (by > 0)
                    {
                        blockerBytes[shape].first++;
                        blockerBytes[shape].second += static_cast<std::uint64_t>(by);
                    }
                }
            }
            for (const bjit::SurveyedInstruction& instruction : block.Instructions)
            {
                Tally& shape = shapes[shapeOf(instruction.Text)];
                shape.add(weight, instruction.At);
                shape.LoweredBytes += loweredAt[instruction.At];
                shape.DirectBytes += instruction.DirectBytes;
                for (const std::string& form : formsAt[instruction.At])
                {
                    shape.Detail.insert(form);
                }
            }
        }

        const char* weightName = weighted ? "samples %" : "blocks";
        std::map<std::string, std::uint64_t> failingKinds;
        std::vector<std::pair<std::size_t, std::string>> failing;
        for (std::size_t index = 0; index < census.Blocks.size(); index++)
        {
            if (std::optional<std::string> verdict = verdictOf(census.Blocks[index]))
            {
                failingKinds[verdict->substr(0, verdict->find(':'))]++;
                failing.emplace_back(index, std::move(*verdict));
            }
        }
        std::ranges::stable_sort(failing, [&](const auto& a, const auto& b)
        {
            return census.Weights[a.first] > census.Weights[b.first];
        });
        {
            std::ofstream out(folder / "failing.md");
            std::println(out, "| block | {} | why |", weightName);
            std::println(out, "| --- | ---: | --- |");
            for (const auto& [index, verdict] : failing)
            {
                std::println(out, "| 0x{:08X} | {:.2f} | {} |", census.Blocks[index].Entry, census.Weights[index], verdict);
            }
        }
        {
            std::ofstream out(folder / "summary.txt");
            std::string kinds;
            for (const auto& [kind, count] : failingKinds)
            {
                kinds += std::format(", {} {}", kind, count);
            }
            std::println(out, "{}: {} of {} blocks fail{}", failing.empty() ? "PASS" : "FAIL", failing.size(), census.Blocks.size(), kinds);
            std::println(out, "blocks {}, compared {}, lowering failed {}, unreadable {}", census.Blocks.size(), compared, census.Blocks.size() - compared, census.Unreadable);
            std::println(out, "\n| bytes | lowered | direct | change |");
            std::println(out, "| --- | ---: | ---: | ---: |");
            std::println(out, "| all blocks | {} | {} | {} |", loweredBytes, directBytes, change(static_cast<double>(loweredBytes), static_cast<double>(directBytes)));
            std::println(out, "| by weight | {:.0f} | {:.0f} | {} |", weightedLowered, weightedDirect, change(weightedLowered, weightedDirect));
            std::println(out, "| entries | {} | {} | {} |", loweredEntryBytes, directEntryBytes, change(static_cast<double>(loweredEntryBytes), static_cast<double>(directEntryBytes)));
            std::println(out, "\nlowered edges: frame {} B, after the last instruction {} B, instructions of no operation {} B", frameBytes, leaveBytes, edgeBytes);
            std::println(out, "\n| time | lowered µs | direct µs | change |");
            std::println(out, "| --- | ---: | ---: | ---: |");
            std::println(out, "| whole | {:.0f} | {:.0f} | {} |", loweredTime.Nanoseconds / 1e3, directTime.Nanoseconds / 1e3, change(static_cast<double>(loweredTime.Nanoseconds), static_cast<double>(directTime.Nanoseconds)));
            for (std::size_t stage = 0; stage < bjit::TranslationStageCount; stage++)
            {
                const auto lowered = static_cast<double>(loweredTime.StageNanoseconds[stage]);
                const auto direct = static_cast<double>(directTime.StageNanoseconds[stage]);
                if (lowered != 0 || direct != 0)
                {
                    std::println(out, "| {} | {:.0f} | {:.0f} | {} |", bjit::translationStageName(static_cast<bjit::TranslationStage>(stage)), lowered / 1e3, direct / 1e3, change(lowered, direct));
                }
            }
            std::println(out, "\n| residence | blocks | {} |", weightName);
            std::println(out, "| --- | ---: | ---: |");
            for (const auto& [name, tally] : residence)
            {
                std::println(out, "| {} | {} | {:.2f} |", name, tally.first, tally.second);
            }
            std::println(out, "\nvendor forms in {} blocks", vendor);
        }
        const auto table = [&](const std::filesystem::path& name, const TallyMap& tallies, std::string_view title, bool bytes, bool direct, std::string_view detail)
        {
            std::ofstream out(folder / name);
            std::print(out, "| {} | count | {} |", title, weightName);
            if (bytes)
            {
                std::print(out, " lowered B |");
            }
            if (direct)
            {
                std::print(out, " direct B | change |");
            }
            std::println(out, " example |{}", detail.empty() ? "" : std::format(" {} |", detail));
            for (const auto* entry : ranked(tallies))
            {
                const Tally& tally = entry->second;
                std::print(out, "| {} | {} | {:.2f} |", entry->first, tally.Count, tally.Weight);
                if (bytes)
                {
                    std::print(out, " {} |", tally.LoweredBytes);
                }
                if (direct)
                {
                    std::print(out, " {} | {} |", tally.DirectBytes, change(static_cast<double>(tally.LoweredBytes), static_cast<double>(tally.DirectBytes)));
                }
                std::println(out, " 0x{:08X} |{}", tally.Example, detail.empty() ? "" : std::format(" {} |", joined(tally.Detail, 8)));
            }
        };
        table("stored.md", stored, "what keeps the x87 stack from residing", false, false, "");
        table("forms.md", forms, "form", true, false, "opcodes");
        table("generic.md", generic, "opcode taken by the generic form", false, false, "");
        table("edges.md", edges, "host instruction of no operation", true, false, "");
        table("shapes.md", shapes, "guest instruction", true, true, "forms");
        table("failures.md", failures, "lowering failure", false, false, "");
        {
            std::vector<std::pair<std::string, std::pair<std::uint64_t, std::uint64_t>>> order(blockers.begin(), blockers.end());
            std::ranges::stable_sort(order, [](const auto& a, const auto& b)
            {
                return a.second.second > b.second.second || (a.second.second == b.second.second && a.second.first > b.second.first);
            });
            std::ofstream out(folder / "blockers.md");
            std::println(out, "| guest instruction | larger blocks most by it | larger blocks by it alone | larger blocks with it larger | its excess B | example |");
            std::println(out, "| --- | ---: | ---: | ---: | ---: | --- |");
            for (const auto& [shape, counts] : order)
            {
                const auto bytes = blockerBytes[shape];
                std::println(out, "| {} | {} | {} | {} | {} | 0x{:08X} |", shape, counts.first, counts.second, bytes.first, bytes.second, blockerExamples.contains(shape) ? blockerExamples[shape] : 0);
            }
        }

        // The heaviest blocks, whole.
        std::vector<std::size_t> order(census.Blocks.size());
        for (std::size_t index = 0; index < order.size(); index++)
        {
            order[index] = index;
        }
        std::ranges::sort(order, [&](std::size_t a, std::size_t b)
        {
            const double weightA = census.Weights[a] * census.Blocks[a].Lowered.Bytes;
            const double weightB = census.Weights[b] * census.Blocks[b].Lowered.Bytes;
            return weightA > weightB;
        });
        std::ofstream blocks(folder / "blocks.md");
        std::println(blocks, "| block | {} | instructions | lowered B | direct B | change | of no operation B | lowered entry B | direct entry B | residence | lowered µs | direct µs | fails |", weightName);
        std::println(blocks, "| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | --- | ---: | ---: | --- |");
        for (const std::size_t index : order)
        {
            const bjit::BlockSurvey& block = census.Blocks[index];
            std::uint32_t edge = 0;
            for (const bjit::SurveyedHostInstruction& host : block.Lowered.HostInstructions)
            {
                edge += host.Operation == bjit::NoSurveyedOperation ? host.Bytes : 0;
            }
            const std::optional<std::string> verdict = verdictOf(block);
            std::println(blocks, "| 0x{:08X} | {:.2f} | {} | {} | {} | {} | {} | {} | {} | {} | {:.1f} | {:.1f} | {} |", block.Entry, census.Weights[index], block.Instructions.size(), block.Lowered.Bytes, block.Direct.Bytes, change(block.Lowered.Bytes, block.Direct.Bytes), edge, block.Lowered.EntryBytes, block.Direct.EntryBytes, block.Lowered.Residence, block.Lowered.Time.Nanoseconds / 1e3, block.Direct.Time.Nanoseconds / 1e3, verdict ? verdict->substr(0, verdict->find(':')) : "");
        }
        std::ofstream heaviest(folder / "heaviest.txt");
        for (std::size_t rank = 0; rank < std::min<std::size_t>(order.size(), 40); rank++)
        {
            describe(heaviest, census.Blocks[order[rank]], census.Weights[order[rank]]);
        }
        if (!shown.empty())
        {
            std::ofstream out(folder / "shown.txt");
            for (const bjit::Address entry : shown)
            {
                for (std::size_t index = 0; index < census.Blocks.size(); index++)
                {
                    const auto& instructions = census.Blocks[index].Instructions;
                    if (std::ranges::any_of(instructions, [&](const bjit::SurveyedInstruction& instruction)
                    {
                        return instruction.At == entry;
                    }))
                    {
                        describe(out, census.Blocks[index], census.Weights[index]);
                    }
                }
            }
        }
        return failing.size();
    }
}

int main(int argc, char** argv)
{
    try
    {
        Options options;
        if (!parse(argc, argv, options))
        {
            std::println("usage: bJITCensus <default.xbe> [--entries=FILE]... [--weights=FILE] [--out=FOLDER] [--without=NAME,...] [--limit=N] [--depth=N] [--show=ADDRESS,...] [--dump=FOLDER]");
            std::println("  --entries   addresses as guest_XXXXXXXX or 0xXXXXXXXX, a perf map's for one");
            std::println("  --weights   perf report lines: a percentage and a guest_XXXXXXXX symbol");
            std::println("  --dump      a folder the shown blocks' translations are dumped to, stage by stage");
            return EXIT_FAILURE;
        }
        bjit::Recompiler recompiler;
        if (auto loaded = recompiler.loadXBE(options.Image); !loaded)
        {
            std::println(stderr, "bJITCensus: {}", loaded.error().Message);
            return EXIT_FAILURE;
        }
        const std::span<const bjit::XBESection> sections = recompiler.image()->sections();
        for (std::size_t index = 0; index < sections.size(); index++)
        {
            if (sections[index].has(bjit::XBESectionFlags::Executable) && !recompiler.isSectionLoaded(index))
            {
                if (auto loaded = recompiler.loadSection(index); !loaded)
                {
                    std::println(stderr, "bJITCensus: section {}: {}", sections[index].Name, loaded.error().Message);
                }
            }
        }
        bjit::setExecutionMode(bjit::ExecutionMode::Lowered);
        bjit::setLoweringOptimizations(bjit::AllLoweringOptimizations & ~options.Without);

        std::vector<bjit::Address> listed;
        for (const std::filesystem::path& path : options.Entries)
        {
            for (const auto& named : readNamed(path, false))
            {
                listed.push_back(named.At);
            }
        }
        std::vector<Named> weights;
        if (options.Weights)
        {
            weights = readNamed(*options.Weights, true);
            for (const Named& named : weights)
            {
                listed.push_back(named.At);
            }
        }
        std::ranges::sort(listed);
        const auto [first, last] = std::ranges::unique(listed);
        listed.erase(first, last);

        Census census = take(recompiler, options, listed);
        weigh(census, weights);
        const std::size_t failing = write(census, options.Out, options.Weights.has_value(), options.Shown);
        std::println("census: {} blocks, {} unreadable, {} failing, written to {}", census.Blocks.size(), census.Unreadable, failing, options.Out.string());
        if (options.Dump)
        {
            if (auto dumping = recompiler.setTranslationDump(*options.Dump); !dumping)
            {
                std::println(stderr, "bJITCensus: {}", dumping.error().Message);
                return EXIT_FAILURE;
            }
            for (const bjit::BlockSurvey& block : census.Blocks)
            {
                if (std::ranges::any_of(block.Instructions, [&](const bjit::SurveyedInstruction& instruction)
                {
                    return std::ranges::contains(options.Shown, instruction.At);
                }))
                {
                    (void)recompiler.survey(block.Entry, options.Depth);
                }
            }
        }
        if (failing != 0)
        {
            std::println("census: FAIL");
            return EXIT_FAILURE;
        }
        std::println("census: PASS");
    }
    catch (const std::exception& error)
    {
        std::println(stderr, "bJITCensus: {}", error.what());
        return EXIT_FAILURE;
    }
    return EXIT_SUCCESS;
}

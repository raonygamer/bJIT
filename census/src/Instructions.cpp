// bJITInstructions: a static inventory of a title's code. Finds the instructions it can reach
// from the entry point through direct calls, jumps and branches and through jump tables,
// then from pointers into code that its other sections hold and from aligned starts after
// padding, each such start decoded on trial first; then writes tables of them form by form,
// mnemonic by mnemonic, by category and ISA extension, and each instruction to a CSV.

#include <bjit/xbe/XBEImage.hpp>

#include <Zydis/Zydis.h>

#include <algorithm>
#include <array>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <optional>
#include <print>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <vector>

namespace
{
    using bjit::Address;

    struct Options
    {
        std::filesystem::path Image;
        std::filesystem::path Out = "instructions";
        // Addresses whose x87 and MMX state the depth tables report: a host's hooks and
        // bindings, say.
        std::optional<std::filesystem::path> Named;
    };

    // How the start of the code an instruction was reached from was found.
    enum class Source : std::uint8_t
    {
        Flow,
        Table,
        Pointer,
        Padding
    };

    constexpr std::array<std::string_view, 4> SourceNames = { "flow", "table", "pointer", "padding" };

    // What a byte of an executable section was found to be.
    enum class Byte : std::uint8_t
    {
        Unknown,
        Start,
        Interior,
        Data
    };

    struct CodeSection
    {
        std::string Name;
        Address Start = 0;
        std::span<const std::byte> Data;
        std::vector<Byte> State;
        std::vector<Source> From;
    };

    // The x87 stack's change by an instruction: a push, a pop or two, a reset, or the top
    // moved without a push or pop.
    std::string_view stackEffect(ZydisMnemonic mnemonic)
    {
        switch (mnemonic)
        {
        case ZYDIS_MNEMONIC_FLD:
        case ZYDIS_MNEMONIC_FILD:
        case ZYDIS_MNEMONIC_FBLD:
        case ZYDIS_MNEMONIC_FLD1:
        case ZYDIS_MNEMONIC_FLDZ:
        case ZYDIS_MNEMONIC_FLDPI:
        case ZYDIS_MNEMONIC_FLDL2E:
        case ZYDIS_MNEMONIC_FLDL2T:
        case ZYDIS_MNEMONIC_FLDLG2:
        case ZYDIS_MNEMONIC_FLDLN2:
        case ZYDIS_MNEMONIC_FSINCOS:
        case ZYDIS_MNEMONIC_FPTAN:
        case ZYDIS_MNEMONIC_FXTRACT:
            return "push";
        case ZYDIS_MNEMONIC_FSTP:
        case ZYDIS_MNEMONIC_FISTP:
        case ZYDIS_MNEMONIC_FISTTP:
        case ZYDIS_MNEMONIC_FBSTP:
        case ZYDIS_MNEMONIC_FADDP:
        case ZYDIS_MNEMONIC_FSUBP:
        case ZYDIS_MNEMONIC_FSUBRP:
        case ZYDIS_MNEMONIC_FMULP:
        case ZYDIS_MNEMONIC_FDIVP:
        case ZYDIS_MNEMONIC_FDIVRP:
        case ZYDIS_MNEMONIC_FCOMP:
        case ZYDIS_MNEMONIC_FUCOMP:
        case ZYDIS_MNEMONIC_FICOMP:
        case ZYDIS_MNEMONIC_FCOMIP:
        case ZYDIS_MNEMONIC_FUCOMIP:
        case ZYDIS_MNEMONIC_FPATAN:
        case ZYDIS_MNEMONIC_FYL2X:
        case ZYDIS_MNEMONIC_FYL2XP1:
        case ZYDIS_MNEMONIC_FFREEP:
            return "pop";
        case ZYDIS_MNEMONIC_FCOMPP:
        case ZYDIS_MNEMONIC_FUCOMPP:
            return "pop 2";
        case ZYDIS_MNEMONIC_FNINIT:
        case ZYDIS_MNEMONIC_FRSTOR:
        case ZYDIS_MNEMONIC_FNSAVE:
        case ZYDIS_MNEMONIC_FXRSTOR:
            return "reset";
        case ZYDIS_MNEMONIC_EMMS:
            return "empties";
        case ZYDIS_MNEMONIC_FINCSTP:
            return "top + 1";
        case ZYDIS_MNEMONIC_FDECSTP:
            return "top - 1";
        default:
            return "";
        }
    }

    std::string lowered(std::string_view text)
    {
        std::string out(text);
        for (char& c : out)
        {
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
        return out;
    }

    // The flags of mask by name, in the order the status register has them, high first.
    std::string cpuFlags(ZydisAccessedFlagsMask mask)
    {
        constexpr std::array<std::pair<ZydisAccessedFlagsMask, std::string_view>, 7> Named = { {
            { ZYDIS_CPUFLAG_OF, "OF" },
            { ZYDIS_CPUFLAG_DF, "DF" },
            { ZYDIS_CPUFLAG_SF, "SF" },
            { ZYDIS_CPUFLAG_ZF, "ZF" },
            { ZYDIS_CPUFLAG_AF, "AF" },
            { ZYDIS_CPUFLAG_PF, "PF" },
            { ZYDIS_CPUFLAG_CF, "CF" },
        } };
        std::string text;
        for (const auto& [bit, name] : Named)
        {
            if ((mask & bit) != 0)
            {
                text += text.empty() ? "" : " ";
                text += name;
            }
        }
        return text;
    }

    std::string fpuFlags(ZydisAccessedFlagsMask mask)
    {
        constexpr std::array<std::pair<ZydisAccessedFlagsMask, std::string_view>, 4> Named = { {
            { ZYDIS_FPUFLAG_C3, "C3" },
            { ZYDIS_FPUFLAG_C2, "C2" },
            { ZYDIS_FPUFLAG_C1, "C1" },
            { ZYDIS_FPUFLAG_C0, "C0" },
        } };
        std::string text;
        for (const auto& [bit, name] : Named)
        {
            if ((mask & bit) != 0)
            {
                text += text.empty() ? "" : " ";
                text += name;
            }
        }
        return text;
    }

    // An instruction as the tables see it, decoded.
    struct Decoded
    {
        ZydisDecodedInstruction Instruction;
        std::array<ZydisDecodedOperand, ZYDIS_MAX_OPERAND_COUNT> Operands;
    };

    // The shape of an operand: a register by its class and size, or by name where the
    // encoding fixes it; memory by its size and addressing, the base ESP's or EBP's by
    // name, the displacement by its encoded size; an immediate by its encoded size.
    std::string operandShape(const Decoded& decoded, const ZydisDecodedOperand& operand, std::size_t& immediates)
    {
        const ZydisDecodedInstruction& instruction = decoded.Instruction;
        switch (operand.type)
        {
        case ZYDIS_OPERAND_TYPE_REGISTER: {
            const ZydisRegister reg = operand.reg.value;
            if (operand.encoding == ZYDIS_OPERAND_ENCODING_NONE)
            {
                return lowered(ZydisRegisterGetString(reg));
            }
            switch (ZydisRegisterGetClass(reg))
            {
            case ZYDIS_REGCLASS_GPR8:
                return "r8";
            case ZYDIS_REGCLASS_GPR16:
                return "r16";
            case ZYDIS_REGCLASS_GPR32:
                return "r32";
            case ZYDIS_REGCLASS_X87:
                return reg == ZYDIS_REGISTER_ST0 ? "st0" : "st(i)";
            case ZYDIS_REGCLASS_MMX:
                return "mm";
            case ZYDIS_REGCLASS_XMM:
                return "xmm";
            case ZYDIS_REGCLASS_SEGMENT:
                return "sreg";
            case ZYDIS_REGCLASS_CONTROL:
                return "cr";
            case ZYDIS_REGCLASS_DEBUG:
                return "dr";
            default:
                return lowered(ZydisRegisterGetString(reg));
            }
        }
        case ZYDIS_OPERAND_TYPE_MEMORY: {
            std::string text = operand.mem.type == ZYDIS_MEMOP_TYPE_AGEN ? std::string("agen") : std::format("m{}", operand.size);
            if ((instruction.attributes & ZYDIS_ATTRIB_HAS_SEGMENT) != 0)
            {
                text += " " + lowered(ZydisRegisterGetString(operand.mem.segment)) + ":";
            }
            std::vector<std::string> parts;
            const ZydisRegister base = operand.mem.base;
            if (base == ZYDIS_REGISTER_ESP || base == ZYDIS_REGISTER_EBP)
            {
                parts.push_back(lowered(ZydisRegisterGetString(base)));
            }
            else if (base != ZYDIS_REGISTER_NONE)
            {
                parts.push_back("r");
            }
            if (operand.mem.index != ZYDIS_REGISTER_NONE)
            {
                parts.push_back(operand.mem.scale > 1 ? std::format("r*{}", operand.mem.scale) : std::string("r"));
            }
            const bool alone = base == ZYDIS_REGISTER_NONE && operand.mem.index == ZYDIS_REGISTER_NONE;
            if (alone)
            {
                parts.push_back("abs");
            }
            else if (instruction.raw.disp.size != 0)
            {
                parts.push_back(std::format("d{}", instruction.raw.disp.size));
            }
            text += "[";
            for (std::size_t i = 0; i < parts.size(); i++)
            {
                text += i == 0 ? "" : "+";
                text += parts[i];
            }
            return text + "]";
        }
        case ZYDIS_OPERAND_TYPE_POINTER:
            return "ptr16:32";
        case ZYDIS_OPERAND_TYPE_IMMEDIATE: {
            const std::size_t at = std::min<std::size_t>(immediates++, 1);
            const std::uint8_t size = instruction.raw.imm[at].size;
            if (operand.imm.is_relative)
            {
                return std::format("rel{}", size);
            }
            return std::format("i{}", size);
        }
        default:
            return "?";
        }
    }

    // The form: prefixes, mnemonic and each visible operand's shape.
    std::string formOf(const Decoded& decoded, std::vector<std::string>* shapes)
    {
        const ZydisDecodedInstruction& instruction = decoded.Instruction;
        std::string text;
        if ((instruction.attributes & ZYDIS_ATTRIB_HAS_LOCK) != 0)
        {
            text += "lock ";
        }
        if ((instruction.attributes & ZYDIS_ATTRIB_HAS_REP) != 0)
        {
            text += "rep ";
        }
        if ((instruction.attributes & ZYDIS_ATTRIB_HAS_REPE) != 0)
        {
            text += "repe ";
        }
        if ((instruction.attributes & ZYDIS_ATTRIB_HAS_REPNE) != 0)
        {
            text += "repne ";
        }
        if ((instruction.attributes & ZYDIS_ATTRIB_HAS_ADDRESSSIZE) != 0)
        {
            text += "a16 ";
        }
        text += ZydisMnemonicGetString(instruction.mnemonic);
        std::size_t immediates = 0;
        for (std::uint8_t i = 0; i < instruction.operand_count_visible; i++)
        {
            const std::string shape = operandShape(decoded, decoded.Operands[i], immediates);
            text += i == 0 ? " " : ", ";
            text += shape;
            if (shapes != nullptr)
            {
                shapes->push_back(shape);
            }
        }
        return text;
    }

    // Counts of something by each section's name, written in the sections' order.
    using SectionCounts = std::map<std::size_t, std::uint64_t>;

    struct FormTally
    {
        std::uint64_t Count = 0;
        std::string Mnemonic;
        std::string Extension;
        std::string Set;
        std::string Category;
        std::string Reads;
        std::string Writes;
        std::string Undefined;
        std::string Stack;
        SectionCounts Sections;
        std::array<std::uint64_t, 4> Sources{};
        std::vector<Address> Examples;
    };

    struct NameTally
    {
        std::uint64_t Count = 0;
        std::set<std::string> Forms;
        std::set<std::string> Mnemonics;
        std::set<std::string> Extensions;
        std::set<std::string> Categories;
        SectionCounts Sections;
    };

    class Inventory
    {
    public:
        explicit Inventory(const bjit::XBEImage& image) :
            m_Image(image)
        {
            ZydisDecoderInit(&m_Decoder, ZYDIS_MACHINE_MODE_LEGACY_32, ZYDIS_STACK_WIDTH_32);
            ZydisFormatterInit(&m_Formatter, ZYDIS_FORMATTER_STYLE_INTEL);
            const std::span<const bjit::XBESection> sections = image.sections();
            for (std::size_t index = 0; index < sections.size(); index++)
            {
                const bjit::XBESection& section = sections[index];
                if (!section.has(bjit::XBESectionFlags::Executable))
                {
                    continue;
                }
                const std::span<const std::byte> data = image.sectionData(index).first(std::min<std::size_t>(section.RawSize, section.VirtualSize));
                m_Sections.push_back({ .Name = section.Name, .Start = section.VirtualAddress, .Data = data, .State = std::vector<Byte>(data.size(), Byte::Unknown), .From = std::vector<Source>(data.size(), Source::Flow) });
            }
        }

        void discover()
        {
            walk(m_Image.entryPoint(), Source::Flow);
            // Pointers into code that the sections that hold no code have, each aligned.
            const std::span<const bjit::XBESection> sections = m_Image.sections();
            for (std::size_t index = 0; index < sections.size(); index++)
            {
                if (sections[index].has(bjit::XBESectionFlags::Executable))
                {
                    continue;
                }
                const std::span<const std::byte> data = m_Image.sectionData(index);
                for (std::size_t offset = 0; offset + 4 <= data.size(); offset += 4)
                {
                    Address value = 0;
                    std::memcpy(&value, data.data() + offset, 4);
                    if (unknownCode(value) && trial(value))
                    {
                        m_Roots.insert(value);
                        walk(value, Source::Pointer);
                    }
                }
            }
            // Aligned starts after padding, until none is left that decodes.
            for (bool found = true; found;)
            {
                found = false;
                for (CodeSection& section : m_Sections)
                {
                    for (std::size_t offset = 16; offset < section.Data.size(); offset += 16)
                    {
                        const auto first = static_cast<std::uint8_t>(section.Data[offset]);
                        const auto before = static_cast<std::uint8_t>(section.Data[offset - 1]);
                        const bool padded = before == 0xCC || before == 0x90 || section.State[offset - 1] != Byte::Unknown;
                        const bool filler = first == 0xCC || first == 0x90 || first == 0x00;
                        const Address at = section.Start + static_cast<Address>(offset);
                        if (section.State[offset] == Byte::Unknown && padded && !filler && trial(at))
                        {
                            m_Roots.insert(at);
                            walk(at, Source::Padding);
                            found = true;
                        }
                    }
                }
            }
        }

        void write(const std::filesystem::path& folder);
        void analyse(const std::filesystem::path& folder, const std::set<Address>& named);

    private:
        // x87.md: what keeping the x87 as f64 does not cover exactly, by site.
        void writeExceptions(const std::filesystem::path& folder, const std::function<Address(Address)>& functionOf);

        // The section that holds address as code, and its offset there.
        std::optional<std::pair<std::size_t, std::size_t>> locate(Address address) const
        {
            for (std::size_t index = 0; index < m_Sections.size(); index++)
            {
                const CodeSection& section = m_Sections[index];
                if (address >= section.Start && address - section.Start < section.Data.size())
                {
                    return std::pair{ index, static_cast<std::size_t>(address - section.Start) };
                }
            }
            return std::nullopt;
        }

        bool unknownCode(Address address) const
        {
            const auto located = locate(address);
            return located && m_Sections[located->first].State[located->second] == Byte::Unknown;
        }

        bool decode(Address address, Decoded& decoded) const
        {
            const auto located = locate(address);
            if (!located)
            {
                return false;
            }
            const CodeSection& section = m_Sections[located->first];
            const std::size_t available = std::min<std::size_t>(section.Data.size() - located->second, ZYDIS_MAX_INSTRUCTION_LENGTH);
            return ZYAN_SUCCESS(ZydisDecoderDecodeFull(&m_Decoder, section.Data.data() + located->second, available, &decoded.Instruction, decoded.Operands.data()));
        }

        static bool ends(const ZydisDecodedInstruction& instruction)
        {
            switch (instruction.mnemonic)
            {
            case ZYDIS_MNEMONIC_RET:
            case ZYDIS_MNEMONIC_IRET:
            case ZYDIS_MNEMONIC_IRETD:
            case ZYDIS_MNEMONIC_JMP:
            case ZYDIS_MNEMONIC_INT3:
            case ZYDIS_MNEMONIC_HLT:
            case ZYDIS_MNEMONIC_UD2:
                return true;
            default:
                return false;
            }
        }

        // Instructions a compiler does not emit and a title's own code has no use for: BCD
        // adjustments, far transfers, port I/O, debug and overflow traps, segment loads.
        static bool neverCompiled(const ZydisDecodedInstruction& instruction)
        {
            switch (instruction.mnemonic)
            {
            case ZYDIS_MNEMONIC_AAA:
            case ZYDIS_MNEMONIC_AAD:
            case ZYDIS_MNEMONIC_AAM:
            case ZYDIS_MNEMONIC_AAS:
            case ZYDIS_MNEMONIC_DAA:
            case ZYDIS_MNEMONIC_DAS:
            case ZYDIS_MNEMONIC_INT1:
            case ZYDIS_MNEMONIC_INTO:
            case ZYDIS_MNEMONIC_BOUND:
            case ZYDIS_MNEMONIC_ARPL:
            case ZYDIS_MNEMONIC_SALC:
            case ZYDIS_MNEMONIC_IN:
            case ZYDIS_MNEMONIC_INSB:
            case ZYDIS_MNEMONIC_INSD:
            case ZYDIS_MNEMONIC_INSW:
            case ZYDIS_MNEMONIC_OUT:
            case ZYDIS_MNEMONIC_OUTSB:
            case ZYDIS_MNEMONIC_OUTSD:
            case ZYDIS_MNEMONIC_OUTSW:
            case ZYDIS_MNEMONIC_LDS:
            case ZYDIS_MNEMONIC_LES:
            case ZYDIS_MNEMONIC_LFS:
            case ZYDIS_MNEMONIC_LGS:
            case ZYDIS_MNEMONIC_LSS:
            case ZYDIS_MNEMONIC_PUSHA:
            case ZYDIS_MNEMONIC_PUSHAD:
            case ZYDIS_MNEMONIC_POPA:
            case ZYDIS_MNEMONIC_POPAD:
                return true;
            default:
                break;
            }
            // Far calls, jumps and returns.
            return instruction.meta.branch_type == ZYDIS_BRANCH_TYPE_FAR;
        }

        // Whether code at address decodes, as a start that nothing found yet covers, up to
        // what ends it or to code already found: else it is no start.
        bool trial(Address address) const
        {
            Address at = address;
            for (std::size_t count = 0; count < 4096; count++)
            {
                const auto located = locate(at);
                if (!located)
                {
                    return false;
                }
                const Byte state = m_Sections[located->first].State[located->second];
                if (state == Byte::Start)
                {
                    return count != 0;
                }
                if (state != Byte::Unknown)
                {
                    return false;
                }
                Decoded decoded;
                if (!decode(at, decoded))
                {
                    return false;
                }
                const ZydisDecodedInstruction& instruction = decoded.Instruction;
                // Privileged instructions and those a compiler does not emit: data, decoded.
                if (instruction.mnemonic == ZYDIS_MNEMONIC_INVALID || (instruction.attributes & ZYDIS_ATTRIB_IS_PRIVILEGED) != 0 || neverCompiled(instruction))
                {
                    return false;
                }
                if (ends(instruction))
                {
                    return instruction.mnemonic != ZYDIS_MNEMONIC_INT3 || count != 0;
                }
                at += instruction.length;
            }
            return false;
        }

        // The entries of a jump table at table, while each is code in the section of the
        // jump: marked as data.
        void readTable(Address table, Address jump, std::deque<std::pair<Address, Source>>& work)
        {
            const auto home = locate(jump);
            for (Address at = table;; at += 4)
            {
                const auto located = locate(at);
                if (!located || located->second + 4 > m_Sections[located->first].Data.size())
                {
                    break;
                }
                CodeSection& section = m_Sections[located->first];
                if (section.State[located->second] == Byte::Start || section.State[located->second] == Byte::Interior)
                {
                    break;
                }
                Address target = 0;
                std::memcpy(&target, section.Data.data() + located->second, 4);
                const auto into = locate(target);
                if (!into || !home || into->first != home->first)
                {
                    break;
                }
                for (std::size_t i = 0; i < 4; i++)
                {
                    section.State[located->second + i] = Byte::Data;
                }
                m_TableEntries++;
                m_TableTargets[jump].push_back(target);
                work.push_back({ target, Source::Table });
            }
            m_Tables++;
        }

        void walk(Address root, Source source)
        {
            std::deque<std::pair<Address, Source>> work{ { root, source } };
            while (!work.empty())
            {
                auto [at, from] = work.front();
                work.pop_front();
                for (;;)
                {
                    const auto located = locate(at);
                    if (!located)
                    {
                        break;
                    }
                    CodeSection& section = m_Sections[located->first];
                    const Byte state = section.State[located->second];
                    if (state == Byte::Interior)
                    {
                        m_Overlaps[static_cast<std::size_t>(from)]++;
                        break;
                    }
                    if (state != Byte::Unknown)
                    {
                        break;
                    }
                    Decoded decoded;
                    if (!decode(at, decoded))
                    {
                        m_Invalid[static_cast<std::size_t>(from)]++;
                        break;
                    }
                    const ZydisDecodedInstruction& instruction = decoded.Instruction;
                    if (located->second + instruction.length > section.Data.size())
                    {
                        break;
                    }
                    section.State[located->second] = Byte::Start;
                    section.From[located->second] = from;
                    for (std::size_t i = 1; i < instruction.length; i++)
                    {
                        section.State[located->second + i] = Byte::Interior;
                    }
                    const ZydisDecodedOperand& first = decoded.Operands[0];
                    const bool relative = instruction.operand_count_visible > 0 && first.type == ZYDIS_OPERAND_TYPE_IMMEDIATE && first.imm.is_relative;
                    const Address next = at + instruction.length;
                    const Address target = relative ? next + static_cast<Address>(first.imm.value.s) : 0;
                    if (instruction.meta.category == ZYDIS_CATEGORY_COND_BR && relative)
                    {
                        work.push_back({ target, from });
                    }
                    if (instruction.mnemonic == ZYDIS_MNEMONIC_CALL && relative)
                    {
                        m_Functions.insert(target);
                        work.push_back({ target, from });
                    }
                    if (instruction.mnemonic == ZYDIS_MNEMONIC_JMP)
                    {
                        if (relative)
                        {
                            work.push_back({ target, from });
                        }
                        else if (first.type == ZYDIS_OPERAND_TYPE_MEMORY && first.mem.base == ZYDIS_REGISTER_NONE && first.mem.index != ZYDIS_REGISTER_NONE && first.mem.scale == 4)
                        {
                            readTable(static_cast<Address>(first.mem.disp.value), at, work);
                        }
                        break;
                    }
                    if (ends(instruction))
                    {
                        break;
                    }
                    at = next;
                }
            }
        }

        const bjit::XBEImage& m_Image;
        ZydisDecoder m_Decoder{};
        ZydisFormatter m_Formatter{};
        std::vector<CodeSection> m_Sections;
        std::set<Address> m_Functions;
        std::array<std::uint64_t, 4> m_Invalid{};
        std::array<std::uint64_t, 4> m_Overlaps{};
        std::uint64_t m_Tables = 0;
        std::uint64_t m_TableEntries = 0;
        // The starts found by pointer or padding, which are functions as call targets are.
        std::set<Address> m_Roots;
        // Each jump through a table, by its address: the table's entries.
        std::map<Address, std::vector<Address>> m_TableTargets;
    };

    std::string percent(std::uint64_t part, std::uint64_t whole)
    {
        if (whole == 0)
        {
            return "0";
        }
        return std::format("{:.3f}", static_cast<double>(part) * 100.0 / static_cast<double>(whole));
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

    // A markdown cell: its pipes escaped.
    std::string cell(std::string_view text)
    {
        std::string out;
        for (const char c : text)
        {
            if (c == '|')
            {
                out += "\\|";
            }
            else
            {
                out += c;
            }
        }
        return out;
    }

    void Inventory::write(const std::filesystem::path& folder)
    {
        std::filesystem::create_directories(folder / "forms");
        std::map<std::string, FormTally> forms;
        std::map<std::string, NameTally> mnemonics;
        std::map<std::string, NameTally> extensions;
        std::map<std::string, NameTally> sets;
        std::map<std::string, NameTally> categories;
        std::map<std::string, NameTally> operands;
        std::map<std::string, NameTally> prefixes;
        std::uint64_t total = 0;
        std::vector<std::array<std::uint64_t, 4>> codeBytes(m_Sections.size());
        std::vector<std::uint64_t> instructionCount(m_Sections.size());
        std::ofstream csv(folder / "instructions.csv");
        std::println(csv, "address,section,found by,length,bytes,text,form,mnemonic,extension,set,category,flags read,flags written,x87 stack");
        for (std::size_t index = 0; index < m_Sections.size(); index++)
        {
            const CodeSection& section = m_Sections[index];
            for (std::size_t offset = 0; offset < section.Data.size(); offset++)
            {
                if (section.State[offset] != Byte::Start)
                {
                    continue;
                }
                const Address at = section.Start + static_cast<Address>(offset);
                Decoded decoded;
                decode(at, decoded);
                const ZydisDecodedInstruction& instruction = decoded.Instruction;
                const auto source = static_cast<std::size_t>(section.From[offset]);
                codeBytes[index][source] += instruction.length;
                instructionCount[index]++;
                total++;
                std::vector<std::string> shapes;
                const std::string form = formOf(decoded, &shapes);
                const std::string mnemonic = ZydisMnemonicGetString(instruction.mnemonic);
                const std::string extension = ZydisISAExtGetString(instruction.meta.isa_ext);
                const std::string set = ZydisISASetGetString(instruction.meta.isa_set);
                const std::string category = ZydisCategoryGetString(instruction.meta.category);
                ZydisAccessedFlagsMask read = 0;
                ZydisAccessedFlagsMask written = 0;
                ZydisAccessedFlagsMask undefined = 0;
                if (instruction.cpu_flags != nullptr)
                {
                    read = instruction.cpu_flags->tested;
                    written = instruction.cpu_flags->modified | instruction.cpu_flags->set_0 | instruction.cpu_flags->set_1;
                    undefined = instruction.cpu_flags->undefined;
                }
                std::string reads = cpuFlags(read);
                std::string writes = cpuFlags(written);
                if (instruction.fpu_flags != nullptr)
                {
                    const std::string fpuRead = fpuFlags(instruction.fpu_flags->tested);
                    const std::string fpuWritten = fpuFlags(instruction.fpu_flags->modified | instruction.fpu_flags->set_0 | instruction.fpu_flags->set_1 | instruction.fpu_flags->undefined);
                    reads += reads.empty() || fpuRead.empty() ? fpuRead : " " + fpuRead;
                    writes += writes.empty() || fpuWritten.empty() ? fpuWritten : " " + fpuWritten;
                }
                const std::string stack(stackEffect(instruction.mnemonic));

                FormTally& tally = forms[form];
                if (tally.Count == 0)
                {
                    tally.Mnemonic = mnemonic;
                    tally.Extension = extension;
                    tally.Set = set;
                    tally.Category = category;
                    tally.Reads = reads;
                    tally.Writes = writes;
                    tally.Undefined = cpuFlags(undefined);
                    tally.Stack = stack;
                }
                tally.Count++;
                tally.Sections[index]++;
                tally.Sources[source]++;
                if (tally.Examples.size() < 4)
                {
                    tally.Examples.push_back(at);
                }
                const auto name = [&](std::map<std::string, NameTally>& tallies, const std::string& key)
                {
                    NameTally& named = tallies[key];
                    named.Count++;
                    named.Forms.insert(form);
                    named.Mnemonics.insert(mnemonic);
                    named.Extensions.insert(extension);
                    named.Categories.insert(category);
                    named.Sections[index]++;
                };
                name(mnemonics, mnemonic);
                name(extensions, extension);
                name(sets, set);
                name(categories, category);
                for (const std::string& shape : shapes)
                {
                    name(operands, shape);
                }
                std::string prefix;
                for (std::size_t i = 0; i < instruction.raw.prefix_count; i++)
                {
                    prefix += std::format("{}{:02X}", prefix.empty() ? "" : " ", instruction.raw.prefixes[i].value);
                }
                if (!prefix.empty())
                {
                    name(prefixes, prefix);
                }

                char text[256];
                ZydisFormatterFormatInstruction(&m_Formatter, &instruction, decoded.Operands.data(), instruction.operand_count_visible, text, sizeof(text), at, nullptr);
                std::string bytes;
                for (std::size_t i = 0; i < instruction.length; i++)
                {
                    bytes += std::format("{:02X}", static_cast<std::uint8_t>(section.Data[offset + i]));
                }
                std::println(csv, "0x{:08X},{},{},{},{},\"{}\",\"{}\",{},{},{},{},{},{},{}", at, section.Name, SourceNames[source], instruction.length, bytes, text, form, mnemonic, extension, set, category, reads, writes, stack);
            }
        }

        const auto sectionsText = [&](const SectionCounts& counts)
        {
            std::string text;
            for (const auto& [index, count] : counts)
            {
                text += std::format("{}{} {}", text.empty() ? "" : ", ", m_Sections[index].Name, count);
            }
            return text;
        };
        const auto ranked = [](const auto& tallies)
        {
            std::vector<const typename std::remove_cvref_t<decltype(tallies)>::value_type*> order;
            for (const auto& entry : tallies)
            {
                order.push_back(&entry);
            }
            std::ranges::sort(order, [](const auto* a, const auto* b)
            {
                if (a->second.Count != b->second.Count)
                {
                    return a->second.Count > b->second.Count;
                }
                return a->first < b->first;
            });
            return order;
        };

        // Forms, all and by ISA extension.
        const auto formTable = [&](std::ofstream& out, std::string_view only)
        {
            std::println(out, "| form | count | % | mnemonic | extension | ISA set | category | flags read | flags written | flags undefined | x87 stack | sections | found by | examples |");
            std::println(out, "| --- | ---: | ---: | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |");
            for (const auto* entry : ranked(forms))
            {
                const FormTally& tally = entry->second;
                if (!only.empty() && tally.Extension != only)
                {
                    continue;
                }
                std::string found;
                for (std::size_t i = 0; i < tally.Sources.size(); i++)
                {
                    if (tally.Sources[i] != 0)
                    {
                        found += std::format("{}{} {}", found.empty() ? "" : ", ", SourceNames[i], tally.Sources[i]);
                    }
                }
                std::string examples;
                for (const Address at : tally.Examples)
                {
                    examples += std::format("{}0x{:08X}", examples.empty() ? "" : " ", at);
                }
                std::println(out, "| `{}` | {} | {} | {} | {} | {} | {} | {} | {} | {} | {} | {} | {} | {} |", cell(entry->first), tally.Count, percent(tally.Count, total), tally.Mnemonic, tally.Extension, tally.Set, tally.Category, tally.Reads, tally.Writes, tally.Undefined, tally.Stack, sectionsText(tally.Sections), found, examples);
            }
        };
        {
            std::ofstream out(folder / "forms.md");
            std::println(out, "# Instruction forms\n\n{} instructions, {} forms. A form is the prefixes, the mnemonic and each visible operand's shape: a register by class and size (by name where the encoding fixes it), memory by size and addressing (ESP and EBP bases by name, `r` another register, `d8`/`d32` the encoded displacement, `abs` an address alone), an immediate by its encoded size.\n", total, forms.size());
            formTable(out, "");
        }
        for (const auto& [extension, tally] : extensions)
        {
            std::ofstream out(folder / "forms" / (extension + ".md"));
            std::println(out, "# {} forms\n\n{} instructions, {} forms.\n", extension, tally.Count, tally.Forms.size());
            formTable(out, extension);
        }

        // Tallies by a name: mnemonics, extensions, ISA sets, categories, operand shapes and
        // prefix bytes.
        const auto nameTable = [&](const std::filesystem::path& file, std::string_view title, const std::map<std::string, NameTally>& tallies, std::string_view what)
        {
            std::ofstream out(folder / file);
            std::println(out, "# {}\n", title);
            std::println(out, "| {} | count | % | forms | mnemonics | extensions | categories | sections |", what);
            std::println(out, "| --- | ---: | ---: | ---: | --- | --- | --- | --- |");
            for (const auto* entry : ranked(tallies))
            {
                const NameTally& tally = entry->second;
                std::println(out, "| `{}` | {} | {} | {} | {} | {} | {} | {} |", cell(entry->first), tally.Count, percent(tally.Count, total), tally.Forms.size(), cell(joined(tally.Mnemonics, 12)), joined(tally.Extensions, 6), joined(tally.Categories, 6), sectionsText(tally.Sections));
            }
        };
        nameTable("mnemonics.md", "Mnemonics", mnemonics, "mnemonic");
        nameTable("extensions.md", "ISA extensions", extensions, "extension");
        nameTable("sets.md", "ISA sets", sets, "ISA set");
        nameTable("categories.md", "Categories", categories, "category");
        nameTable("operands.md", "Operand shapes (each visible operand once; % of instructions)", operands, "operand");
        nameTable("prefixes.md", "Prefix bytes, as encoded in order", prefixes, "prefixes");

        // The summary: the sections and what was found of them, and how.
        std::ofstream out(folder / "summary.md");
        std::println(out, "# Static instruction inventory\n");
        std::println(out, "{} instructions, {} forms, {} mnemonics, {} call targets, {} jump tables of {} entries.\n", total, forms.size(), mnemonics.size(), m_Functions.size(), m_Tables, m_TableEntries);
        std::println(out, "| section | address | bytes | instructions | code bytes | % of section | flow | table | pointer | padding |");
        std::println(out, "| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |");
        for (std::size_t index = 0; index < m_Sections.size(); index++)
        {
            const CodeSection& section = m_Sections[index];
            const std::array<std::uint64_t, 4>& bytes = codeBytes[index];
            const std::uint64_t code = bytes[0] + bytes[1] + bytes[2] + bytes[3];
            std::println(out, "| {} | 0x{:08X} | {} | {} | {} | {} | {} | {} | {} | {} |", section.Name, section.Start, section.Data.size(), instructionCount[index], code, percent(code, section.Data.size()), bytes[0], bytes[1], bytes[2], bytes[3]);
        }
        std::println(out, "\n| found by | paths ended at undecodable bytes | paths ended inside an instruction |");
        std::println(out, "| --- | ---: | ---: |");
        for (std::size_t i = 0; i < SourceNames.size(); i++)
        {
            std::println(out, "| {} | {} | {} |", SourceNames[i], m_Invalid[i], m_Overlaps[i]);
        }
        std::println(out, "\nFound by: flow, from the entry point by direct calls, jumps and branches; table, from a jump table's entries; pointer, from an aligned pointer into code in a section that holds no code; padding, from a 16-byte aligned start after padding. Pointer and padding starts are kept only where they decode, with no privileged instruction, up to what ends them or to code already found.");
        std::println(out, "\n| extension | count | % | forms | mnemonics |");
        std::println(out, "| --- | ---: | ---: | ---: | ---: |");
        for (const auto* entry : ranked(extensions))
        {
            std::println(out, "| {} | {} | {} | {} | {} |", entry->first, entry->second.Count, percent(entry->second.Count, total), entry->second.Forms.size(), entry->second.Mnemonics.size());
        }
        std::println("instructions: {} instructions, {} forms, {} mnemonics, written to {}", total, forms.size(), mnemonics.size(), folder.string());
    }

    // The x87 stack's change by an instruction, as the depth pass follows it.
    struct StackChange
    {
        enum class Kind : std::uint8_t
        {
            None,
            Delta,
            Empty,
            Unknown
        };
        Kind What = Kind::None;
        std::int32_t Delta = 0;
    };

    StackChange stackChange(ZydisMnemonic mnemonic)
    {
        const std::string_view effect = stackEffect(mnemonic);
        if (effect == "push")
        {
            return { StackChange::Kind::Delta, 1 };
        }
        if (effect == "pop")
        {
            return { StackChange::Kind::Delta, -1 };
        }
        if (effect == "pop 2")
        {
            return { StackChange::Kind::Delta, -2 };
        }
        if (mnemonic == ZYDIS_MNEMONIC_FNINIT || mnemonic == ZYDIS_MNEMONIC_FNSAVE || mnemonic == ZYDIS_MNEMONIC_EMMS)
        {
            return { StackChange::Kind::Empty, 0 };
        }
        if (!effect.empty())
        {
            return { StackChange::Kind::Unknown, 0 };
        }
        return {};
    }

    // The deepest x87 register an instruction reads, as its index below the top before the
    // instruction moves the stack, or -1.
    std::int32_t deepestRead(const Decoded& decoded)
    {
        std::int32_t deepest = -1;
        for (std::uint8_t i = 0; i < decoded.Instruction.operand_count; i++)
        {
            const ZydisDecodedOperand& operand = decoded.Operands[i];
            if (operand.type == ZYDIS_OPERAND_TYPE_REGISTER && ZydisRegisterGetClass(operand.reg.value) == ZYDIS_REGCLASS_X87 && (operand.actions & ZYDIS_OPERAND_ACTION_MASK_READ) != 0)
            {
                deepest = std::max(deepest, static_cast<std::int32_t>(operand.reg.value - ZYDIS_REGISTER_ST0));
            }
        }
        return deepest;
    }

    // What a path through a function has of the x87 at an instruction: the stack's depth
    // relative to the function's entry, unknown past what moves it unknowably, and whether
    // MMX state is live, from an MMX register's use to EMMS.
    struct Held
    {
        static constexpr std::int32_t Unknown = INT32_MIN;
        std::int32_t Depth = 0;
        bool MMX = false;

        bool operator==(const Held&) const = default;
    };

    // The most states an instruction is reached with before what follows is followed
    // with the depth unknown: a loop that moves the stack would grow them forever.
    constexpr std::size_t MostStates = 8;

    enum class Callee : std::uint8_t
    {
        Title,
        Named,
        Kernel,
        Indirect
    };

    constexpr std::array<std::string_view, 4> CalleeNames = { "title", "named", "kernel import", "indirect" };

    struct CallSite
    {
        Address At = 0;
        Address Function = 0;
        Held State;
        Address Target = 0;
        Callee Kind = Callee::Title;
        bool Tail = false;
    };

    struct FunctionWalk
    {
        std::int32_t Lowest = 0;
        // The instruction that reaches the lowest.
        Address LowestAt = 0;
        std::map<std::int32_t, std::uint32_t> Returns;
        // A path leaves with what it returns unknown.
        bool ReturnsUnknown = false;
        bool ReturnsMMX = false;
        std::vector<CallSite> Calls;
        std::vector<std::pair<Address, Held>> Branches;
        std::vector<Address> Unknown;
        // Every state each instruction is reached with, by every path.
        std::unordered_map<Address, std::vector<Held>> Seen;
    };

    // The known depths an instruction is reached with, in order.
    std::vector<std::int32_t> knownDepths(const std::vector<Held>& states)
    {
        std::vector<std::int32_t> depths;
        for (const Held& held : states)
        {
            if (held.Depth != Held::Unknown && std::ranges::find(depths, held.Depth) == depths.end())
            {
                depths.push_back(held.Depth);
            }
        }
        std::ranges::sort(depths);
        return depths;
    }

    void Inventory::analyse(const std::filesystem::path& folder, const std::set<Address>& named)
    {
        std::set<Address> entries = m_Functions;
        entries.insert(m_Roots.begin(), m_Roots.end());
        entries.insert(m_Image.entryPoint());
        std::set<Address> imports;
        for (const bjit::XBEKernelImport& import : m_Image.kernelImports())
        {
            imports.insert(import.Slot);
        }
        // Each function's depth at its returns, the most common, and the most it pops of
        // its caller's: by fixpoint, from 0.
        std::unordered_map<Address, std::int32_t> returns;
        std::unordered_map<Address, std::int32_t> consumes;
        std::unordered_map<Address, bool> returnsMMX;
        std::unordered_map<Address, Address> lowestAt;
        const auto calleeOf = [&](const Decoded& decoded, Address next) -> std::pair<Callee, Address>
        {
            const ZydisDecodedOperand& first = decoded.Operands[0];
            if (first.type == ZYDIS_OPERAND_TYPE_IMMEDIATE && first.imm.is_relative)
            {
                const Address target = next + static_cast<Address>(first.imm.value.s);
                return { named.contains(target) ? Callee::Named : Callee::Title, target };
            }
            if (first.type == ZYDIS_OPERAND_TYPE_MEMORY && first.mem.base == ZYDIS_REGISTER_NONE && first.mem.index == ZYDIS_REGISTER_NONE && imports.contains(static_cast<Address>(first.mem.disp.value)))
            {
                return { Callee::Kernel, static_cast<Address>(first.mem.disp.value) };
            }
            return { Callee::Indirect, 0 };
        };
        // Whether a call through a pointer returned a float in ST0: the code after it reads
        // or pops below what it pushed since. The convention calls through pointers with
        // the stack empty, so nothing of the caller's is there to read.
        const auto floatAfter = [&](Address after)
        {
            Address at = after;
            std::int32_t pushed = 0;
            for (int count = 0; count < 64; count++)
            {
                Decoded decoded;
                if (!decode(at, decoded))
                {
                    return false;
                }
                const ZydisDecodedInstruction& instruction = decoded.Instruction;
                const StackChange change = stackChange(instruction.mnemonic);
                if (instruction.mnemonic == ZYDIS_MNEMONIC_CALL || instruction.mnemonic == ZYDIS_MNEMONIC_RET || change.What == StackChange::Kind::Empty || change.What == StackChange::Kind::Unknown)
                {
                    return false;
                }
                if (deepestRead(decoded) >= pushed)
                {
                    return true;
                }
                if (change.What == StackChange::Kind::Delta)
                {
                    pushed += change.Delta;
                    if (pushed < 0)
                    {
                        return true;
                    }
                }
                const ZydisDecodedOperand& first = decoded.Operands[0];
                if (instruction.mnemonic == ZYDIS_MNEMONIC_JMP && first.type == ZYDIS_OPERAND_TYPE_IMMEDIATE && first.imm.is_relative)
                {
                    at = at + instruction.length + static_cast<Address>(first.imm.value.s);
                    continue;
                }
                if (instruction.mnemonic == ZYDIS_MNEMONIC_JMP || ends(instruction))
                {
                    return false;
                }
                at += instruction.length;
            }
            return false;
        };
        const auto walkFunction = [&](Address entry)
        {
            FunctionWalk result;
            const auto lower = [&](std::int32_t depth, Address at)
            {
                if (depth < result.Lowest)
                {
                    result.Lowest = depth;
                    result.LowestAt = at;
                }
            };
            std::deque<std::pair<Address, Held>> work{ { entry, Held{} } };
            while (!work.empty())
            {
                auto [at, held] = work.front();
                work.pop_front();
                for (;;)
                {
                    const auto located = locate(at);
                    if (!located || m_Sections[located->first].State[located->second] != Byte::Start)
                    {
                        break;
                    }
                    std::vector<Held>& states = result.Seen[at];
                    if (states.size() >= MostStates && std::ranges::find(states, held) == states.end())
                    {
                        held.Depth = Held::Unknown;
                    }
                    if (std::ranges::find(states, held) != states.end())
                    {
                        break;
                    }
                    states.push_back(held);
                    Decoded decoded;
                    decode(at, decoded);
                    const ZydisDecodedInstruction& instruction = decoded.Instruction;
                    const Address next = at + instruction.length;
                    for (std::uint8_t i = 0; i < instruction.operand_count; i++)
                    {
                        const ZydisDecodedOperand& operand = decoded.Operands[i];
                        if (operand.type == ZYDIS_OPERAND_TYPE_REGISTER && ZydisRegisterGetClass(operand.reg.value) == ZYDIS_REGCLASS_MMX)
                        {
                            held.MMX = true;
                        }
                    }
                    const StackChange change = stackChange(instruction.mnemonic);
                    // What it reads below what this function pushed is its caller's.
                    if (const std::int32_t deepest = deepestRead(decoded); deepest >= 0 && held.Depth != Held::Unknown)
                    {
                        lower(held.Depth - deepest - 1, at);
                    }
                    if (instruction.mnemonic == ZYDIS_MNEMONIC_EMMS)
                    {
                        held.MMX = false;
                    }
                    if (change.What == StackChange::Kind::Empty)
                    {
                        held.Depth = 0;
                    }
                    else if (change.What == StackChange::Kind::Unknown)
                    {
                        held.Depth = Held::Unknown;
                        result.Unknown.push_back(at);
                    }
                    else if (change.What == StackChange::Kind::Delta && held.Depth != Held::Unknown)
                    {
                        held.Depth += change.Delta;
                        lower(held.Depth, at);
                    }
                    if (instruction.mnemonic == ZYDIS_MNEMONIC_CALL)
                    {
                        const auto [kind, target] = calleeOf(decoded, next);
                        result.Calls.push_back({ .At = at, .Function = entry, .State = held, .Target = target, .Kind = kind, .Tail = false });
                        if (kind == Callee::Title || kind == Callee::Named)
                        {
                            if (returns[target] == Held::Unknown && held.Depth != Held::Unknown)
                            {
                                // What the callee returns is not known. Called with arguments this
                                // function pushed, by the convention it consumes what it reads, and
                                // returned a float where what follows reads it; reading past them, it
                                // works on this function's caller's entries, and the depth is not known.
                                lower(held.Depth - consumes[target], at);
                                if (held.Depth >= consumes[target])
                                {
                                    held.Depth += -consumes[target] + (floatAfter(next) ? 1 : 0);
                                }
                                else
                                {
                                    held.Depth = Held::Unknown;
                                }
                            }
                            else if (held.Depth != Held::Unknown)
                            {
                                // What the callee consumes of the stack, it may consume of this function's caller's.
                                lower(held.Depth - consumes[target], at);
                                held.Depth += returns[target];
                            }
                            held.MMX = held.MMX || returnsMMX[target];
                        }
                        else if (kind == Callee::Indirect && held.Depth != Held::Unknown && floatAfter(next))
                        {
                            held.Depth += 1;
                        }
                        at = next;
                        continue;
                    }
                    if (instruction.mnemonic == ZYDIS_MNEMONIC_RET)
                    {
                        if (held.Depth != Held::Unknown)
                        {
                            result.Returns[held.Depth]++;
                        }
                        else
                        {
                            result.ReturnsUnknown = true;
                        }
                        result.ReturnsMMX = result.ReturnsMMX || held.MMX;
                        break;
                    }
                    if (instruction.meta.category == ZYDIS_CATEGORY_COND_BR || instruction.mnemonic == ZYDIS_MNEMONIC_JMP)
                    {
                        if (held.Depth != 0)
                        {
                            result.Branches.emplace_back(at, held);
                        }
                    }
                    if (instruction.mnemonic == ZYDIS_MNEMONIC_JMP)
                    {
                        const auto [kind, target] = calleeOf(decoded, next);
                        if (const auto table = m_TableTargets.find(at); table != m_TableTargets.end())
                        {
                            for (const Address entryOf : table->second)
                            {
                                work.emplace_back(entryOf, held);
                            }
                        }
                        else if (kind == Callee::Title && target != entry && !entries.contains(target))
                        {
                            at = target;
                            continue;
                        }
                        else if (kind != Callee::Indirect || decoded.Operands[0].type == ZYDIS_OPERAND_TYPE_MEMORY)
                        {
                            // A jump to another function, or through an import: a tail call.
                            result.Calls.push_back({ .At = at, .Function = entry, .State = held, .Target = target, .Kind = kind, .Tail = true });
                            // Through a pointer, by a function that reads its caller's entries,
                            // what comes back is not known: the target consumes some of them.
                            const bool summarised = kind == Callee::Title || kind == Callee::Named;
                            const bool unknowable = held.Depth == Held::Unknown || (summarised && returns[target] == Held::Unknown) || (!summarised && result.Lowest < 0);
                            if (unknowable)
                            {
                                result.ReturnsUnknown = true;
                            }
                            else
                            {
                                result.Returns[held.Depth + (summarised ? returns[target] : 0)]++;
                            }
                        }
                        break;
                    }
                    if (instruction.meta.category == ZYDIS_CATEGORY_COND_BR)
                    {
                        const ZydisDecodedOperand& first = decoded.Operands[0];
                        if (first.type == ZYDIS_OPERAND_TYPE_IMMEDIATE && first.imm.is_relative)
                        {
                            work.emplace_back(next + static_cast<Address>(first.imm.value.s), held);
                        }
                    }
                    if (ends(instruction))
                    {
                        break;
                    }
                    at = next;
                }
            }
            return result;
        };
        std::size_t rounds = 0;
        for (bool changed = true; changed && rounds < 12; rounds++)
        {
            changed = false;
            for (const Address entry : entries)
            {
                const FunctionWalk walked = walkFunction(entry);
                std::int32_t value = 0;
                std::uint32_t most = 0;
                for (const auto& [depth, count] : walked.Returns)
                {
                    if (count > most)
                    {
                        value = depth;
                        most = count;
                    }
                }
                // The x87 holds 8 entries: a summary past them is a model's error, recursion
                // growing it round by round, and is not followed.
                std::int32_t consumed = -walked.Lowest;
                if (walked.Returns.empty() && walked.ReturnsUnknown)
                {
                    value = Held::Unknown;
                }
                if ((value != Held::Unknown && (value < -8 || value > 8)) || consumed > 8)
                {
                    value = Held::Unknown;
                    consumed = 0;
                }
                if (returns[entry] != value || consumes[entry] != consumed || returnsMMX[entry] != walked.ReturnsMMX)
                {
                    returns[entry] = value;
                    consumes[entry] = consumed;
                    lowestAt[entry] = walked.LowestAt;
                    returnsMMX[entry] = walked.ReturnsMMX;
                    changed = true;
                }
            }
        }

        // Each call site, with every state the paths reach it with.
        struct Site
        {
            CallSite Call;
            std::vector<Held> States;
        };

        // A function's instructions reached with more than one depth, and those depths.
        struct Spread
        {
            std::uint64_t Instructions = 0;
            std::set<std::int32_t> Depths;
        };

        std::map<Address, Site> sites;
        std::map<std::int32_t, std::uint64_t> branchDepths;
        std::set<Address> unknown;
        std::unordered_map<Address, std::pair<Address, std::vector<Held>>> at;
        std::map<Address, Spread> spreads;
        std::map<Address, std::pair<Address, std::vector<Held>>> mixed;
        for (const Address entry : entries)
        {
            FunctionWalk walked = walkFunction(entry);
            for (const CallSite& call : walked.Calls)
            {
                Site& site = sites[call.At];
                if (site.States.empty())
                {
                    site.Call = call;
                }
                if (std::ranges::find(site.States, call.State) == site.States.end())
                {
                    site.States.push_back(call.State);
                }
            }
            for (const auto& [address, held] : walked.Branches)
            {
                branchDepths[held.Depth]++;
            }
            unknown.insert(walked.Unknown.begin(), walked.Unknown.end());
            for (const auto& [address, states] : walked.Seen)
            {
                at.try_emplace(address, entry, states);
                if (const std::vector<std::int32_t> depths = knownDepths(states); depths.size() > 1)
                {
                    Spread& spread = spreads[entry];
                    spread.Instructions++;
                    spread.Depths.insert(depths.begin(), depths.end());
                }
                const bool both = std::ranges::any_of(states, [](const Held& held)
                {
                    return held.MMX && held.Depth != 0 && held.Depth != Held::Unknown;
                });
                if (both)
                {
                    mixed.try_emplace(address, entry, states);
                }
            }
        }
        const auto text = [&](Address address)
        {
            Decoded decoded;
            if (!decode(address, decoded))
            {
                return std::string("?");
            }
            char buffer[256];
            ZydisFormatterFormatInstruction(&m_Formatter, &decoded.Instruction, decoded.Operands.data(), decoded.Instruction.operand_count_visible, buffer, sizeof(buffer), address, nullptr);
            return std::string(buffer);
        };
        const auto depthText = [](std::int32_t depth)
        {
            return depth == Held::Unknown ? std::string("?") : std::format("{}", depth);
        };
        // Entries live at a call, in one of its states, beyond those its callee consumes.
        const auto beyond = [&](const CallSite& call, const Held& held)
        {
            if (held.Depth == Held::Unknown)
            {
                return 0;
            }
            const bool known = call.Kind == Callee::Title || call.Kind == Callee::Named;
            return held.Depth - (known ? consumes[call.Target] : 0);
        };
        const auto mostBeyond = [&](const Site& site)
        {
            std::int32_t most = 0;
            for (const Held& held : site.States)
            {
                most = std::max(most, beyond(site.Call, held));
            }
            return most;
        };
        const auto statesText = [&](const std::vector<Held>& states)
        {
            std::vector<std::string> parts;
            for (const Held& held : states)
            {
                std::string part = depthText(held.Depth) + (held.MMX ? " MMX" : "");
                if (std::ranges::find(parts, part) == parts.end())
                {
                    parts.push_back(std::move(part));
                }
            }
            std::ranges::sort(parts);
            std::string line;
            for (const std::string& part : parts)
            {
                line += (line.empty() ? "" : ", ") + part;
            }
            return line;
        };
        const auto anyMMX = [](const std::vector<Held>& states)
        {
            return std::ranges::any_of(states, &Held::MMX);
        };
        const auto anyUnknown = [](const std::vector<Held>& states)
        {
            return std::ranges::any_of(states, [](const Held& held)
            {
                return held.Depth == Held::Unknown;
            });
        };

        std::ofstream out(folder / "depth.md");
        std::println(out, "# x87 and MMX state at calls, returns and branches\n");
        std::println(out, "Every function, a call target or a start found by pointer or padding, is walked from its entry, the x87 stack's depth followed relative to it: the i386 convention enters a function with the stack empty. A function consumes the entries below 0 it reaches (an argument in ST0) and returns the depth most of its returns have (1 for a float in ST0). MMX state is live from a use of an MMX register to EMMS. Fixpoint after {} rounds over {} functions.\n", rounds, entries.size());
        std::map<std::int32_t, std::uint64_t> returning;
        std::map<std::int32_t, std::uint64_t> consuming;
        std::uint64_t mmxReturning = 0;
        for (const Address entry : entries)
        {
            returning[returns[entry]]++;
            consuming[consumes[entry]]++;
            mmxReturning += returnsMMX[entry] ? 1 : 0;
        }
        std::println(out, "| functions by | value: count |");
        std::println(out, "| --- | --- |");
        const auto distribution = [](const std::map<std::int32_t, std::uint64_t>& counts)
        {
            std::string line;
            for (const auto& [value, count] : counts)
            {
                line += std::format("{}{}: {}", line.empty() ? "" : ", ", value == Held::Unknown ? std::string("?") : std::format("{:+d}", value), count);
            }
            return line;
        };
        std::println(out, "| depth returned | {} |", distribution(returning));
        std::println(out, "| entries consumed | {} |", distribution(consuming));
        std::println(out, "| returning with MMX live | {} |", mmxReturning);
        std::println(out, "\nFunctions that return other than an empty stack, or consume their caller's entries: +1 is a float in ST0.\n");
        std::println(out, "| function | returns | consumes | instruction | deepest at |");
        std::println(out, "| --- | ---: | ---: | --- | --- |");
        for (const Address entry : entries)
        {
            if (returns[entry] != 0 || consumes[entry] != 0)
            {
                const Address deepest = lowestAt[entry];
                std::println(out, "| 0x{:08X} | {} | {} | `{}` | {} |", entry, depthText(returns[entry]), consumes[entry], cell(text(entry)), deepest != 0 ? std::format("0x{:08X} `{}`", deepest, cell(text(deepest))) : std::string(""));
            }
        }

        std::array<std::uint64_t, 4> byKind{};
        std::array<std::uint64_t, 4> liveByKind{};
        std::array<std::uint64_t, 4> mmxByKind{};
        std::array<std::uint64_t, 4> spreadByKind{};
        std::array<std::uint64_t, 4> unknownByKind{};
        for (const auto& [address, site] : sites)
        {
            const auto kind = static_cast<std::size_t>(site.Call.Kind);
            byKind[kind]++;
            liveByKind[kind] += mostBeyond(site) > 0 ? 1 : 0;
            mmxByKind[kind] += anyMMX(site.States) ? 1 : 0;
            spreadByKind[kind] += knownDepths(site.States).size() > 1 ? 1 : 0;
            unknownByKind[kind] += anyUnknown(site.States) ? 1 : 0;
        }
        std::println(out, "\n## Calls\n");
        std::println(out, "Each call site once, with every state any path reaches it with.\n");
        std::println(out, "| callee | call sites | x87 entries live beyond what the callee consumes | MMX live | reached with more than one depth | reached with the depth unknown |");
        std::println(out, "| --- | ---: | ---: | ---: | ---: | ---: |");
        for (std::size_t kind = 0; kind < CalleeNames.size(); kind++)
        {
            std::println(out, "| {} | {} | {} | {} | {} | {} |", CalleeNames[kind], byKind[kind], liveByKind[kind], mmxByKind[kind], spreadByKind[kind], unknownByKind[kind]);
        }
        std::println(out, "\nEvery call with x87 entries live beyond what its callee consumes, with MMX live, or, to a callee not the title's, reached with more than one depth or the depth unknown:\n");
        std::println(out, "| site | function | states | live beyond | callee | kind | instruction |");
        std::println(out, "| --- | --- | --- | ---: | --- | --- | --- |");
        for (const auto& [address, site] : sites)
        {
            const bool host = site.Call.Kind != Callee::Title;
            const bool uncertain = knownDepths(site.States).size() > 1 || anyUnknown(site.States);
            if (mostBeyond(site) <= 0 && !anyMMX(site.States) && !(host && uncertain))
            {
                continue;
            }
            const std::string callee = site.Call.Target != 0 ? std::format("0x{:08X}", site.Call.Target) : std::string("");
            std::println(out, "| 0x{:08X} | 0x{:08X} | {} | {} | {} | {}{} | `{}` |", address, site.Call.Function, statesText(site.States), mostBeyond(site), callee, CalleeNames[static_cast<std::size_t>(site.Call.Kind)], site.Call.Tail ? ", tail" : "", cell(text(address)));
        }

        std::println(out, "\n## Named addresses\n");
        if (named.empty())
        {
            std::println(out, "None given: see --named.");
        }
        else
        {
            std::println(out, "| address | function | states | MMX | instruction |");
            std::println(out, "| --- | --- | ---: | --- | --- |");
            std::uint64_t outside = 0;
            for (const Address address : named)
            {
                const auto found = at.find(address);
                if (found == at.end())
                {
                    outside++;
                    continue;
                }
                const auto& [function, states] = found->second;
                const bool live = anyMMX(states) || std::ranges::any_of(states, [](const Held& held)
                {
                    return held.Depth != 0;
                });
                std::println(out, "| 0x{:08X} | 0x{:08X} | {}{} | {} | `{}` |", address, function, statesText(states), live ? " **live**" : "", anyMMX(states) ? "yes" : "", cell(text(address)));
            }
            std::println(out, "\n{} of {} named addresses are in no walked function (data, or code not reached).", outside, named.size());
        }

        std::println(out, "\n## Branches and joins\n");
        std::println(out, "Branches taken or passed with the depth not 0, by depth (negative within a function that consumes its caller's entries): {}\n", distribution(branchDepths));
        std::println(out, "Instructions reached with x87 entries and MMX both live: {}\n", mixed.size());
        std::println(out, "| address | function | states | instruction |");
        std::println(out, "| --- | --- | --- | --- |");
        for (const auto& [address, found] : mixed)
        {
            std::println(out, "| 0x{:08X} | 0x{:08X} | {} | `{}` |", address, found.first, statesText(found.second), cell(text(address)));
        }
        std::uint64_t spread = 0;
        for (const auto& [function, found] : spreads)
        {
            spread += found.Instructions;
        }
        std::println(out, "\nInstructions reached with more than one depth: {}, in {} functions\n", spread, spreads.size());
        std::println(out, "| function | instructions | depths |");
        std::println(out, "| --- | ---: | --- |");
        for (const auto& [function, found] : spreads)
        {
            std::string depths;
            for (const std::int32_t depth : found.Depths)
            {
                depths += std::format("{}{}", depths.empty() ? "" : ", ", depth);
            }
            std::println(out, "| 0x{:08X} | {} | {} |", function, found.Instructions, depths);
        }
        std::println(out, "\nInstructions that leave the depth unknown: {}\n", unknown.size());
        for (const Address address : unknown)
        {
            std::println(out, "- 0x{:08X} `{}`", address, cell(text(address)));
        }
        writeExceptions(folder, [&](Address address) -> Address
        {
            const auto found = at.find(address);
            return found != at.end() ? found->second.first : 0;
        });

        const auto sum = [](const std::array<std::uint64_t, 4>& counts)
        {
            return counts[0] + counts[1] + counts[2] + counts[3];
        };
        std::println("depth: {} functions, {} call sites, {} with x87 entries live beyond the callee's, {} with MMX live; host-side ({} named, {} kernel, {} indirect) reached with more than one depth: {}, depth unknown: {}; {} instructions with x87 and MMX both live; written to {}", entries.size(), sites.size(), sum(liveByKind), sum(mmxByKind), byKind[1], byKind[2], byKind[3], spreadByKind[1] + spreadByKind[2] + spreadByKind[3], unknownByKind[1] + unknownByKind[2] + unknownByKind[3], mixed.size(), (folder / "depth.md").string());
    }

    void Inventory::writeExceptions(const std::filesystem::path& folder, const std::function<Address(Address)>& functionOf)
    {
        // The kinds of site, in the order x87.md has them.
        enum class Kind : std::uint8_t
        {
            ControlWord,
            VectorControl,
            Integer64,
            Float80,
            State,
            Count
        };
        constexpr std::array<std::string_view, static_cast<std::size_t>(Kind::Count)> Titles = {
            "The x87 control word loaded: FLDCW, FLDENV, FRSTOR, FXRSTOR",
            "MXCSR loaded: LDMXCSR, FXRSTOR",
            "64-bit integers through the x87: FILD, FIST, FISTP, FISTTP of 8 bytes, exact on the x87 and not in an f64 past 2^53",
            "80-bit memory: FLD, FSTP, FBLD, FBSTP of 10 bytes",
            "The x87's state as the hardware has it: TOP, tags, the whole environment"
        };
        const auto kindOf = [](const Decoded& decoded) -> std::optional<Kind>
        {
            const ZydisDecodedInstruction& instruction = decoded.Instruction;
            switch (instruction.mnemonic)
            {
            case ZYDIS_MNEMONIC_FLDCW:
            case ZYDIS_MNEMONIC_FLDENV:
            case ZYDIS_MNEMONIC_FRSTOR:
                return Kind::ControlWord;
            case ZYDIS_MNEMONIC_LDMXCSR:
            case ZYDIS_MNEMONIC_FXRSTOR:
                return Kind::VectorControl;
            case ZYDIS_MNEMONIC_FNSAVE:
            case ZYDIS_MNEMONIC_FNSTENV:
            case ZYDIS_MNEMONIC_FXSAVE:
            case ZYDIS_MNEMONIC_FINCSTP:
            case ZYDIS_MNEMONIC_FDECSTP:
            case ZYDIS_MNEMONIC_FFREE:
            case ZYDIS_MNEMONIC_FFREEP:
            case ZYDIS_MNEMONIC_FXAM:
                return Kind::State;
            case ZYDIS_MNEMONIC_FBLD:
            case ZYDIS_MNEMONIC_FBSTP:
                return Kind::Float80;
            default:
                break;
            }
            const ZydisDecodedOperand& first = decoded.Operands[0];
            if (first.type != ZYDIS_OPERAND_TYPE_MEMORY)
            {
                return std::nullopt;
            }
            const bool integer = instruction.mnemonic == ZYDIS_MNEMONIC_FILD || instruction.mnemonic == ZYDIS_MNEMONIC_FIST || instruction.mnemonic == ZYDIS_MNEMONIC_FISTP || instruction.mnemonic == ZYDIS_MNEMONIC_FISTTP;
            if (integer && first.size == 64)
            {
                return Kind::Integer64;
            }
            const bool floating = instruction.mnemonic == ZYDIS_MNEMONIC_FLD || instruction.mnemonic == ZYDIS_MNEMONIC_FSTP;
            if (floating && first.size == 80)
            {
                return Kind::Float80;
            }
            return std::nullopt;
        };
        const auto textOf = [&](Address address)
        {
            Decoded decoded;
            if (!decode(address, decoded))
            {
                return std::string("?");
            }
            char buffer[256];
            ZydisFormatterFormatInstruction(&m_Formatter, &decoded.Instruction, decoded.Operands.data(), decoded.Instruction.operand_count_visible, buffer, sizeof(buffer), address, nullptr);
            return std::string(buffer);
        };

        struct Site
        {
            Address At = 0;
            Address Function = 0;
            // The instructions before it, in its section: what it loads is usually built there.
            std::vector<Address> Before;
        };

        std::array<std::vector<Site>, static_cast<std::size_t>(Kind::Count)> sites;
        std::map<std::string, std::uint64_t> stateCounts;
        constexpr std::size_t BeforeCount = 4;
        for (const CodeSection& section : m_Sections)
        {
            std::deque<Address> recent;
            for (std::size_t offset = 0; offset < section.Data.size(); offset++)
            {
                if (section.State[offset] != Byte::Start)
                {
                    continue;
                }
                const Address at = section.Start + static_cast<Address>(offset);
                Decoded decoded;
                decode(at, decoded);
                if (const std::optional<Kind> kind = kindOf(decoded))
                {
                    sites[static_cast<std::size_t>(*kind)].push_back({ .At = at, .Function = functionOf(at), .Before = { recent.begin(), recent.end() } });
                    if (*kind == Kind::State)
                    {
                        stateCounts[ZydisMnemonicGetString(decoded.Instruction.mnemonic)]++;
                    }
                }
                recent.push_back(at);
                if (recent.size() > BeforeCount)
                {
                    recent.pop_front();
                }
            }
        }

        std::ofstream out(folder / "x87.md");
        std::println(out, "# What the x87 as f64 does not keep exactly\n");
        std::println(out, "The guest's control word starts as 0x027F, 53-bit precision, where f64 arithmetic gives the x87's results but for the exponent's range. These sites are where it does not: other control words, 64-bit integers, 80-bit memory, and the hardware's own state. Each with its function (0 where no walked function reaches it) and the instructions before it.\n");
        std::println(out, "| kind | sites |");
        std::println(out, "| --- | ---: |");
        for (std::size_t kind = 0; kind < sites.size(); kind++)
        {
            std::println(out, "| {} | {} |", Titles[kind], sites[kind].size());
        }
        std::string states;
        for (const auto& [mnemonic, count] : stateCounts)
        {
            states += std::format("{}{} {}", states.empty() ? "" : ", ", mnemonic, count);
        }
        std::println(out, "\nOf the state's: {}\n", states);
        for (std::size_t kind = 0; kind < sites.size(); kind++)
        {
            std::println(out, "## {}\n", Titles[kind]);
            if (sites[kind].empty())
            {
                std::println(out, "None.\n");
                continue;
            }
            std::println(out, "| site | function | instruction | before it |");
            std::println(out, "| --- | --- | --- | --- |");
            for (const Site& site : sites[kind])
            {
                std::string before;
                for (const Address address : site.Before)
                {
                    before += std::format("{}`{}`", before.empty() ? "" : "; ", cell(textOf(address)));
                }
                std::println(out, "| 0x{:08X} | 0x{:08X} | `{}` | {} |", site.At, site.Function, cell(textOf(site.At)), before);
            }
            std::println(out, "");
        }
        std::println("x87: control word loads {}, MXCSR loads {}, 64-bit integers {}, 80-bit memory {}, state {}; written to {}", sites[0].size(), sites[1].size(), sites[2].size(), sites[3].size(), sites[4].size(), (folder / "x87.md").string());
    }

}

int main(int argc, char** argv)
{
    try
    {
        Options options;
        for (int index = 1; index < argc; index++)
        {
            const std::string_view argument = argv[index];
            if (argument.starts_with("--out="))
            {
                options.Out = argument.substr(6);
            }
            else if (argument.starts_with("--named="))
            {
                options.Named = argument.substr(8);
            }
            else if (!argument.starts_with("--") && options.Image.empty())
            {
                options.Image = argument;
            }
            else
            {
                std::println(stderr, "bJITInstructions: unknown option {}", argument);
                return EXIT_FAILURE;
            }
        }
        if (options.Image.empty())
        {
            std::println("usage: bJITInstructions <default.xbe> [--out=FOLDER] [--named=FILE]");
            std::println("  --named   addresses, 0xXXXXXXXX or guest_XXXXXXXX, whose x87 and MMX state depth.md reports");
            return EXIT_FAILURE;
        }
        auto image = bjit::XBEImage::open(options.Image);
        if (!image)
        {
            std::println(stderr, "bJITInstructions: {}", image.error().Message);
            return EXIT_FAILURE;
        }
        Inventory inventory(*image);
        inventory.discover();
        inventory.write(options.Out);
        std::set<Address> named;
        if (options.Named)
        {
            std::ifstream in(*options.Named);
            std::string word;
            while (in >> word)
            {
                for (const std::string_view prefix : { std::string_view("0x"), std::string_view("guest_") })
                {
                    if (const std::size_t at = word.find(prefix); at != std::string::npos)
                    {
                        named.insert(static_cast<Address>(std::strtoul(word.c_str() + at + prefix.size(), nullptr, 16)));
                        break;
                    }
                }
            }
        }
        inventory.analyse(options.Out, named);
    }
    catch (const std::exception& error)
    {
        std::println(stderr, "bJITInstructions: {}", error.what());
        return EXIT_FAILURE;
    }
    return EXIT_SUCCESS;
}

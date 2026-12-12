#include <bjit/guest/Machine.hpp>

#include <cstdio>
#include <cstdlib>
#include <exception>
#include <print>
#include <string>
#include <string_view>

namespace
{
    std::string narrow(const std::u16string& text)
    {
        std::string result;
        for (char16_t character : text)
        {
            result.push_back(character < 0x80 ? static_cast<char>(character) : '?');
        }
        return result;
    }

    constexpr const char* kindName(bjit::xbe::Kind kind)
    {
        switch (kind)
        {
        case bjit::xbe::Kind::Retail:
            return "retail";
        case bjit::xbe::Kind::Debug:
            return "debug";
        case bjit::xbe::Kind::Chihiro:
            return "Chihiro";
        }
        return "unknown";
    }

    void printImage(const bjit::xbe::File& image)
    {
        std::println("{} ({:08X}, {})", narrow(image.GetTitleName()), image.GetTitleID(), kindName(image.GetKind()));
        std::println("image   {:#010x}-{:#010x}, entry {:#010x}, stack {:#x}", image.GetBaseAddress(), image.GetBaseAddress() + image.GetImageSize(), image.GetEntryPoint(), image.GetStackCommit());
        for (const bjit::xbe::Section& section : image.GetSections())
        {
            std::println("section {:10} {:#010x}-{:#010x} {}{}{}", section.Name, section.VirtualAddress, section.VirtualAddress + section.VirtualSize, section.Has(bjit::xbe::SectionFlags::Preload) ? "preload " : "", section.Has(bjit::xbe::SectionFlags::Executable) ? "exec " : "", section.Has(bjit::xbe::SectionFlags::Writable) ? "write" : "");
        }
        for (const bjit::xbe::Library& library : image.GetLibraries())
        {
            std::println("library {:8} {}.{}.{}{}", library.Name, library.Major, library.Minor, library.Build, library.Debug ? " debug" : "");
        }
        std::println("kernel  {} imports", image.GetKernelImports().size());
    }

    constexpr const char* reasonName(bjit::guest::StopReason reason)
    {
        switch (reason)
        {
        case bjit::guest::StopReason::None:
            return "none";
        case bjit::guest::StopReason::Fault:
            return "fault";
        case bjit::guest::StopReason::UnsupportedInstruction:
            return "unsupported instruction";
        case bjit::guest::StopReason::UndecodableInstruction:
            return "undecodable instruction";
        case bjit::guest::StopReason::KernelCall:
            return "kernel call";
        case bjit::guest::StopReason::InvalidTarget:
            return "jump outside loaded code";
        case bjit::guest::StopReason::ThreadExit:
            return "thread exit";
        case bjit::guest::StopReason::Terminated:
            return "terminated";
        }
        return "unknown";
    }

    constexpr const char* faultName(bjit::guest::FaultKind kind)
    {
        switch (kind)
        {
        case bjit::guest::FaultKind::AccessViolation:
            return "access violation";
        case bjit::guest::FaultKind::IllegalInstruction:
            return "illegal instruction";
        case bjit::guest::FaultKind::Arithmetic:
            return "arithmetic fault";
        }
        return "unknown";
    }

    void printStop(const bjit::guest::StopInfo& stop)
    {
        std::print("stopped: {}", reasonName(stop.Reason));
        if (stop.Reason == bjit::guest::StopReason::Fault)
        {
            std::print(" ({}", faultName(stop.Fault));
            if (stop.Fault == bjit::guest::FaultKind::AccessViolation)
            {
                std::print(" at {:#010x}", stop.FaultAddress);
            }
            std::print(")");
        }
        else if (stop.Reason == bjit::guest::StopReason::KernelCall)
        {
            std::print(" (ordinal {})", stop.KernelOrdinal);
        }
        const bjit::guest::RegisterState& r = stop.Registers;
        std::println("\n  eip {:08x}  {}", r.EIP, stop.Instruction.empty() ? "<not readable>" : stop.Instruction);
        std::println("  eax {:08x}  ecx {:08x}  edx {:08x}  ebx {:08x}", r.EAX, r.ECX, r.EDX, r.EBX);
        std::println("  esp {:08x}  ebp {:08x}  esi {:08x}  edi {:08x}  eflags {:08x}", r.ESP, r.EBP, r.ESI, r.EDI, r.EFLAGS);
    }

    // The guest's stack lives at its own address, so it stays readable after the stop.
    void printStack(const bjit::guest::RegisterState& registers, const bjit::xbe::File& image, std::uint32_t stackSize)
    {
        std::print("  stack");
        for (std::uint32_t i = 0; i < 12; i++)
        {
            const bjit::guest::Address slot = registers.ESP + i * 4;
            if (slot < image.GetBaseAddress() + image.GetImageSize() || slot - registers.ESP >= stackSize)
            {
                break;
            }
            std::print(" {:08x}", bjit::guest::Load<std::uint32_t>(slot));
        }
        std::println();
    }
}

int main(int argc, char** argv)
{
    try
    {
        bjit::guest::Machine recompiler;
        if (argc < 2)
        {
            std::println("bJIT {}", bjit::GetVersion());
            std::println("usage: bJITRunner <default.xbe> [--dump-translation FOLDER]");
            return EXIT_SUCCESS;
        }
        if (auto result = recompiler.LoadXBE(argv[1]); !result)
        {
            std::println(stderr, "bJITRunner: {}", result.error().Message);
            return EXIT_FAILURE;
        }
        printImage(*recompiler.GetExecutable());
        if (argc == 4 && std::string_view(argv[2]) == "--dump-translation")
        {
            if (auto dumping = recompiler.SetTranslationDump(argv[3]); !dumping)
            {
                std::println(stderr, "bJITRunner: {}", dumping.error().Message);
                return EXIT_FAILURE;
            }
        }
        else if (argc != 2)
        {
            std::println(stderr, "bJITRunner: unknown options");
            return EXIT_FAILURE;
        }

        auto stop = recompiler.Run();
        if (!stop)
        {
            std::println(stderr, "bJITRunner: {}", stop.error().Message);
            return EXIT_FAILURE;
        }
        printStop(*stop);
        printStack(stop->Registers, *recompiler.GetExecutable(), recompiler.GetExecutable()->GetStackCommit());
    }
    catch (const std::exception& error)
    {
        std::println(stderr, "bJITRunner: {}", error.what());
        return EXIT_FAILURE;
    }
    return EXIT_SUCCESS;
}

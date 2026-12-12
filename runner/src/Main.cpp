#include <bjit/guest/Machine.hpp>

#include <cstdio>
#include <cstdlib>
#include <exception>
#include <print>
#include <string>
#include <string_view>

namespace
{
    /// Converts a title name to text the terminal shows, for printing.
    ///
    /// @param text The UTF-16 text.
    /// @return The text, with each character outside ASCII replaced by a question mark.
    std::string Narrow(const std::u16string& text)
    {
        std::string result;
        for (char16_t character : text)
        {
            result.push_back(character < 0x80 ? static_cast<char>(character) : '?');
        }
        return result;
    }

    /// Names an image kind, for printing.
    ///
    /// @param kind The kind named.
    /// @return The name, or "unknown" for a value the enumeration does not have.
    constexpr const char* KindName(bjit::xbe::Kind kind)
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

    /// Prints what an image is and has: its title, address range, entry point, stack,
    /// sections, libraries and kernel imports.
    ///
    /// @param image The image printed.
    void PrintImage(const bjit::xbe::File& image)
    {
        std::println("{} ({:08X}, {})", Narrow(image.GetTitleName()), image.GetTitleID(), KindName(image.GetKind()));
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

    /// Names why the guest stopped, for printing.
    ///
    /// @param reason The reason named.
    /// @return The name, or "unknown" for a value the enumeration does not have.
    constexpr const char* ReasonName(bjit::guest::StopReason reason)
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

    /// Names a kind of fault, for printing.
    ///
    /// @param kind The kind named.
    /// @return The name, or "unknown" for a value the enumeration does not have.
    constexpr const char* FaultName(bjit::guest::FaultKind kind)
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

    /// Prints why the guest stopped, with the fault or kernel ordinal where there is one, the
    /// instruction it stopped at and the registers.
    ///
    /// @param stop The stop printed.
    void PrintStop(const bjit::guest::StopInfo& stop)
    {
        std::print("stopped: {}", ReasonName(stop.Reason));
        if (stop.Reason == bjit::guest::StopReason::Fault)
        {
            std::print(" ({}", FaultName(stop.Fault));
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

    /// Prints the dwords on top of the guest's stack, up to 12. The guest's stack lives at its
    /// own address, so it stays readable after the stop.
    ///
    /// @param registers The registers at the stop, whose ESP is the top of the stack.
    /// @param image The image, above whose end the stack must be for it to be printed.
    /// @param stackSize The stack's size: no dword this far past ESP or further is printed.
    void PrintStack(const bjit::guest::RegisterState& registers, const bjit::xbe::File& image, std::uint32_t stackSize)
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

/// Loads an XBE, prints what it is, runs it and prints where it stopped.
///
/// With no arguments, it prints its version and usage. --dump-translation writes what each
/// block translates to into a folder.
///
/// @param argc The count of arguments in @p argv.
/// @param argv The program's name, the XBE's path, then the options.
/// @return EXIT_SUCCESS once the guest stopped, or EXIT_FAILURE where the image did not load,
///         an option is wrong or the run failed.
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
        PrintImage(*recompiler.GetExecutable());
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
        PrintStop(*stop);
        PrintStack(stop->Registers, *recompiler.GetExecutable(), recompiler.GetExecutable()->GetStackCommit());
    }
    catch (const std::exception& error)
    {
        std::println(stderr, "bJITRunner: {}", error.what());
        return EXIT_FAILURE;
    }
    return EXIT_SUCCESS;
}

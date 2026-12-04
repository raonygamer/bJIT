#include <bjit/Recompiler.hpp>

#include <cstdio>
#include <cstdlib>
#include <exception>
#include <print>
#include <string>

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

    constexpr const char* kindName(bjit::XBEKind kind)
    {
        switch (kind)
        {
        case bjit::XBEKind::Retail:
            return "retail";
        case bjit::XBEKind::Debug:
            return "debug";
        case bjit::XBEKind::Chihiro:
            return "Chihiro";
        }
        return "unknown";
    }

    void printImage(const bjit::XBEImage& image)
    {
        std::println("{} ({:08X}, {})", narrow(image.titleName()), image.titleID(), kindName(image.kind()));
        std::println("image   {:#010x}-{:#010x}, entry {:#010x}, stack {:#x}", image.baseAddress(), image.baseAddress() + image.imageSize(), image.entryPoint(), image.stackCommit());
        for (const bjit::XBESection& section : image.sections())
        {
            std::println("section {:10} {:#010x}-{:#010x} {}{}{}", section.Name, section.VirtualAddress, section.VirtualAddress + section.VirtualSize, section.has(bjit::XBESectionFlags::Preload) ? "preload " : "", section.has(bjit::XBESectionFlags::Executable) ? "exec " : "", section.has(bjit::XBESectionFlags::Writable) ? "write" : "");
        }
        for (const bjit::XBELibrary& library : image.libraries())
        {
            std::println("library {:8} {}.{}.{}{}", library.Name, library.Major, library.Minor, library.Build, library.Debug ? " debug" : "");
        }
        std::println("kernel  {} imports", image.kernelImports().size());
    }
}

int main(int argc, char** argv)
{
    try
    {
        bjit::Recompiler recompiler;
        if (argc < 2)
        {
            std::println("bJIT {}", bjit::version());
            std::println("usage: bJITRunner <default.xbe>");
            return EXIT_SUCCESS;
        }
        if (auto result = recompiler.loadXBE(argv[1]); !result)
        {
            std::println(stderr, "bJITRunner: {}", result.error().Message);
            return EXIT_FAILURE;
        }
        printImage(*recompiler.image());
    }
    catch (const std::exception& error)
    {
        std::println(stderr, "bJITRunner: {}", error.what());
        return EXIT_FAILURE;
    }
    return EXIT_SUCCESS;
}

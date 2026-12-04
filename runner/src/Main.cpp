#include <bjit/Recompiler.hpp>

#include <cstdio>
#include <cstdlib>
#include <exception>
#include <print>

int main()
{
    try
    {
        const bjit::Recompiler recompiler;
        std::println("bJIT {}", bjit::version());
    }
    catch (const std::exception& error)
    {
        std::println(stderr, "bJITRunner: {}", error.what());
        return EXIT_FAILURE;
    }
    return EXIT_SUCCESS;
}

# Title code runs in this process at its own addresses, so every binary holding bJIT must be 32-bit x86.
include_guard(GLOBAL)
include(CheckCXXSourceCompiles)

check_cxx_source_compiles("
#if !defined(__i386__) && !defined(_M_IX86)
#error not 32-bit x86
#endif
int main() { return 0; }
" BJIT_TARGETS_X86)

if(NOT BJIT_TARGETS_X86)
    message(FATAL_ERROR
        "bJIT requires a 32-bit x86 target. Use a *-x86-* preset, a 32-bit toolchain file "
        "(cmake/toolchains/), or an x86 developer prompt / -A Win32 with MSVC.")
endif()

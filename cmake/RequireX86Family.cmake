# bJIT emits i386 code and runs it in its own process, which takes an x86 or x86-64 CPU.
include_guard(GLOBAL)
include(CheckCXXSourceCompiles)

check_cxx_source_compiles("
#if defined(_M_ARM64EC) || !(defined(__i386__) || defined(_M_IX86) || defined(__x86_64__) || defined(_M_X64))
#error not x86
#endif
int main() { return 0; }
" BJIT_TARGETS_X86_FAMILY)

if(NOT BJIT_TARGETS_X86_FAMILY)
    message(FATAL_ERROR "bJIT runs i386 code natively and requires an x86 or x86-64 target.")
endif()

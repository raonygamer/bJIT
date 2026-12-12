# bJIT runs translated i386 code inside an x86-64 process; 32-bit and other hosts are not
# supported.
include_guard(GLOBAL)
include(CheckCXXSourceCompiles)

check_cxx_source_compiles("
#if defined(_M_ARM64EC) || !(defined(__x86_64__) || defined(_M_X64))
#error not x86-64
#endif
int main() { return 0; }
" BJIT_TARGETS_AMD64)

if(NOT BJIT_TARGETS_AMD64)
    message(FATAL_ERROR "bJIT requires an x86-64 target.")
endif()

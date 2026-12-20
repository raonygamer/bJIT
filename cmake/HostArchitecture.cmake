# Detect the target, including when the compiler runs on another processor.
include_guard(GLOBAL)
include(CheckCXXSourceCompiles)

check_cxx_source_compiles("
#if defined(_M_ARM64EC) || !(defined(__x86_64__) || defined(_M_X64))
#error not x86-64
#endif
int main() { return 0; }
" BJIT_TARGETS_AMD64)

check_cxx_source_compiles("
#if !defined(__aarch64__) || !defined(__linux__) || defined(__ILP32__) || defined(__AARCH64EB__)
#error not little-endian AArch64 Linux or Android
#endif
int main() { return 0; }
" BJIT_TARGETS_AARCH64)

if(BJIT_TARGETS_AMD64)
    set(BJIT_HOST_ARCHITECTURE amd64 CACHE INTERNAL "Host instruction set")
elseif(BJIT_TARGETS_AARCH64)
    set(BJIT_HOST_ARCHITECTURE aarch64 CACHE INTERNAL "Host instruction set")
else()
    message(FATAL_ERROR "bJIT requires x86-64 or little-endian AArch64 Linux or Android.")
endif()

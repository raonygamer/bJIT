# bJIT runs translated i386 code inside a 64-bit process: x86-64 or AArch64. Sets
# BJIT_HOST_ARCHITECTURE to amd64 or aarch64, the code translated code is, which names its
# folders.
include_guard(GLOBAL)
include(CheckCXXSourceCompiles)

check_cxx_source_compiles("
#if defined(_M_ARM64EC) || !(defined(__x86_64__) || defined(_M_X64))
#error not x86-64
#endif
int main() { return 0; }
" BJIT_TARGETS_AMD64)

check_cxx_source_compiles("
#if !(defined(__aarch64__) || defined(_M_ARM64))
#error not AArch64
#endif
int main() { return 0; }
" BJIT_TARGETS_AARCH64)

# Cached, so that every directory sees it, not only the first to include this.
if(BJIT_TARGETS_AMD64)
    set(BJIT_HOST_ARCHITECTURE amd64 CACHE INTERNAL "The code translated code is")
elseif(BJIT_TARGETS_AARCH64)
    set(BJIT_HOST_ARCHITECTURE aarch64 CACHE INTERNAL "The code translated code is")
else()
    message(FATAL_ERROR "bJIT requires an x86-64 or AArch64 target.")
endif()

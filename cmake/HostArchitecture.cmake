# bJIT runs translated i386 code inside an x86-64 process; other hosts are not supported.
# Sets BJIT_HOST_ARCHITECTURE to amd64, the name of the folders that hold code written for
# the host's processor, which projects embedding bJIT also use.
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
# Cached, so that every directory sees it, not only the first to include this.
set(BJIT_HOST_ARCHITECTURE amd64 CACHE INTERNAL "The code translated code is")

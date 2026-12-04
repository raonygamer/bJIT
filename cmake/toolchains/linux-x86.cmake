# 32-bit x86 Linux build on an x86-64 host. Needs the 32-bit (multilib) C and C++ runtimes.
set(CMAKE_C_FLAGS_INIT "-m32")
set(CMAKE_CXX_FLAGS_INIT "-m32")
set(CMAKE_ASM_FLAGS_INIT "-m32")

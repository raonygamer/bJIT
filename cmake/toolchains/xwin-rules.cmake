# Rules the xwin toolchain changes once CMake's platform modules have set them.

# rc.exe reads a resource script's narrow strings in the system's codepage, which is 1252
# on the Windows the release targets; llvm-rc refuses any byte past ASCII in them unless
# told one, as Zycore's version information's "\xA9" is. Given to llvm-rc alone: the
# preprocessing clang-cl takes the same flags, and reads /C as an option of its own.
if(CMAKE_RC_COMPILE_OBJECT AND NOT CMAKE_RC_COMPILE_OBJECT MATCHES "<CMAKE_RC_COMPILER> /C 1252")
    string(REPLACE "++ <CMAKE_RC_COMPILER>" "++ <CMAKE_RC_COMPILER> /C 1252" CMAKE_RC_COMPILE_OBJECT "${CMAKE_RC_COMPILE_OBJECT}")
endif()

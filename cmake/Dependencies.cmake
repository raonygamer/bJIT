# Vendored Zydis and AsmJit, always static so that bJIT is the only binary to ship.
# A parent project that already defines either target keeps its own copy.
include_guard(GLOBAL)

set(BJIT_VENDOR_DIR "${CMAKE_CURRENT_LIST_DIR}/../vendor")

foreach(_file zydis/CMakeLists.txt zydis/dependencies/zycore/CMakeLists.txt asmjit/CMakeLists.txt)
    if(NOT EXISTS "${BJIT_VENDOR_DIR}/${_file}")
        message(FATAL_ERROR "Missing vendor/${_file}. Run: git submodule update --init --recursive")
    endif()
endforeach()

# block() keeps these settings from leaking into a parent project.
block()
    set(CMAKE_POLICY_DEFAULT_CMP0077 NEW)
    set(CMAKE_POSITION_INDEPENDENT_CODE ON)
    set(CMAKE_C_VISIBILITY_PRESET hidden)
    set(CMAKE_CXX_VISIBILITY_PRESET hidden)
    set(CMAKE_POLICY_DEFAULT_CMP0063 NEW)
    set(BUILD_SHARED_LIBS OFF)

    if(NOT TARGET Zydis::Zydis AND NOT TARGET Zydis)
        set(ZYDIS_BUILD_SHARED_LIB OFF)
        set(ZYDIS_BUILD_EXAMPLES OFF)
        set(ZYDIS_BUILD_TOOLS OFF)
        set(ZYDIS_BUILD_DOXYGEN OFF)
        add_subdirectory("${BJIT_VENDOR_DIR}/zydis" "${CMAKE_BINARY_DIR}/vendor/zydis" EXCLUDE_FROM_ALL SYSTEM)
    endif()

    # Zydis only namespaces its targets when installed.
    if(NOT TARGET Zydis::Zydis)
        add_library(Zydis::Zydis ALIAS Zydis)
    endif()

    if(NOT TARGET asmjit::asmjit)
        set(ASMJIT_STATIC ON)
        set(ASMJIT_NO_FOREIGN ON)
        add_subdirectory("${BJIT_VENDOR_DIR}/asmjit" "${CMAKE_BINARY_DIR}/vendor/asmjit" EXCLUDE_FROM_ALL SYSTEM)
    endif()
endblock()

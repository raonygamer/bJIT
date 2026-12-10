# Vendored Zydis and AsmJit. Translation rules decode and emit with them through bJIT's public
# headers, so where bJIT is built as a shared library they are shared libraries too, shipped
# beside it, so that bJIT and the libraries that supply rules use one copy; a static bJIT
# links them statically. A parent project that already defines either target keeps its own.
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
    set(_shared ${BJIT_BUILD_SHARED})

    if(NOT TARGET Zydis::Zydis AND NOT TARGET Zydis)
        set(ZYDIS_BUILD_SHARED_LIB ${_shared})
        set(ZYCORE_BUILD_SHARED_LIB ${_shared})
        set(ZYDIS_BUILD_EXAMPLES OFF)
        set(ZYDIS_BUILD_TOOLS OFF)
        set(ZYDIS_BUILD_DOXYGEN OFF)
        add_subdirectory("${BJIT_VENDOR_DIR}/zydis" "${CMAKE_BINARY_DIR}/vendor/zydis" EXCLUDE_FROM_ALL SYSTEM)
        # Unversioned, as bJIT's binaries are, shipped beside it.
        set_property(TARGET Zydis Zycore PROPERTY VERSION)
        set_property(TARGET Zydis Zycore PROPERTY SOVERSION)
    endif()

    # Zydis only namespaces its targets when installed.
    if(NOT TARGET Zydis::Zydis)
        add_library(Zydis::Zydis ALIAS Zydis)
    endif()

    if(NOT TARGET asmjit::asmjit)
        if(_shared)
            set(ASMJIT_STATIC OFF)
        else()
            set(ASMJIT_STATIC ON)
        endif()
        # Both of bJIT's backends, amd64's and aarch64's, on any host: translation rules
        # and Magnum are handed either assembler (bjit::BackendAssembler), and tools emit
        # x86 code, which guest code is.
        set(ASMJIT_NO_FOREIGN OFF)
        add_subdirectory("${BJIT_VENDOR_DIR}/asmjit" "${CMAKE_BINARY_DIR}/vendor/asmjit" EXCLUDE_FROM_ALL SYSTEM)
    endif()
endblock()

cmake_minimum_required(VERSION 3.25)
project(bJIT VERSION 0.1.0 LANGUAGES C CXX)

option(BJIT_BUILD_SHARED "Also build bJIT as a .so or .dll" ${PROJECT_IS_TOP_LEVEL})

include("${CMAKE_CURRENT_SOURCE_DIR}/../cmake/HostArchitecture.cmake")
include("${CMAKE_CURRENT_SOURCE_DIR}/../cmake/Dependencies.cmake")

set(BJIT_SOURCES)
set(BJIT_HEADERS
    include/bjit/Export.hpp
)

# The static and shared libraries compile separately because their export decoration differs.
function(bjit_configure_library target)
    target_sources(${target}
        PRIVATE ${BJIT_SOURCES}
        PUBLIC FILE_SET HEADERS BASE_DIRS include FILES ${BJIT_HEADERS}
    )
    target_compile_features(${target} PUBLIC cxx_std_23)
    target_include_directories(${target} PRIVATE src)
    target_compile_definitions(${target} PRIVATE BJIT_VERSION="${PROJECT_VERSION}")
    # Public for now, so that the runner can decode and emit while the library has no API.
    target_link_libraries(${target} PUBLIC Zydis::Zydis asmjit::asmjit)
    set_target_properties(${target} PROPERTIES
        CXX_EXTENSIONS OFF
        CXX_VISIBILITY_PRESET hidden
        VISIBILITY_INLINES_HIDDEN ON
        POSITION_INDEPENDENT_CODE ON
        # Named, as without .cpp files CMake cannot tell the library's language.
        LINKER_LANGUAGE CXX
        FOLDER bJIT
    )
    if(MSVC)
        target_compile_options(${target} PRIVATE /W4 /permissive-)
    else()
        target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic)
    endif()
endfunction()

add_library(bJIT STATIC)
add_library(bJIT::bJIT ALIAS bJIT)
bjit_configure_library(bJIT)
target_compile_definitions(bJIT PUBLIC BJIT_STATIC)
# Binaries are named bJIT.dll on Windows and libbJIT.so on Linux, without a version, as they
# ship beside their embedder.
if(WIN32)
    # bJIT.lib is the import library of bJIT.dll.
    set_target_properties(bJIT PROPERTIES OUTPUT_NAME bJITStatic)
else()
    set_target_properties(bJIT PROPERTIES OUTPUT_NAME bJIT)
endif()

if(BJIT_BUILD_SHARED)
    add_library(bJITShared SHARED)
    add_library(bJIT::Shared ALIAS bJITShared)
    bjit_configure_library(bJITShared)
    target_compile_definitions(bJITShared PRIVATE BJIT_BUILDING)
    set_target_properties(bJITShared PROPERTIES OUTPUT_NAME bJIT)
    if(UNIX AND NOT APPLE)
        # Keep the static dependencies out of the exported symbol table.
        target_link_options(bJITShared PRIVATE "LINKER:--exclude-libs,ALL" "LINKER:--no-undefined")
    endif()
endif()

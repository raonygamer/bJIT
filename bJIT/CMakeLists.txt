cmake_minimum_required(VERSION 3.25)
project(bJIT VERSION 0.1.0 LANGUAGES C CXX)

option(BJIT_BUILD_SHARED "Also build bJIT as a .so or .dll" ${PROJECT_IS_TOP_LEVEL})
# Logging costs a check where bJIT translates and links, so release builds leave it out.
if(CMAKE_BUILD_TYPE STREQUAL "Debug")
    set(BJIT_LOGGING_DEFAULT ON)
else()
    set(BJIT_LOGGING_DEFAULT OFF)
endif()
option(BJIT_LOGGING "Build guest::Machine::SetLog's lines in" ${BJIT_LOGGING_DEFAULT})

include("${CMAKE_CURRENT_SOURCE_DIR}/../cmake/HostArchitecture.cmake")
include("${CMAKE_CURRENT_SOURCE_DIR}/../cmake/Dependencies.cmake")

set(BJIT_SOURCES
    src/guest/${BJIT_HOST_ARCHITECTURE}/FloatingState.cpp
    src/guest/Debugger.cpp
    src/guest/Machine.cpp
    src/execute/BindingTable.cpp
    src/execute/CallFrame.cpp
    src/execute/Dispatcher.cpp
    src/execute/TranslationWorkers.cpp
    src/execute/FaultHandler.cpp
    src/hook/InstructionContext.cpp
    src/execute/StandaloneThread.cpp
    src/execute/ThreadTable.cpp
    src/hook/Activity.cpp
    src/hook/Manager.cpp
    src/magnum/Magnum.cpp
    src/magnum/MaskedStackLoad.cpp
    src/magnum/StackForwarding.cpp
    src/magnum/T1.cpp
    src/guest/Arena.cpp
    src/guest/Memory.cpp
    src/guest/Reservation.cpp
    src/guest/WriteWatch.cpp
    src/support/Log.cpp
    src/translate/BlockLinker.cpp
    src/translate/CodeCache.cpp
    src/translate/InstructionHookTable.cpp
    src/translate/WritePlan.cpp
    src/translate/HostFeatures.cpp
    src/translate/RuleTable.cpp
    src/translate/Dump.cpp
    src/translate/Translator.cpp
    src/translate/WatchTable.cpp
    src/xbe/File.cpp
    src/xbe/Image.cpp
)
list(APPEND BJIT_SOURCES src/execute/StubTable.cpp src/execute/${BJIT_HOST_ARCHITECTURE}/StubTable.cpp src/translate/${BJIT_HOST_ARCHITECTURE}/Translator.cpp)

if(WIN32)
    set(BJIT_PLATFORM windows)
else()
    set(BJIT_PLATFORM posix)
endif()
list(APPEND BJIT_SOURCES src/execute/${BJIT_PLATFORM}/FaultHandler.cpp src/execute/${BJIT_PLATFORM}/FaultStack.cpp src/guest/${BJIT_PLATFORM}/Reservation.cpp src/support/${BJIT_PLATFORM}/ProcessBarrier.cpp src/support/${BJIT_PLATFORM}/ThreadName.cpp)
if(BJIT_TARGETS_AMD64)
    list(APPEND BJIT_SOURCES src/execute/amd64/${BJIT_PLATFORM}/HostCall.cpp)
endif()

if(CMAKE_CXX_COMPILER_ID STREQUAL "MSVC")
    # MSVC exposes the MMX intrinsics only for 32-bit targets.
    enable_language(ASM_MASM)
    add_library(bJITMMX OBJECT src/guest/amd64/windows/EmptyMMX.asm)
    list(APPEND BJIT_SOURCES $<TARGET_OBJECTS:bJITMMX>)
endif()

# The static and shared libraries compile separately because their export decoration differs.
function(bjit_configure_library target)
    target_sources(${target}
        PRIVATE ${BJIT_SOURCES}
        PUBLIC FILE_SET HEADERS BASE_DIRS include FILES
            include/bjit/Error.hpp
            include/bjit/guest/Debugger.hpp
            include/bjit/guest/Execution.hpp
            include/bjit/guest/FloatingState.hpp
            include/bjit/Export.hpp
            include/bjit/guest/HostCall.hpp
            include/bjit/Log.hpp
            include/bjit/Magnum.hpp
            include/bjit/guest/Memory.hpp
            include/bjit/guest/Machine.hpp
            include/bjit/hook/Manager.hpp
            include/bjit/translate/Rule.hpp
            include/bjit/xbe/File.hpp
    )
    target_compile_features(${target} PUBLIC cxx_std_23)
    target_include_directories(${target} PRIVATE src)
    target_compile_definitions(${target} PRIVATE BJIT_VERSION="${PROJECT_VERSION}" BJIT_LOGGING=$<BOOL:${BJIT_LOGGING}>)
    # Public, as translate/Rule.hpp decodes and emits with them.
    target_link_libraries(${target} PUBLIC Zydis::Zydis asmjit::asmjit)
    set_target_properties(${target} PROPERTIES
        CXX_EXTENSIONS OFF
        CXX_VISIBILITY_PRESET hidden
        VISIBILITY_INLINES_HIDDEN ON
        POSITION_INDEPENDENT_CODE ON
        FOLDER bJIT
    )
    if(MSVC)
        target_compile_options(${target} PRIVATE /W4 /permissive-)
    else()
        target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic -Werror=shadow)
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
    set_target_properties(bJITShared PROPERTIES
        OUTPUT_NAME bJIT
    )
    if(UNIX AND NOT APPLE)
        # Keep the static dependencies out of the exported symbol table.
        target_link_options(bJITShared PRIVATE "LINKER:--exclude-libs,ALL" "LINKER:--no-undefined")
    endif()
endif()

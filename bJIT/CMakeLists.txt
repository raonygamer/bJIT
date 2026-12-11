cmake_minimum_required(VERSION 3.25)
project(bJIT VERSION 0.1.0 LANGUAGES C CXX)

option(BJIT_BUILD_SHARED "Also build bJIT as a .so or .dll" ${PROJECT_IS_TOP_LEVEL})
# The categories that come for every block translated, optimized, linked or lowered cost a
# check there, so release builds leave them out; see FrequentLogCategories.
if(CMAKE_BUILD_TYPE STREQUAL "Debug")
    set(BJIT_LOGGING_DEFAULT ON)
else()
    set(BJIT_LOGGING_DEFAULT OFF)
endif()
option(BJIT_LOGGING "Build the log's translation, optimization, linking and lowering categories in" ${BJIT_LOGGING_DEFAULT})

include("${CMAKE_CURRENT_SOURCE_DIR}/../cmake/HostArchitecture.cmake")
include("${CMAKE_CURRENT_SOURCE_DIR}/../cmake/Dependencies.cmake")

set(BJIT_SOURCES
    src/Recompiler.cpp
    src/bil/Builder.cpp
    src/bil/Estimate.cpp
    src/bil/Flags.cpp
    src/bil/Float80.cpp
    src/bil/FloatUnit.cpp
    src/bil/Interpreter.cpp
    src/bil/Printer.cpp
    src/bil/StateLayout.cpp
    src/bil/ValueForm.cpp
    src/bil/VectorUnit.cpp
    src/bil/Verifier.cpp
    src/execute/BindingTable.cpp
    src/execute/CallFrame.cpp
    src/execute/CapturedBlock.cpp
    src/execute/CoherenceCheck.cpp
    src/execute/DirectComparison.cpp
    src/execute/Dispatcher.cpp
    src/execute/FaultHandler.cpp
    src/execute/InstructionContext.cpp
    src/execute/StandaloneThread.cpp
    src/execute/ThreadTable.cpp
    src/hook/HookActivity.cpp
    src/lift/i386/Arithmetic.cpp
    src/lift/i386/Control.cpp
    src/lift/i386/Lifter.cpp
    src/lift/i386/RuleLifting.cpp
    src/lift/i386/Shift.cpp
    src/lift/i386/String.cpp
    src/lift/i386/GuestLayout.cpp
    src/lift/i386/Vector.cpp
    src/lift/i386/X87.cpp
    src/hook/HookManager.cpp
    src/lower/Boundary.cpp
    src/lower/Builder.cpp
    src/lower/Cover.cpp
    src/lower/Demand.cpp
    src/lower/Dependence.cpp
    src/lower/Expansion.cpp
    src/lower/Liveness.cpp
    src/lower/Allocation.cpp
    src/lower/FloatControl.cpp
    src/lower/Lowering.cpp
    src/lower/Placement.cpp
    src/lower/Printer.cpp
    src/lower/RecordedExit.cpp
    src/lower/Schedule.cpp
    src/lower/Sinking.cpp
    src/lower/Settle.cpp
    src/lower/Verifier.cpp
    src/magnum/BlockPass.cpp
    src/magnum/DeadOperationElimination.cpp
    src/magnum/DeadStateElimination.cpp
    src/magnum/EntryCounterTable.cpp
    src/magnum/Magnum.cpp
    src/magnum/MemoryForwarding.cpp
    src/magnum/Optimizer.cpp
    src/magnum/Simplification.cpp
    src/magnum/ValueNumbering.cpp
    src/magnum/StackExpansion.cpp
    src/magnum/StackForwarding.cpp
    src/magnum/StateForwarding.cpp
    src/memory/AddressReservation.cpp
    src/memory/CommitMap.cpp
    src/memory/GuestArena.cpp
    src/memory/GuestMemory.cpp
    src/memory/WriteWatch.cpp
    src/support/Log.cpp
    src/support/Throughput.cpp
    src/translate/BlockLinker.cpp
    src/translate/BlockSurvey.cpp
    src/translate/CodeCache.cpp
    src/translate/InstructionHookTable.cpp
    src/translate/MarkPlan.cpp
    src/translate/HostFeatures.cpp
    src/translate/RuleTable.cpp
    src/translate/TranslationDump.cpp
    src/translate/Translator.cpp
    src/translate/WatchTable.cpp
    src/translate/X87Helper.cpp
    src/xbe/ImageMapping.cpp
    src/xbe/XBEImage.cpp
)
# What translated code is: amd64 or aarch64, as the host's processor runs it.
list(APPEND BJIT_SOURCES src/execute/${BJIT_HOST_ARCHITECTURE}/ExecutionStubTable.cpp src/translate/${BJIT_HOST_ARCHITECTURE}/Translator.cpp)
if(BJIT_HOST_ARCHITECTURE STREQUAL "aarch64")
    list(APPEND BJIT_SOURCES src/translate/aarch64/BlockBuilder.cpp src/translate/aarch64/BlockBuilderVector.cpp src/translate/aarch64/BlockBuilderX87.cpp)
endif()
# The hosts the lowering has: see docs/lowering.md.
if(BJIT_HOST_ARCHITECTURE STREQUAL "amd64")
    list(APPEND BJIT_SOURCES src/lower/amd64/Encoder.cpp src/lower/amd64/Form.cpp src/lower/amd64/Host.cpp src/lower/amd64/StackCover.cpp src/lower/amd64/StackKeeping.cpp src/lower/amd64/Stacking.cpp)
    list(APPEND BJIT_SOURCES src/translate/amd64/MMXTranslation.cpp src/translate/amd64/X87Translation.cpp)
endif()

if(WIN32)
    set(BJIT_PLATFORM windows)
else()
    set(BJIT_PLATFORM posix)
endif()
list(APPEND BJIT_SOURCES src/execute/${BJIT_PLATFORM}/FaultHandler.cpp src/execute/${BJIT_PLATFORM}/FaultStack.cpp src/memory/${BJIT_PLATFORM}/AddressReservation.cpp src/support/${BJIT_PLATFORM}/ProcessBarrier.cpp src/support/${BJIT_PLATFORM}/ThreadName.cpp)
if(BJIT_HOST_ARCHITECTURE STREQUAL "amd64")
    list(APPEND BJIT_SOURCES src/execute/amd64/${BJIT_PLATFORM}/HostCall.cpp)
endif()

# What most of bJIT's sources include and none of them changes, parsed once for each target:
# the standard library's headers and the assembler's for the host. The tests take the same.
set(BJIT_PRECOMPILED_HEADERS
    <algorithm> <array> <atomic> <bit> <cstddef> <cstdint> <cstring> <expected> <filesystem> <format> <functional>
    <limits> <memory> <mutex> <optional> <span> <string> <string_view> <utility> <vector>
    <Zydis/Zydis.h>
)
if(BJIT_HOST_ARCHITECTURE STREQUAL "aarch64")
    list(APPEND BJIT_PRECOMPILED_HEADERS <asmjit/a64.h>)
else()
    list(APPEND BJIT_PRECOMPILED_HEADERS <asmjit/x86.h>)
endif()

# The static and shared libraries compile separately because their export decoration differs.
function(bjit_configure_library target)
    target_sources(${target}
        PRIVATE ${BJIT_SOURCES}
        PUBLIC FILE_SET HEADERS BASE_DIRS include FILES
            include/bjit/Error.hpp
            include/bjit/Execution.hpp
            include/bjit/Export.hpp
            include/bjit/HostCall.hpp
            include/bjit/Log.hpp
            include/bjit/Magnum.hpp
            include/bjit/Memory.hpp
            include/bjit/Recompiler.hpp
            include/bjit/Throughput.hpp
            include/bjit/TranslationRule.hpp
            include/bjit/xbe/XBEImage.hpp
    )
    target_compile_features(${target} PUBLIC cxx_std_23)
    target_include_directories(${target} PRIVATE src)
    target_compile_definitions(${target} PRIVATE BJIT_VERSION="${PROJECT_VERSION}" BJIT_LOGGING=$<BOOL:${BJIT_LOGGING}>)
    # Public, as TranslationRule.hpp decodes and emits with them.
    target_link_libraries(${target} PUBLIC Zydis::Zydis asmjit::asmjit)
    set_target_properties(${target} PROPERTIES
        CXX_EXTENSIONS OFF
        CXX_VISIBILITY_PRESET hidden
        VISIBILITY_INLINES_HIDDEN ON
        POSITION_INDEPENDENT_CODE ON
        FOLDER bJIT
    )
    target_precompile_headers(${target} PRIVATE ${BJIT_PRECOMPILED_HEADERS})
    if(MSVC)
        target_compile_options(${target} PRIVATE /W4 /permissive-)
    else()
        target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic)
        # On amd64, bJIT's own code keeps off the x87, which holds the guest's stack
        # through the handlers lowered code calls and the dispatcher's own code. GCC
        # computes some float and double functions there, fmod and remainder among them,
        # unless told not to; the check below finds any other after the build.
        if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)$" AND CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
            target_compile_options(${target} PRIVATE -mno-fancy-math-387)
        endif()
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

# bjit_check_x87(target [ALLOW name...]): on amd64, fails target's build where the library
# it builds, with what it links statically, has an x87 instruction in a function but one of
# long double or one allowed by name, demangled as objdump shows it: code known never to run
# on a guest's thread, whose x87 holds the guest's stack. For bJIT's own code, and for the
# host code that embedders declare leaves the x87 alone (X87Use::Leaves). MSVC never emits
# one for amd64.
set(BJIT_CHECK_X87_SCRIPT "${CMAKE_CURRENT_LIST_DIR}/../tools/check-x87.sh" CACHE INTERNAL "")
function(bjit_check_x87 target)
    cmake_parse_arguments(PARSE_ARGV 1 BJIT_CHECK "" "" "ALLOW")
    if(NOT CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)$" OR MSVC OR NOT CMAKE_HOST_UNIX OR NOT CMAKE_OBJDUMP)
        return()
    endif()
    set(allowed)
    foreach(name IN LISTS BJIT_CHECK_ALLOW)
        list(APPEND allowed --allow "${name}")
    endforeach()
    add_custom_command(TARGET ${target} POST_BUILD
        COMMAND sh "${BJIT_CHECK_X87_SCRIPT}" "${CMAKE_OBJDUMP}" ${allowed} "$<TARGET_FILE:${target}>"
        COMMENT "Checking that ${target} leaves the x87 alone"
        VERBATIM
    )
endfunction()

if(BJIT_BUILD_SHARED)
    bjit_check_x87(bJITShared)
else()
    bjit_check_x87(bJIT)
endif()

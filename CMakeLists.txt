cmake_minimum_required(VERSION 3.25)

# Solution root: the bJIT library and its runner executable.
project(bJITSolution LANGUAGES C CXX)

option(BJIT_BUILD_SHARED "Also build bJIT as a .so or .dll" ${PROJECT_IS_TOP_LEVEL})
option(BJIT_BUILD_RUNNER "Build the bJIT runner executable" ${PROJECT_IS_TOP_LEVEL})
option(BJIT_BUILD_TEST_SUITE "Expose the native test suite to an embedding test driver" OFF)
option(BJIT_BUILD_TESTS "Register bJIT tests" ${PROJECT_IS_TOP_LEVEL})
option(BJIT_BUILD_BENCHMARKS "Build the synthetic benchmark" ${PROJECT_IS_TOP_LEVEL})

if(PROJECT_IS_TOP_LEVEL)
    set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
    set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
    set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib")
    set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
    set_property(GLOBAL PROPERTY USE_FOLDERS ON)
endif()

if(BJIT_BUILD_BENCHMARKS)
    add_subdirectory(benchmarks)
endif()

if(BJIT_BUILD_TESTS)
    enable_testing()
endif()

# Executables must be position independent so that they load above the guest's addresses.
include(CheckPIESupported)
check_pie_supported()

add_subdirectory(bJIT)

if(BJIT_BUILD_RUNNER)
    add_subdirectory(runner)
    if(PROJECT_IS_TOP_LEVEL)
        set_property(DIRECTORY PROPERTY VS_STARTUP_PROJECT bJITRunner)
    endif()
endif()

if(BJIT_BUILD_TESTS OR BJIT_BUILD_TEST_SUITE)
    add_subdirectory(tests)
endif()
if(BJIT_BUILD_TESTS)
    include(cmake/FormatCheck.cmake)
    include(cmake/DocumentationCheck.cmake)
endif()

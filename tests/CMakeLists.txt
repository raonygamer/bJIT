set(BJIT_TEST_SOURCES Suite.cpp SyntheticXBE.cpp XBEFileTest.cpp MachineTest.cpp ExecutionTest.cpp DebuggerTest.cpp HostCallTest.cpp GuestCallTest.cpp LinkingTest.cpp HookTest.cpp SemanticsTest.cpp FloatingPointTest.cpp WatchTest.cpp MagnumTest.cpp MagnumT1Test.cpp LogTest.cpp RuleTest.cpp)
add_library(bJITTestSuite OBJECT ${BJIT_TEST_SOURCES})
add_library(bJIT::TestSuite ALIAS bJITTestSuite)
target_include_directories(bJITTestSuite PUBLIC include)
target_compile_features(bJITTestSuite PRIVATE cxx_std_23)
target_link_libraries(bJITTestSuite PRIVATE bJIT::bJIT)
# For unit tests of bJIT's own parts, which include its internal headers.
target_include_directories(bJITTestSuite PRIVATE ${PROJECT_SOURCE_DIR}/bJIT/src)
set_target_properties(bJITTestSuite PROPERTIES CXX_EXTENSIONS OFF POSITION_INDEPENDENT_CODE ON FOLDER Tests)

if(BJIT_BUILD_TESTS)
    add_executable(bJITTests Main.cpp)
    target_compile_features(bJITTests PRIVATE cxx_std_23)
    target_link_libraries(bJITTests PRIVATE bJIT::TestSuite)
    set_target_properties(bJITTests PROPERTIES CXX_EXTENSIONS OFF POSITION_INDEPENDENT_CODE ON FOLDER Tests
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/tests" BUILD_RPATH_USE_ORIGIN ON)
    if(WIN32 AND TARGET bJITShared)
        add_custom_command(TARGET bJITTests POST_BUILD
            COMMAND "${CMAKE_COMMAND}" -E copy_if_different $<TARGET_RUNTIME_DLLS:bJITTests> $<TARGET_FILE_DIR:bJITTests>
            COMMAND_EXPAND_LISTS VERBATIM)
    endif()
    add_test(NAME unit COMMAND bJITTests)
    add_test(NAME unit-based COMMAND bJITTests --based)
    add_test(NAME unit-magnum COMMAND bJITTests --magnum)
    add_test(NAME unit-magnum-based COMMAND bJITTests --based --magnum)
endif()

set(BJIT_TEST_SOURCES Main.cpp SyntheticXBE.cpp XBEImageTest.cpp RecompilerTest.cpp ExecutionTest.cpp HostCallTest.cpp GuestCallTest.cpp LinkingTest.cpp HookTest.cpp SemanticsTest.cpp FloatingPointTest.cpp CommitMapTest.cpp WatchTest.cpp MagnumTest.cpp LogTest.cpp RuleTest.cpp)
add_executable(bJITTests ${BJIT_TEST_SOURCES})
target_compile_features(bJITTests PRIVATE cxx_std_23)
target_link_libraries(bJITTests PRIVATE bJIT::bJIT)
# For the unit tests of bJIT's own parts, as CommitMapTest's of host pages larger than this
# machine's.
target_include_directories(bJITTests PRIVATE ${PROJECT_SOURCE_DIR}/bJIT/src)
set_target_properties(bJITTests PROPERTIES CXX_EXTENSIONS OFF POSITION_INDEPENDENT_CODE ON FOLDER Tests)
add_test(NAME unit COMMAND bJITTests)
add_test(NAME unit-based COMMAND bJITTests --based)
add_test(NAME unit-magnum COMMAND bJITTests --magnum)
add_test(NAME unit-magnum-based COMMAND bJITTests --based --magnum)

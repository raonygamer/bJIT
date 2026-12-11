set(BJIT_TEST_SOURCES Main.cpp SyntheticXBE.cpp XBEImageTest.cpp RecompilerTest.cpp ExecutionTest.cpp HostCallTest.cpp GuestCallTest.cpp LinkingTest.cpp HookTest.cpp SemanticsTest.cpp FloatingPointTest.cpp CommitMapTest.cpp BILTest.cpp LiftTest.cpp RuleTest.cpp Float80Test.cpp CapturedBlockTest.cpp)
# Patch points hooked with amd64 jumps, Magnum's rewrites and the log of them are the
# amd64 translation's, and the lowering has amd64 as its only host.
if(BJIT_HOST_ARCHITECTURE STREQUAL "amd64")
    list(APPEND BJIT_TEST_SOURCES WatchTest.cpp MagnumTest.cpp LogTest.cpp LowerTest.cpp BothWays.cpp CorpusReplay.cpp CorpusReplayTest.cpp SettleTest.cpp DependenceTest.cpp LivenessTest.cpp AllocationTest.cpp)
elseif(NOT WIN32)
    # The aarch64 translation's far links, on code mapped far apart with mmap.
    list(APPEND BJIT_TEST_SOURCES FarLinkTest.cpp)
endif()
add_executable(bJITTests ${BJIT_TEST_SOURCES})
target_compile_features(bJITTests PRIVATE cxx_std_23)
target_link_libraries(bJITTests PRIVATE bJIT::bJIT)
# For the unit tests of bJIT's own parts, as CommitMapTest's of host pages larger than this
# machine's.
target_include_directories(bJITTests PRIVATE ${PROJECT_SOURCE_DIR}/bJIT/src)
target_precompile_headers(bJITTests PRIVATE ${BJIT_PRECOMPILED_HEADERS})
set_target_properties(bJITTests PROPERTIES CXX_EXTENSIONS OFF POSITION_INDEPENDENT_CODE ON FOLDER Tests)
add_test(NAME unit COMMAND bJITTests)
add_test(NAME unit-based COMMAND bJITTests --based)
add_test(NAME unit-interpreted COMMAND bJITTests --interpreted)
add_test(NAME unit-interpreted-based COMMAND bJITTests --interpreted --based)
if(BJIT_HOST_ARCHITECTURE STREQUAL "amd64")
    add_test(NAME unit-magnum COMMAND bJITTests --magnum)
    add_test(NAME unit-magnum-based COMMAND bJITTests --based --magnum)
    add_test(NAME unit-lowered COMMAND bJITTests --lowered)
    add_test(NAME unit-lowered-based COMMAND bJITTests --lowered --based)
    add_test(NAME unit-lowered-generic COMMAND bJITTests --lowered --without=forms --coherence)
    add_test(NAME unit-lowered-expanded COMMAND bJITTests --lowered --expand-all --coherence)
    # The switches of one stage together, as tools/check-modes.sh has them.
    add_test(NAME unit-lowered-plain-conditions COMMAND bJITTests --lowered --without=flags --without=demand --without=schedule --without=immediates --without=fused --without=status --without=reused --coherence)
    add_test(NAME unit-lowered-plain-boundary COMMAND bJITTests --lowered --without=homes --without=transitions --without=calls --without=found --without=landings --without=exitflags --without=shape --without=leftstatus --without=leftcontrols --without=chained --coherence)
    add_test(NAME unit-lowered-plain-registers COMMAND bJITTests --lowered --without=registers --without=frames --without=popped --without=addresses --without=indexed --without=absolute --without=updates --without=merged --without=through --without=advanced --without=divided --without=imaged --coherence)
    add_test(NAME unit-lowered-plain-writes COMMAND bJITTests --lowered --without=writes --without=targets --without=kept --without=marks --without=borrowed --without=remade --without=narrowed --coherence)
endif()

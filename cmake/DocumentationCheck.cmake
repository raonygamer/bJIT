# Fails the test run where a declaration lacks its Doxygen documentation, as CONVENTIONS.md
# requires: Doxygen writes the warnings to out/docs/warnings.txt. Exclude with: ctest -LE docs
find_program(BJIT_DOXYGEN NAMES doxygen)
if(BJIT_DOXYGEN)
    add_test(NAME docs COMMAND "${BJIT_DOXYGEN}" Doxyfile WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}")
    set_tests_properties(docs PROPERTIES LABELS docs)
endif()

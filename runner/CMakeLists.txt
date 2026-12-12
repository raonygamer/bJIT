add_executable(bJITRunner src/Main.cpp)
target_compile_features(bJITRunner PRIVATE cxx_std_23)
target_link_libraries(bJITRunner PRIVATE bJIT::bJIT)
# A position-dependent executable would load inside the guest's address range.
set_target_properties(bJITRunner PROPERTIES CXX_EXTENSIONS OFF POSITION_INDEPENDENT_CODE ON FOLDER Runner)
if(MSVC)
    target_compile_options(bJITRunner PRIVATE /W4 /permissive-)
else()
    target_compile_options(bJITRunner PRIVATE -Wall -Wextra -Wpedantic -Werror=shadow)
endif()

if(BJIT_BUILD_TESTS)
    add_test(NAME runner-smoke COMMAND bJITRunner)
endif()

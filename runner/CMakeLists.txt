add_executable(bJITRunner src/Main.cpp)
target_compile_features(bJITRunner PRIVATE cxx_std_23)
target_link_libraries(bJITRunner PRIVATE bJIT::bJIT)
set_target_properties(bJITRunner PROPERTIES CXX_EXTENSIONS OFF FOLDER Runner)
if(MSVC)
    target_compile_options(bJITRunner PRIVATE /W4 /permissive-)
else()
    target_compile_options(bJITRunner PRIVATE -Wall -Wextra -Wpedantic)
endif()

# A 32-bit Windows process only reaches the code range above 2 GB when large address aware.
if(WIN32 AND CMAKE_SIZEOF_VOID_P EQUAL 4)
    target_link_options(bJITRunner PRIVATE "$<IF:$<LINK_LANG_AND_ID:CXX,MSVC,Clang>,/LARGEADDRESSAWARE,LINKER:--large-address-aware>")
endif()

if(BJIT_BUILD_TESTS)
    add_test(NAME runner-smoke COMMAND bJITRunner)
endif()

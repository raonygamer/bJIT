add_executable(bJITRunner src/Main.cpp)
target_compile_features(bJITRunner PRIVATE cxx_std_23)
target_link_libraries(bJITRunner PRIVATE bJIT::Shared)
# A position-dependent executable would load inside the guest's address range. On Linux the
# executable is bjit-runner and finds libbJIT.so in its own folder.
set_target_properties(bJITRunner PROPERTIES CXX_EXTENSIONS OFF POSITION_INDEPENDENT_CODE ON FOLDER Runner)
if(UNIX)
    set_target_properties(bJITRunner PROPERTIES OUTPUT_NAME bjit-runner BUILD_RPATH "$ORIGIN" INSTALL_RPATH "$ORIGIN")
endif()
if(MSVC)
    target_compile_options(bJITRunner PRIVATE /W4 /permissive-)
else()
    target_compile_options(bJITRunner PRIVATE -Wall -Wextra -Wpedantic)
endif()

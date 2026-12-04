# Consumes the solution the way another project would: static link through add_subdirectory.
cmake_minimum_required(VERSION 3.25)
project(bJITEmbed LANGUAGES C CXX)

add_subdirectory(../.. bjit EXCLUDE_FROM_ALL)

add_executable(bJITEmbed ../../runner/src/Main.cpp)
target_link_libraries(bJITEmbed PRIVATE bJIT::bJIT)

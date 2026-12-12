add_executable(bJITBenchmark Main.cpp BenchmarkImage.cpp CodeGenerator.cpp)
target_compile_features(bJITBenchmark PRIVATE cxx_std_23)
target_link_libraries(bJITBenchmark PRIVATE bJIT::bJIT asmjit::asmjit)
set_target_properties(bJITBenchmark PROPERTIES CXX_EXTENSIONS OFF POSITION_INDEPENDENT_CODE ON FOLDER Benchmarks)

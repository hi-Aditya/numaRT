add_executable(overhead_probe overhead_probe.cpp)
target_link_libraries(overhead_probe PRIVATE numart)
target_compile_definitions(overhead_probe PRIVATE
  NUMART_BUILD_TYPE="${CMAKE_BUILD_TYPE}" NUMART_COMPILER_ID="${CMAKE_CXX_COMPILER_ID} ${CMAKE_CXX_COMPILER_VERSION}")

# The benchmark harness. Headers live here so tests/test_bench.cpp can use them directly.
add_executable(numart_bench numart_bench.cpp)
target_link_libraries(numart_bench PRIVATE numart)
target_include_directories(numart_bench PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
# Optional configuration E (OpenMP parallel for schedule(dynamic)); never required.
option(NUMART_BENCH_OPENMP "Build configuration E (OpenMP) if available" ON)
if(NUMART_BENCH_OPENMP)
  find_package(OpenMP COMPONENTS CXX QUIET)
endif()
if(OpenMP_CXX_FOUND)
  target_link_libraries(numart_bench PRIVATE OpenMP::OpenMP_CXX)
endif()

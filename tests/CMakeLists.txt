add_executable(test_topology test_topology.cpp)
target_link_libraries(test_topology PRIVATE numart)
add_test(NAME topology COMMAND test_topology)

add_executable(test_runtime test_runtime.cpp)
target_link_libraries(test_runtime PRIVATE numart)
add_test(NAME runtime COMMAND test_runtime)

add_executable(test_stealing test_stealing.cpp)
target_link_libraries(test_stealing PRIVATE numart)
add_test(NAME stealing COMMAND test_stealing)

add_executable(test_numa_memory test_numa_memory.cpp)
target_link_libraries(test_numa_memory PRIVATE numart)
add_test(NAME numa_memory COMMAND test_numa_memory)

# Benchmark harness: statistics, guards, workload determinism (headers live in benchmarks/).
add_executable(test_bench test_bench.cpp)
target_link_libraries(test_bench PRIVATE numart)
target_include_directories(test_bench PRIVATE ${CMAKE_SOURCE_DIR}/benchmarks)
if(NUMART_BENCH_OPENMP)
  find_package(OpenMP COMPONENTS CXX QUIET)
  if(OpenMP_CXX_FOUND)
    target_link_libraries(test_bench PRIVATE OpenMP::OpenMP_CXX)
  endif()
endif()
add_test(NAME bench_harness COMMAND test_bench)
if(TARGET numart_bench)
  add_test(NAME bench_selftest COMMAND numart_bench selftest --out ${CMAKE_CURRENT_BINARY_DIR}/bench_selftest)
endif()

# Race-window stress: links the build of the library that has schedule-perturbation points.
add_executable(test_stress test_stress.cpp)
target_link_libraries(test_stress PRIVATE numart_hooks)
add_test(NAME stress COMMAND test_stress)

set_tests_properties(topology runtime stealing stress numa_memory bench_harness PROPERTIES TIMEOUT 900)

# topo_dump --json must emit syntactically valid JSON.
find_package(Python3 COMPONENTS Interpreter)
if(Python3_FOUND AND NUMART_BUILD_EXAMPLES)
  add_test(NAME topo_dump_json_valid
           COMMAND sh -c "$<TARGET_FILE:topo_dump> --json | ${Python3_EXECUTABLE} -m json.tool > /dev/null")
endif()

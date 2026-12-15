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

# Race-window stress: links the build of the library that has schedule-perturbation points.
add_executable(test_stress test_stress.cpp)
target_link_libraries(test_stress PRIVATE numart_hooks)
add_test(NAME stress COMMAND test_stress)

set_tests_properties(topology runtime stealing stress numa_memory PROPERTIES TIMEOUT 900)

# topo_dump --json must emit syntactically valid JSON.
find_package(Python3 COMPONENTS Interpreter)
if(Python3_FOUND AND NUMART_BUILD_EXAMPLES)
  add_test(NAME topo_dump_json_valid
           COMMAND sh -c "$<TARGET_FILE:topo_dump> --json | ${Python3_EXECUTABLE} -m json.tool > /dev/null")
endif()

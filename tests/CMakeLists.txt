add_executable(test_topology test_topology.cpp)
target_link_libraries(test_topology PRIVATE numart)
add_test(NAME topology COMMAND test_topology)

# topo_dump --json must emit syntactically valid JSON.
find_package(Python3 COMPONENTS Interpreter)
if(Python3_FOUND AND NUMART_BUILD_EXAMPLES)
  add_test(NAME topo_dump_json_valid
           COMMAND sh -c "$<TARGET_FILE:topo_dump> --json | ${Python3_EXECUTABLE} -m json.tool > /dev/null")
endif()

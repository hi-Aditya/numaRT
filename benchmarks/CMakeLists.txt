add_executable(overhead_probe overhead_probe.cpp)
target_link_libraries(overhead_probe PRIVATE numart)
target_compile_definitions(overhead_probe PRIVATE
  NUMART_BUILD_TYPE="${CMAKE_BUILD_TYPE}" NUMART_COMPILER_ID="${CMAKE_CXX_COMPILER_ID} ${CMAKE_CXX_COMPILER_VERSION}")

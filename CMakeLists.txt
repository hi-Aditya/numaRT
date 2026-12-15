cmake_minimum_required(VERSION 3.20)
project(numart VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "Build type" FORCE)
endif()

option(NUMART_BUILD_TESTS "Build tests" ON)
option(NUMART_BUILD_EXAMPLES "Build examples" ON)
# Sanitizer selection, e.g. -DNUMART_SANITIZE=address,undefined  or  =thread
set(NUMART_SANITIZE "" CACHE STRING "Value for -fsanitize= (empty = none)")

# Flags every target inherits (warnings + optional sanitizers).
add_library(numart_options INTERFACE)
target_compile_options(numart_options INTERFACE -Wall -Wextra -Wpedantic -Wshadow)
if(NUMART_SANITIZE)
  target_compile_options(numart_options INTERFACE
    -fsanitize=${NUMART_SANITIZE} -fno-omit-frame-pointer -fno-sanitize-recover=all)
  target_link_options(numart_options INTERFACE -fsanitize=${NUMART_SANITIZE})
endif()

find_package(Threads REQUIRED)

add_library(numart STATIC src/topology.cpp)
target_include_directories(numart PUBLIC include)
target_link_libraries(numart PUBLIC numart_options Threads::Threads)

if(NUMART_BUILD_EXAMPLES)
  add_subdirectory(examples)
endif()

if(NUMART_BUILD_TESTS)
  enable_testing()
  add_subdirectory(tests)
endif()

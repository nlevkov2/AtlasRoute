cmake_minimum_required(VERSION 3.20)
project(AtlasRoute CXX)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
enable_testing()

add_library(marketlab_core marketlab/src/event_kernel.cpp)
target_include_directories(marketlab_core PUBLIC marketlab/include)

add_executable(atlas-marketlab marketlab/src/main.cpp)
target_link_libraries(atlas-marketlab PRIVATE marketlab_core)

add_executable(event_kernel_test marketlab/tests/event_kernel_test.cpp)
target_link_libraries(event_kernel_test PRIVATE marketlab_core)
add_test(NAME event_kernel_test COMMAND event_kernel_test)

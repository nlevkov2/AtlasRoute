cmake_minimum_required(VERSION 3.20)
project(AtlasRoute CXX)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
enable_testing()

option(ATLAS_SANITIZE "Build with AddressSanitizer and UBSan" OFF)
if(ATLAS_SANITIZE)
  add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
  add_link_options(-fsanitize=address,undefined)
endif()

find_package(Boost 1.80 CONFIG REQUIRED)
find_package(Threads REQUIRED)

add_library(marketlab_core
  marketlab/src/event_kernel.cpp
  marketlab/src/order_book.cpp
  marketlab/src/protocol.cpp
  marketlab/src/gateway.cpp
  marketlab/src/tcp_server.cpp
  marketlab/src/background_generator.cpp
  marketlab/src/md_protocol.cpp
  marketlab/src/md_publisher.cpp
  marketlab/src/md_transport.cpp
  marketlab/src/segment_engine.cpp
  marketlab/src/allocation.cpp)
target_include_directories(marketlab_core PUBLIC marketlab/include)
target_compile_options(marketlab_core PRIVATE -Wall -Wextra)
target_link_libraries(marketlab_core PUBLIC Boost::headers Threads::Threads)

add_executable(atlas-marketlab marketlab/src/main.cpp)
target_link_libraries(atlas-marketlab PRIVATE marketlab_core)

foreach(t event_kernel order_book gateway tcp_server background_generator market_data segment_engine allocation)
  add_executable(${t}_test marketlab/tests/${t}_test.cpp)
  target_link_libraries(${t}_test PRIVATE marketlab_core)
  add_test(NAME ${t}_test COMMAND ${t}_test)
endforeach()
target_compile_definitions(allocation_test PRIVATE ATLAS_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
set_tests_properties(tcp_server_test market_data_test PROPERTIES TIMEOUT 30)

find_package(Python3 COMPONENTS Interpreter REQUIRED)
add_test(NAME mdp3_inspect_test COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tools/test_mdp3_inspect.py)

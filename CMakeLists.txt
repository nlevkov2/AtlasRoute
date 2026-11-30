cmake_minimum_required(VERSION 3.20)
project(AtlasRoute CXX)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
enable_testing()

add_library(marketlab_core marketlab/src/event_kernel.cpp marketlab/src/order_book.cpp
            marketlab/src/protocol.cpp marketlab/src/gateway.cpp)
target_include_directories(marketlab_core PUBLIC marketlab/include)

add_executable(atlas-marketlab marketlab/src/main.cpp)
target_link_libraries(atlas-marketlab PRIVATE marketlab_core)

add_executable(event_kernel_test marketlab/tests/event_kernel_test.cpp)
target_link_libraries(event_kernel_test PRIVATE marketlab_core)
add_test(NAME event_kernel_test COMMAND event_kernel_test)

add_executable(order_book_test marketlab/tests/order_book_test.cpp)
target_link_libraries(order_book_test PRIVATE marketlab_core)
add_test(NAME order_book_test COMMAND order_book_test)

add_executable(gateway_test marketlab/tests/gateway_test.cpp)
target_link_libraries(gateway_test PRIVATE marketlab_core)
add_test(NAME gateway_test COMMAND gateway_test)

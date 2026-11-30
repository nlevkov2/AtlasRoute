cmake_minimum_required(VERSION 3.20)
project(AtlasRoute CXX)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

add_executable(atlas-marketlab marketlab/src/main.cpp)
target_include_directories(atlas-marketlab PRIVATE marketlab/include)

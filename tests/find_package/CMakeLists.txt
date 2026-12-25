# Builds a small program against an installed nhttp, as another project would.
cmake_minimum_required(VERSION 3.25)
project(nhttp_find_package_test LANGUAGES CXX)

find_package(nhttp 0.1 REQUIRED)
add_executable(consumer main.cpp)
target_link_libraries(consumer PRIVATE nhttp::nhttp)

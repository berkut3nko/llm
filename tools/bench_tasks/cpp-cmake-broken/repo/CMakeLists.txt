cmake_minimum_required(VERSION 3.20)
project(inventory CXX)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

add_library(inventory STATIC src/inventory.cpp src/report.cpp)
target_include_directories(inventory PUBLIC src)

enable_testing()
add_executable(test_inventory tests/test_inventory.cpp)
target_link_libraries(test_inventory PRIVATE inventory)
add_test(NAME inventory COMMAND test_inventory)

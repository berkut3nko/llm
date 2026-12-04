cmake_minimum_required(VERSION 3.20)
project(vecdemo CXX)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

add_library(vec STATIC src/vec2.cpp src/physics.cpp)
target_include_directories(vec PUBLIC src)

add_executable(demo src/main.cpp)
target_link_libraries(demo PRIVATE vec)

enable_testing()
add_executable(test_vec2 tests/test_vec2.cpp)
target_link_libraries(test_vec2 PRIVATE vec)
add_test(NAME vec2 COMMAND test_vec2)

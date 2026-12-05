cmake_minimum_required(VERSION 3.16)
project(water_purifier_host_tests C)

set(CMAKE_C_STANDARD 11)

add_executable(test_log_ring
    test_log_ring.c
    stubs/stub.c
    ../../main/log_ring.c
)
target_include_directories(test_log_ring PRIVATE
    ../../main/include
    stubs
)
target_compile_definitions(test_log_ring PRIVATE LOG_RING_NO_WALL_TIME)
if (MSVC)
    target_compile_options(test_log_ring PRIVATE /W4)
else()
    target_compile_options(test_log_ring PRIVATE -Wall -Wextra -Werror)
endif()

enable_testing()
add_test(NAME log_ring COMMAND test_log_ring)

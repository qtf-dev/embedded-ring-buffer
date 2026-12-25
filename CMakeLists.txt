cmake_minimum_required(VERSION 3.14)
project(ring_buffer C)

set(CMAKE_C_STANDARD 99)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

option(RB_BUILD_TESTS "Build ring_buffer unit tests" ON)

add_library(ring_buffer STATIC
    Src/ring_buffer.c
)

target_include_directories(ring_buffer
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/Inc>
        $<INSTALL_INTERFACE:include>
)

if(MSVC)
    target_compile_options(ring_buffer PRIVATE /W4 /WX)
else()
    target_compile_options(ring_buffer PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow)
endif()

if(RB_BUILD_TESTS)
    enable_testing()
    add_executable(test_ring_buffer tests/test_ring_buffer.c)
    target_link_libraries(test_ring_buffer PRIVATE ring_buffer)
    if(MSVC)
        target_compile_options(test_ring_buffer PRIVATE /W4 /WX)
    else()
        target_compile_options(test_ring_buffer PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow)
    endif()
    add_test(NAME ring_buffer_unit_tests COMMAND test_ring_buffer)
endif()

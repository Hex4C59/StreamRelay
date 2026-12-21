cmake_minimum_required(VERSION 3.16)
project(StreamRelay LANGUAGES CXX)

add_executable(streamrelay src/main.cpp)
set_target_properties(streamrelay PROPERTIES
    CXX_STANDARD 17
    CXX_STANDARD_REQUIRED YES
    CXX_EXTENSIONS NO
)

if(CMAKE_CXX_COMPILER_ID MATCHES "^(GNU|Clang)$")
    target_compile_options(streamrelay PRIVATE -Wall -Wextra -Wpedantic)
endif()

set(STREAMRELAY_SANITIZER "none" CACHE STRING "Instrumentation for StreamRelay targets")
set_property(CACHE STREAMRELAY_SANITIZER PROPERTY STRINGS none asan-ubsan tsan)
if(STREAMRELAY_SANITIZER STREQUAL "asan-ubsan")
    set(sanitizer_option -fsanitize=address,undefined)
elseif(STREAMRELAY_SANITIZER STREQUAL "tsan")
    set(sanitizer_option -fsanitize=thread)
elseif(NOT STREAMRELAY_SANITIZER STREQUAL "none")
    message(FATAL_ERROR "Unsupported STREAMRELAY_SANITIZER: ${STREAMRELAY_SANITIZER}")
endif()

if(NOT STREAMRELAY_SANITIZER STREQUAL "none")
    target_compile_options(streamrelay PRIVATE
        ${sanitizer_option} -fno-omit-frame-pointer -fno-sanitize-recover=all)
    target_link_options(streamrelay PRIVATE ${sanitizer_option})
endif()

include(CTest)
if(BUILD_TESTING)
    add_test(NAME startup_smoke COMMAND streamrelay)
    set_tests_properties(startup_smoke PROPERTIES TIMEOUT 5)
endif()

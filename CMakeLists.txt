cmake_minimum_required(VERSION 3.16)
project(StreamRelay LANGUAGES CXX)

find_package(Threads REQUIRED)
find_package(OpenSSL 3.0 REQUIRED COMPONENTS SSL Crypto)
set(STREAMRELAY_SANITIZER "none" CACHE STRING "Instrumentation for StreamRelay targets")
set_property(CACHE STREAMRELAY_SANITIZER PROPERTY STRINGS none asan-ubsan tsan)
if(STREAMRELAY_SANITIZER STREQUAL "asan-ubsan")
    set(sanitizer_option -fsanitize=address,undefined)
elseif(STREAMRELAY_SANITIZER STREQUAL "tsan")
    set(sanitizer_option -fsanitize=thread)
elseif(NOT STREAMRELAY_SANITIZER STREQUAL "none")
    message(FATAL_ERROR "Unsupported STREAMRELAY_SANITIZER: ${STREAMRELAY_SANITIZER}")
endif()

function(configure_target target)
    set_target_properties(${target} PROPERTIES
        CXX_STANDARD 17 CXX_STANDARD_REQUIRED YES CXX_EXTENSIONS NO)
    if(CMAKE_CXX_COMPILER_ID MATCHES "^(GNU|Clang)$")
        target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    if(NOT STREAMRELAY_SANITIZER STREQUAL "none")
        target_compile_options(${target} PRIVATE
            ${sanitizer_option} -fno-omit-frame-pointer -fno-sanitize-recover=all)
        target_link_options(${target} PRIVATE ${sanitizer_option})
    endif()
endfunction()

add_library(streamrelay_network STATIC src/net/server.cpp src/net/worker.cpp)
target_include_directories(streamrelay_network PUBLIC src)
target_link_libraries(streamrelay_network PUBLIC Threads::Threads)
configure_target(streamrelay_network)

add_library(streamrelay_access STATIC src/access/control.cpp)
target_include_directories(streamrelay_access PUBLIC src)
target_link_libraries(streamrelay_access PUBLIC Threads::Threads OpenSSL::Crypto)
configure_target(streamrelay_access)

add_library(streamrelay_rtmp STATIC
    src/protocol/rtmp/amf0.cpp
    src/protocol/rtmp/chunk.cpp
    src/protocol/rtmp/handshake.cpp
    src/protocol/rtmp/registry.cpp
    src/protocol/rtmp/session.cpp
    src/protocol/rtmp/stream_key.cpp)
target_include_directories(streamrelay_rtmp PUBLIC src)
target_link_libraries(streamrelay_rtmp PUBLIC streamrelay_network streamrelay_access)
configure_target(streamrelay_rtmp)

add_library(streamrelay_media STATIC
    src/media/codec.cpp
    src/media/gop_cache.cpp
    src/media/payload_pool.cpp
    src/media/slow_reader.cpp
    src/media/stream_hub.cpp)
target_include_directories(streamrelay_media PUBLIC src)
target_link_libraries(streamrelay_media PUBLIC Threads::Threads)
configure_target(streamrelay_media)

add_library(streamrelay_hls STATIC
    src/protocol/hls/bitstream.cpp
    src/protocol/hls/hls_manager.cpp
    src/protocol/hls/ts_muxer.cpp)
target_include_directories(streamrelay_hls PUBLIC src)
target_link_libraries(streamrelay_hls PUBLIC streamrelay_media Threads::Threads)
configure_target(streamrelay_hls)

add_library(streamrelay_flv STATIC
    src/protocol/flv/demuxer.cpp
    src/protocol/flv/http_session.cpp
    src/protocol/flv/muxer.cpp)
target_include_directories(streamrelay_flv PUBLIC src)
target_link_libraries(streamrelay_flv PUBLIC streamrelay_hls streamrelay_media streamrelay_rtmp streamrelay_network streamrelay_access)
configure_target(streamrelay_flv)

add_library(streamrelay_cluster STATIC
    src/cluster/edge_relay.cpp
    src/cluster/http_flv_upstream.cpp)
target_include_directories(streamrelay_cluster PUBLIC src)
target_link_libraries(streamrelay_cluster PUBLIC
    streamrelay_flv streamrelay_hls streamrelay_media Threads::Threads
    OpenSSL::SSL OpenSSL::Crypto)
configure_target(streamrelay_cluster)

add_library(streamrelay_rtc STATIC
    src/rtc/rtp_packet.cpp
    src/rtc/rtcp_packet.cpp
    src/rtc/rtc_server.cpp)
target_include_directories(streamrelay_rtc PUBLIC src)
target_link_libraries(streamrelay_rtc PUBLIC streamrelay_access streamrelay_network Threads::Threads)
configure_target(streamrelay_rtc)

add_executable(streamrelay src/main.cpp)
target_link_libraries(streamrelay PRIVATE streamrelay_rtc streamrelay_cluster streamrelay_flv streamrelay_hls streamrelay_rtmp streamrelay_media streamrelay_access)
configure_target(streamrelay)

add_executable(streamrelay_loadtest tools/loadtest.cpp)
target_link_libraries(streamrelay_loadtest PRIVATE Threads::Threads)
configure_target(streamrelay_loadtest)

include(CTest)
if(BUILD_TESTING)
    find_package(GTest 1.17.0 EXACT CONFIG REQUIRED)
    include(GoogleTest)
    add_executable(network_tests tests/network_test.cpp)
    target_link_libraries(network_tests PRIVATE streamrelay_network GTest::gtest_main)
    configure_target(network_tests)
    gtest_discover_tests(network_tests PROPERTIES TIMEOUT 10)

    add_executable(rtmp_tests tests/rtmp_test.cpp)
    target_link_libraries(rtmp_tests PRIVATE streamrelay_rtmp GTest::gtest_main)
    configure_target(rtmp_tests)
    gtest_discover_tests(rtmp_tests PROPERTIES TIMEOUT 10)

    add_executable(media_tests tests/media_test.cpp)
    target_link_libraries(media_tests PRIVATE streamrelay_media streamrelay_rtmp GTest::gtest_main)
    configure_target(media_tests)
    gtest_discover_tests(media_tests PROPERTIES TIMEOUT 10)

    add_executable(flv_tests tests/flv_test.cpp)
    target_link_libraries(flv_tests PRIVATE streamrelay_flv GTest::gtest_main)
    configure_target(flv_tests)
    gtest_discover_tests(flv_tests PROPERTIES TIMEOUT 10)

    add_executable(pool_slow_reader_tests tests/pool_slow_reader_test.cpp)
    target_link_libraries(pool_slow_reader_tests PRIVATE streamrelay_flv streamrelay_media streamrelay_network GTest::gtest_main)
    configure_target(pool_slow_reader_tests)
    gtest_discover_tests(pool_slow_reader_tests PROPERTIES TIMEOUT 15)

    add_executable(hls_tests tests/hls_test.cpp)
    target_link_libraries(hls_tests PRIVATE streamrelay_flv streamrelay_hls streamrelay_media GTest::gtest_main)
    configure_target(hls_tests)
    gtest_discover_tests(hls_tests PROPERTIES TIMEOUT 15)

    add_executable(edge_relay_tests tests/edge_relay_test.cpp)
    target_link_libraries(edge_relay_tests PRIVATE streamrelay_cluster streamrelay_flv streamrelay_hls streamrelay_media GTest::gtest_main)
    configure_target(edge_relay_tests)
    gtest_discover_tests(edge_relay_tests PROPERTIES TIMEOUT 15)

    add_executable(http_flv_upstream_tls_tests tests/http_flv_upstream_tls_test.cpp)
    target_link_libraries(http_flv_upstream_tls_tests PRIVATE streamrelay_cluster GTest::gtest_main)
    configure_target(http_flv_upstream_tls_tests)
    gtest_discover_tests(http_flv_upstream_tls_tests PROPERTIES TIMEOUT 15)

    add_executable(access_control_tests tests/access_control_test.cpp)
    target_link_libraries(access_control_tests PRIVATE streamrelay_access streamrelay_network GTest::gtest_main)
    configure_target(access_control_tests)
    gtest_discover_tests(access_control_tests PROPERTIES TIMEOUT 15)

    add_executable(rtc_tests tests/rtc_test.cpp)
    target_link_libraries(rtc_tests PRIVATE streamrelay_rtc streamrelay_access streamrelay_network GTest::gtest_main)
    configure_target(rtc_tests)
    gtest_discover_tests(rtc_tests PROPERTIES TIMEOUT 15)

    find_package(Python3 3.8 REQUIRED COMPONENTS Interpreter)
    add_test(NAME process_lifecycle
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/process_test.py
                $<TARGET_FILE:streamrelay> -v)
    set_tests_properties(process_lifecycle PROPERTIES TIMEOUT 60)

    add_test(NAME access_process_lifecycle
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/access_process_test.py
                $<TARGET_FILE:streamrelay> -v)
    set_tests_properties(access_process_lifecycle PROPERTIES TIMEOUT 60)

    add_test(NAME listen_address_lifecycle
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/listen_address_test.py
                $<TARGET_FILE:streamrelay> -v)
    set_tests_properties(listen_address_lifecycle PROPERTIES TIMEOUT 60)

    add_test(NAME auth_relay_process_lifecycle
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/auth_relay_process_test.py
                $<TARGET_FILE:streamrelay> -v)
    set_tests_properties(auth_relay_process_lifecycle PROPERTIES TIMEOUT 90)

    add_test(NAME tls_relay_process_lifecycle
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/tls_relay_process_test.py
                $<TARGET_FILE:streamrelay>)
    set_tests_properties(tls_relay_process_lifecycle PROPERTIES TIMEOUT 60)

    add_test(NAME grant_state_process_lifecycle
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/grant_state_process_test.py
                $<TARGET_FILE:streamrelay>)
    set_tests_properties(grant_state_process_lifecycle PROPERTIES TIMEOUT 60)

    add_test(NAME rtc_process_lifecycle
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/rtc_process_test.py
                $<TARGET_FILE:streamrelay> -v)
    set_tests_properties(rtc_process_lifecycle PROPERTIES TIMEOUT 60)

    add_test(NAME rtc_impairment
        COMMAND ${Python3_EXECUTABLE} -I -B ${CMAKE_CURRENT_SOURCE_DIR}/tests/rtc_impairment_test.py
                ${CMAKE_CURRENT_SOURCE_DIR}/tools/rtc_impairment.py)
    set_tests_properties(rtc_impairment PROPERTIES TIMEOUT 30)

    add_test(NAME loadtest_smoke
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/loadtest_test.py
                $<TARGET_FILE:streamrelay> $<TARGET_FILE:streamrelay_loadtest> -v)
    set_tests_properties(loadtest_smoke PROPERTIES TIMEOUT 60)

    add_test(NAME m15_report
        COMMAND ${Python3_EXECUTABLE} -B ${CMAKE_CURRENT_SOURCE_DIR}/tests/m15_report_test.py -v)
    set_tests_properties(m15_report PROPERTIES TIMEOUT 15)
endif()

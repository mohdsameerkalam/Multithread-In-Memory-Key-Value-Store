cmake_minimum_required(VERSION 3.20)

project(MemKV VERSION 0.6.0 LANGUAGES CXX)

option(MEMKV_ENABLE_TSAN "Build storage targets with ThreadSanitizer" OFF)

if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
    message(FATAL_ERROR "MemKV networking uses Linux epoll and accept4; configure on Linux")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(Threads REQUIRED)

find_package(Git QUIET)
set(MEMKV_GIT_COMMIT "unavailable")
if(Git_FOUND)
    execute_process(
        COMMAND "${GIT_EXECUTABLE}" rev-parse --short=12 HEAD
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
        RESULT_VARIABLE MEMKV_GIT_RESULT
        OUTPUT_VARIABLE MEMKV_GIT_OUTPUT
        ERROR_QUIET
        OUTPUT_STRIP_TRAILING_WHITESPACE
    )
    if(MEMKV_GIT_RESULT EQUAL 0 AND NOT MEMKV_GIT_OUTPUT STREQUAL "")
        set(MEMKV_GIT_COMMIT "${MEMKV_GIT_OUTPUT}")
    endif()
endif()

function(memkv_enable_warnings target)
    target_compile_options(${target} PRIVATE
        -Wall
        -Wextra
        -Wpedantic
        -Wconversion
        -Wshadow
    )
endfunction()

function(memkv_enable_tsan target)
    if(MEMKV_ENABLE_TSAN)
        target_compile_options(${target} PRIVATE -fsanitize=thread -fno-omit-frame-pointer)
        target_link_options(${target} PRIVATE -fsanitize=thread)
    endif()
endfunction()

add_library(memkv_foundation STATIC
    src/config/config.cpp
    src/logging/log_level.cpp
    src/logging/logger.cpp
)
target_include_directories(memkv_foundation PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_link_libraries(memkv_foundation PUBLIC Threads::Threads)
target_compile_definitions(memkv_foundation PUBLIC
    "MEMKV_VERSION=\"${PROJECT_VERSION}\""
    "MEMKV_GIT_COMMIT=\"${MEMKV_GIT_COMMIT}\""
    "MEMKV_COMPILER=\"${CMAKE_CXX_COMPILER_ID} ${CMAKE_CXX_COMPILER_VERSION}\""
    "MEMKV_BUILD_TYPE=\"$<CONFIG>\""
)
memkv_enable_warnings(memkv_foundation)

add_library(memkv_storage STATIC
    src/concurrency/thread_pool_impl.cpp
    src/concurrency/timer_wheel.cpp
    src/storage/kv_store.cpp
)
target_include_directories(memkv_storage PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_link_libraries(memkv_storage PUBLIC Threads::Threads)
memkv_enable_warnings(memkv_storage)
memkv_enable_tsan(memkv_storage)

add_library(memkv_persistence STATIC
    src/persistence/wal_format.cpp
    src/persistence/wal.cpp
    src/persistence/recovery.cpp
    src/persistence/persistent_store.cpp
)
target_include_directories(memkv_persistence PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_include_directories(memkv_persistence PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src/persistence")
target_link_libraries(memkv_persistence PUBLIC memkv_storage Threads::Threads)
memkv_enable_warnings(memkv_persistence)
memkv_enable_tsan(memkv_persistence)

add_library(memkv_protocol STATIC
    src/protocol/command.cpp
    src/protocol/dispatcher.cpp
    src/protocol/parser.cpp
    src/protocol/response_serializer.cpp
    src/protocol/session.cpp
)
target_include_directories(memkv_protocol PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
memkv_enable_warnings(memkv_protocol)

add_library(memkv_network STATIC
    src/network/connection.cpp
    src/network/connection_manager.cpp
    src/network/event_loop.cpp
    src/network/tcp_listener.cpp
    src/network/tcp_server.cpp
)
target_include_directories(memkv_network PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_link_libraries(memkv_network PUBLIC memkv_foundation)
memkv_enable_warnings(memkv_network)

add_executable(memkv_server src/server/main.cpp)
target_link_libraries(memkv_server PRIVATE memkv_network)
memkv_enable_warnings(memkv_server)

add_executable(memkv_benchmark benchmarks/main.cpp)
target_link_libraries(memkv_benchmark PRIVATE memkv_foundation)
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/benchmarks/result_schema.json" MEMKV_BENCHMARK_SCHEMA)
file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/generated/memkv")
configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/cmake/benchmark_schema.hpp.in"
    "${CMAKE_CURRENT_BINARY_DIR}/generated/memkv/benchmark_schema.hpp"
    @ONLY
)
target_include_directories(memkv_benchmark PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/generated")
memkv_enable_warnings(memkv_benchmark)

add_executable(memkv_storage_benchmark benchmarks/storage_main.cpp)
target_link_libraries(memkv_storage_benchmark PRIVATE memkv_storage memkv_foundation)
memkv_enable_warnings(memkv_storage_benchmark)
memkv_enable_tsan(memkv_storage_benchmark)

add_executable(memkv_expiration_benchmark benchmarks/expiration_main.cpp)
target_link_libraries(memkv_expiration_benchmark PRIVATE memkv_storage memkv_foundation)
memkv_enable_warnings(memkv_expiration_benchmark)
memkv_enable_tsan(memkv_expiration_benchmark)

add_executable(memkv_wal_benchmark benchmarks/wal_main.cpp)
target_link_libraries(memkv_wal_benchmark PRIVATE memkv_persistence memkv_foundation)
memkv_enable_warnings(memkv_wal_benchmark)
memkv_enable_tsan(memkv_wal_benchmark)

include(CTest)
if(BUILD_TESTING)
    add_executable(memkv_tests
        tests/test_main.cpp
        tests/config_tests.cpp
        tests/logger_tests.cpp
        tests/status_result_tests.cpp
    )
    target_include_directories(memkv_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/tests")
    target_link_libraries(memkv_tests PRIVATE memkv_foundation)
    memkv_enable_warnings(memkv_tests)

    add_executable(memkv_protocol_tests tests/protocol_tests.cpp)
    target_include_directories(memkv_protocol_tests PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/tests")
    target_link_libraries(memkv_protocol_tests PRIVATE memkv_protocol)
    memkv_enable_warnings(memkv_protocol_tests)

    add_executable(memkv_network_unit_tests tests/network_unit_tests.cpp)
    target_include_directories(memkv_network_unit_tests PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/tests")
    target_link_libraries(memkv_network_unit_tests PRIVATE memkv_network)
    memkv_enable_warnings(memkv_network_unit_tests)

    add_executable(memkv_network_integration_tests tests/network_integration_tests.cpp)
    target_include_directories(memkv_network_integration_tests PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/tests")
    target_link_libraries(memkv_network_integration_tests PRIVATE memkv_network)
    memkv_enable_warnings(memkv_network_integration_tests)

    add_executable(memkv_storage_tests tests/storage_tests.cpp)
    target_include_directories(memkv_storage_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/tests")
    target_link_libraries(memkv_storage_tests PRIVATE memkv_storage)
    memkv_enable_warnings(memkv_storage_tests)
    memkv_enable_tsan(memkv_storage_tests)

    add_executable(memkv_concurrency_expiration_tests
        tests/concurrency_expiration_tests.cpp)
    target_include_directories(memkv_concurrency_expiration_tests PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/tests")
    target_link_libraries(memkv_concurrency_expiration_tests PRIVATE memkv_storage)
    memkv_enable_warnings(memkv_concurrency_expiration_tests)
    memkv_enable_tsan(memkv_concurrency_expiration_tests)

    add_executable(memkv_persistence_tests tests/persistence_tests.cpp)
    target_include_directories(memkv_persistence_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/tests")
    target_link_libraries(memkv_persistence_tests PRIVATE memkv_persistence)
    memkv_enable_warnings(memkv_persistence_tests)
    memkv_enable_tsan(memkv_persistence_tests)

    add_executable(memkv_storage_stress_tests tests/storage_stress_tests.cpp)
    target_include_directories(memkv_storage_stress_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/tests")
    target_link_libraries(memkv_storage_stress_tests PRIVATE memkv_storage)
    memkv_enable_warnings(memkv_storage_stress_tests)
    memkv_enable_tsan(memkv_storage_stress_tests)

    add_test(NAME unit.foundation COMMAND memkv_tests)
    add_test(NAME unit.protocol COMMAND memkv_protocol_tests)
    add_test(NAME unit.network COMMAND memkv_network_unit_tests)
    add_test(NAME integration.network COMMAND memkv_network_integration_tests)
    add_test(NAME unit.storage COMMAND memkv_storage_tests)
    add_test(NAME unit.concurrency_expiration COMMAND memkv_concurrency_expiration_tests)
    set_tests_properties(unit.concurrency_expiration PROPERTIES
        LABELS "storage;concurrency;expiration")
    add_test(NAME unit.persistence COMMAND memkv_persistence_tests)
    set_tests_properties(unit.persistence PROPERTIES LABELS "persistence;wal;recovery")
    add_test(NAME stress.storage COMMAND memkv_storage_stress_tests)
    set_tests_properties(stress.storage PROPERTIES LABELS "stress")
    set_tests_properties(unit.storage PROPERTIES LABELS "storage;concurrency")
    add_test(
        NAME integration.server_cli
        COMMAND "${CMAKE_COMMAND}"
            "-DSERVER=$<TARGET_FILE:memkv_server>"
            "-DINVALID_CONFIG=${CMAKE_CURRENT_SOURCE_DIR}/tests/data/invalid.conf"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/integration/server_cli_test.cmake"
    )
    add_test(
        NAME integration.benchmark_cli
        COMMAND "${CMAKE_COMMAND}"
            "-DBENCHMARK=$<TARGET_FILE:memkv_benchmark>"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/integration/benchmark_cli_test.cmake"
    )
endif()

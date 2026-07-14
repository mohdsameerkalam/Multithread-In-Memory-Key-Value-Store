if(NOT DEFINED BENCHMARK)
    message(FATAL_ERROR "BENCHMARK is required")
endif()

execute_process(
    COMMAND "${BENCHMARK}" --list
    RESULT_VARIABLE LIST_RESULT
    OUTPUT_VARIABLE LIST_STDOUT
    ERROR_VARIABLE LIST_STDERR
)
if(NOT LIST_RESULT EQUAL 0)
    message(FATAL_ERROR "benchmark listing failed: ${LIST_STDERR}")
endif()
if(NOT LIST_STDOUT MATCHES "available_benchmarks")
    message(FATAL_ERROR "benchmark listing is malformed: ${LIST_STDOUT}")
endif()

execute_process(
    COMMAND "${BENCHMARK}" --schema
    RESULT_VARIABLE SCHEMA_RESULT
    OUTPUT_VARIABLE SCHEMA_STDOUT
    ERROR_VARIABLE SCHEMA_STDERR
)
if(NOT SCHEMA_RESULT EQUAL 0)
    message(FATAL_ERROR "benchmark schema command failed: ${SCHEMA_STDERR}")
endif()
foreach(REQUIRED_TEXT "throughput_ops_sec" "latency_p99_us" "errors")
    string(FIND "${SCHEMA_STDOUT}" "${REQUIRED_TEXT}" POSITION)
    if(POSITION EQUAL -1)
        message(FATAL_ERROR "benchmark schema is missing ${REQUIRED_TEXT}")
    endif()
endforeach()


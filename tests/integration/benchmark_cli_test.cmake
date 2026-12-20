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
foreach(REQUIRED_TEXT "schema_version" "repetitions" "classification")
    string(FIND "${SCHEMA_STDOUT}" "${REQUIRED_TEXT}" POSITION)
    if(POSITION EQUAL -1)
        message(FATAL_ERROR "benchmark schema is missing ${REQUIRED_TEXT}")
    endif()
endforeach()
# A small verified fixed-operation run exercises configuration, execution, and JSON.
execute_process(
    COMMAND "${BENCHMARK}"
        --mode microbenchmark --benchmark storage_mixed
        --clients 1 --workers 1 --operations 50 --warmup-ms 0
        --keys 10 --key-size 16 --value-size 32
        --get-percent 50 --set-percent 40 --delete-percent 10 --ttl-percent 0
        --seed 123 --verify true
    RESULT_VARIABLE VERIFIED_RESULT
    OUTPUT_VARIABLE VERIFIED_STDOUT
    ERROR_VARIABLE VERIFIED_STDERR
)
if(NOT VERIFIED_RESULT EQUAL 0)
    message(FATAL_ERROR "small verified benchmark failed: ${VERIFIED_STDERR}")
endif()
string(JSON VERIFIED_SCHEMA ERROR_VARIABLE JSON_ERROR GET "${VERIFIED_STDOUT}" schema_version)
if(JSON_ERROR OR NOT VERIFIED_SCHEMA EQUAL 2)
    message(FATAL_ERROR "small verified benchmark did not emit schema v2 JSON: ${JSON_ERROR}")
endif()
string(JSON VERIFIED_VALID GET "${VERIFIED_STDOUT}" valid)
if(NOT VERIFIED_VALID)
    message(FATAL_ERROR "small verified benchmark was not valid")
endif()

# A short multi-client fixed-duration run exercises coordinated start and stop.
execute_process(
    COMMAND "${BENCHMARK}"
        --mode embedded --benchmark storage_get
        --clients 2 --workers 2 --duration-ms 20 --warmup-ms 0
        --keys 10 --key-size 16 --value-size 32 --seed 456
    RESULT_VARIABLE DURATION_RESULT
    OUTPUT_VARIABLE DURATION_STDOUT
    ERROR_VARIABLE DURATION_STDERR
)
if(NOT DURATION_RESULT EQUAL 0)
    message(FATAL_ERROR "multi-client duration benchmark failed: ${DURATION_STDERR}")
endif()
string(JSON DURATION_VALID ERROR_VARIABLE DURATION_JSON_ERROR GET "${DURATION_STDOUT}" valid)
if(DURATION_JSON_ERROR OR NOT DURATION_VALID)
    message(FATAL_ERROR "multi-client duration benchmark emitted invalid JSON")
endif()

# Invalid ratios must fail without starting a run.
execute_process(
    COMMAND "${BENCHMARK}" --get-percent 99
    RESULT_VARIABLE INVALID_RESULT
    OUTPUT_VARIABLE INVALID_STDOUT
    ERROR_VARIABLE INVALID_STDERR
)
if(INVALID_RESULT EQUAL 0)
    message(FATAL_ERROR "invalid benchmark configuration unexpectedly succeeded")
endif()

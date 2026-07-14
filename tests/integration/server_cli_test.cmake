if(NOT DEFINED SERVER OR NOT DEFINED INVALID_CONFIG)
    message(FATAL_ERROR "SERVER and INVALID_CONFIG are required")
endif()

execute_process(
    COMMAND "${SERVER}" --help
    RESULT_VARIABLE HELP_RESULT
    OUTPUT_VARIABLE HELP_STDOUT
    ERROR_VARIABLE HELP_STDERR
)
if(NOT HELP_RESULT EQUAL 0 OR NOT HELP_STDOUT MATCHES "Usage: memkv_server")
    message(FATAL_ERROR "server help failed: ${HELP_STDERR}")
endif()

execute_process(
    COMMAND "${SERVER}" --config "${INVALID_CONFIG}"
    RESULT_VARIABLE INVALID_RESULT
    OUTPUT_VARIABLE INVALID_STDOUT
    ERROR_VARIABLE INVALID_STDERR
)
if(INVALID_RESULT EQUAL 0 OR NOT INVALID_STDERR MATCHES "log_level must be")
    message(FATAL_ERROR "invalid config was not rejected with context: ${INVALID_STDERR}")
endif()

execute_process(
    COMMAND "${SERVER}" --version
    RESULT_VARIABLE VERSION_RESULT
    OUTPUT_VARIABLE VERSION_STDOUT
    ERROR_VARIABLE VERSION_STDERR
)
if(NOT VERSION_RESULT EQUAL 0)
    message(FATAL_ERROR "version command failed: ${VERSION_STDERR}")
endif()
foreach(REQUIRED_TEXT "MemKV " "git_commit=" "compiler=" "build_type=")
    string(FIND "${VERSION_STDOUT}" "${REQUIRED_TEXT}" POSITION)
    if(POSITION EQUAL -1)
        message(FATAL_ERROR "version output is missing ${REQUIRED_TEXT}: ${VERSION_STDOUT}")
    endif()
endforeach()

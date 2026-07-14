# CMake generated Testfile for 
# Source directory: C:/Users/ADMIN/Documents/Multithread In Memory Key Value Store
# Build directory: C:/Users/ADMIN/Documents/Multithread In Memory Key Value Store/cmake-check
# 
# This file includes the relevant testing commands required for 
# testing this directory and lists subdirectories to be tested as well.
add_test([=[unit.foundation]=] "C:/Users/ADMIN/Documents/Multithread In Memory Key Value Store/cmake-check/memkv_tests")
set_tests_properties([=[unit.foundation]=] PROPERTIES  _BACKTRACE_TRIPLES "C:/Users/ADMIN/Documents/Multithread In Memory Key Value Store/CMakeLists.txt;195;add_test;C:/Users/ADMIN/Documents/Multithread In Memory Key Value Store/CMakeLists.txt;0;")
add_test([=[unit.protocol]=] "C:/Users/ADMIN/Documents/Multithread In Memory Key Value Store/cmake-check/memkv_protocol_tests")
set_tests_properties([=[unit.protocol]=] PROPERTIES  _BACKTRACE_TRIPLES "C:/Users/ADMIN/Documents/Multithread In Memory Key Value Store/CMakeLists.txt;196;add_test;C:/Users/ADMIN/Documents/Multithread In Memory Key Value Store/CMakeLists.txt;0;")
add_test([=[unit.network]=] "C:/Users/ADMIN/Documents/Multithread In Memory Key Value Store/cmake-check/memkv_network_unit_tests")
set_tests_properties([=[unit.network]=] PROPERTIES  _BACKTRACE_TRIPLES "C:/Users/ADMIN/Documents/Multithread In Memory Key Value Store/CMakeLists.txt;197;add_test;C:/Users/ADMIN/Documents/Multithread In Memory Key Value Store/CMakeLists.txt;0;")
add_test([=[integration.network]=] "C:/Users/ADMIN/Documents/Multithread In Memory Key Value Store/cmake-check/memkv_network_integration_tests")
set_tests_properties([=[integration.network]=] PROPERTIES  _BACKTRACE_TRIPLES "C:/Users/ADMIN/Documents/Multithread In Memory Key Value Store/CMakeLists.txt;198;add_test;C:/Users/ADMIN/Documents/Multithread In Memory Key Value Store/CMakeLists.txt;0;")
add_test([=[unit.storage]=] "C:/Users/ADMIN/Documents/Multithread In Memory Key Value Store/cmake-check/memkv_storage_tests")
set_tests_properties([=[unit.storage]=] PROPERTIES  LABELS "storage;concurrency" _BACKTRACE_TRIPLES "C:/Users/ADMIN/Documents/Multithread In Memory Key Value Store/CMakeLists.txt;199;add_test;C:/Users/ADMIN/Documents/Multithread In Memory Key Value Store/CMakeLists.txt;0;")
add_test([=[unit.concurrency_expiration]=] "C:/Users/ADMIN/Documents/Multithread In Memory Key Value Store/cmake-check/memkv_concurrency_expiration_tests")
set_tests_properties([=[unit.concurrency_expiration]=] PROPERTIES  LABELS "storage;concurrency;expiration" _BACKTRACE_TRIPLES "C:/Users/ADMIN/Documents/Multithread In Memory Key Value Store/CMakeLists.txt;200;add_test;C:/Users/ADMIN/Documents/Multithread In Memory Key Value Store/CMakeLists.txt;0;")
add_test([=[unit.persistence]=] "C:/Users/ADMIN/Documents/Multithread In Memory Key Value Store/cmake-check/memkv_persistence_tests")
set_tests_properties([=[unit.persistence]=] PROPERTIES  LABELS "persistence;wal;recovery" _BACKTRACE_TRIPLES "C:/Users/ADMIN/Documents/Multithread In Memory Key Value Store/CMakeLists.txt;203;add_test;C:/Users/ADMIN/Documents/Multithread In Memory Key Value Store/CMakeLists.txt;0;")
add_test([=[stress.storage]=] "C:/Users/ADMIN/Documents/Multithread In Memory Key Value Store/cmake-check/memkv_storage_stress_tests")
set_tests_properties([=[stress.storage]=] PROPERTIES  LABELS "stress" _BACKTRACE_TRIPLES "C:/Users/ADMIN/Documents/Multithread In Memory Key Value Store/CMakeLists.txt;205;add_test;C:/Users/ADMIN/Documents/Multithread In Memory Key Value Store/CMakeLists.txt;0;")
add_test([=[integration.server_cli]=] "C:/Users/ADMIN/Downloads/winlibs-x86_64-posix-seh-gcc-15.1.0-mingw-w64msvcrt-13.0.0-r4/mingw64/bin/cmake.exe" "-DSERVER=C:/Users/ADMIN/Documents/Multithread In Memory Key Value Store/cmake-check/memkv_server" "-DINVALID_CONFIG=C:/Users/ADMIN/Documents/Multithread In Memory Key Value Store/tests/data/invalid.conf" "-P" "C:/Users/ADMIN/Documents/Multithread In Memory Key Value Store/tests/integration/server_cli_test.cmake")
set_tests_properties([=[integration.server_cli]=] PROPERTIES  _BACKTRACE_TRIPLES "C:/Users/ADMIN/Documents/Multithread In Memory Key Value Store/CMakeLists.txt;208;add_test;C:/Users/ADMIN/Documents/Multithread In Memory Key Value Store/CMakeLists.txt;0;")
add_test([=[integration.benchmark_cli]=] "C:/Users/ADMIN/Downloads/winlibs-x86_64-posix-seh-gcc-15.1.0-mingw-w64msvcrt-13.0.0-r4/mingw64/bin/cmake.exe" "-DBENCHMARK=C:/Users/ADMIN/Documents/Multithread In Memory Key Value Store/cmake-check/memkv_benchmark" "-P" "C:/Users/ADMIN/Documents/Multithread In Memory Key Value Store/tests/integration/benchmark_cli_test.cmake")
set_tests_properties([=[integration.benchmark_cli]=] PROPERTIES  _BACKTRACE_TRIPLES "C:/Users/ADMIN/Documents/Multithread In Memory Key Value Store/CMakeLists.txt;215;add_test;C:/Users/ADMIN/Documents/Multithread In Memory Key Value Store/CMakeLists.txt;0;")

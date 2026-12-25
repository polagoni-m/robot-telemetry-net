find_package(GTest REQUIRED)
include(GoogleTest)

add_executable(rtn_unit_tests
  unit/test_crc32.cpp
  unit/test_byte_order.cpp
  unit/test_frame.cpp
  unit/test_frame_fuzz.cpp
  unit/test_seq.cpp
  unit/test_backoff.cpp
  unit/test_telemetry.cpp
  unit/test_stats.cpp
  unit/test_shm.cpp
  unit/test_logfile.cpp
)
target_link_libraries(rtn_unit_tests PRIVATE rtn GTest::gtest_main)
# PRE_TEST: list tests when ctest runs, not at build time, so sanitizer
# binaries that need a special environment (TSan + ASLR) still build.
gtest_discover_tests(rtn_unit_tests DISCOVERY_MODE PRE_TEST DISCOVERY_TIMEOUT 30
                     PROPERTIES LABELS unit)

add_executable(rtn_integration_tests
  integration/test_tcp_server.cpp
  integration/test_reconnect.cpp
  integration/test_malformed.cpp
  integration/test_backpressure.cpp
  integration/test_udp.cpp
  integration/test_shm_stress.cpp
  integration/test_shm_process.cpp
  integration/test_recorder_crash.cpp
)
target_link_libraries(rtn_integration_tests PRIVATE rtn GTest::gtest_main)
if(RTN_BUILD_TOOLS)
  # These tests start the telemetry_server binary as a child process.
  target_sources(rtn_integration_tests PRIVATE integration/test_server_process.cpp)
  target_compile_definitions(rtn_integration_tests PRIVATE
    RTN_TELEMETRY_SERVER="$<TARGET_FILE:telemetry_server>")
  add_dependencies(rtn_integration_tests telemetry_server)
endif()
gtest_discover_tests(rtn_integration_tests DISCOVERY_MODE PRE_TEST DISCOVERY_TIMEOUT 30
                     PROPERTIES LABELS integration TIMEOUT 120)

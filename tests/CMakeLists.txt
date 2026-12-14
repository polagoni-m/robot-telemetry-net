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
gtest_discover_tests(rtn_integration_tests DISCOVERY_MODE PRE_TEST DISCOVERY_TIMEOUT 30
                     PROPERTIES LABELS integration TIMEOUT 120)

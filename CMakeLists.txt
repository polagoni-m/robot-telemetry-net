cmake_minimum_required(VERSION 3.16)
project(robot_telemetry_net VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "Build type" FORCE)
endif()

option(RTN_BUILD_TESTS "Build unit and integration tests" ON)
option(RTN_BUILD_TOOLS "Build server/client/loadgen tools" ON)
set(RTN_SANITIZE "" CACHE STRING "Sanitizers to enable: '', 'address,undefined' or 'thread'")

if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
  message(FATAL_ERROR "robot-telemetry-net uses epoll/timerfd/eventfd and only builds on Linux")
endif()

find_package(Threads REQUIRED)

add_compile_options(-Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wsign-conversion
                    -Wold-style-cast -Wnon-virtual-dtor)

if(RTN_SANITIZE)
  message(STATUS "Sanitizers: ${RTN_SANITIZE}")
  add_compile_options(-fsanitize=${RTN_SANITIZE} -fno-omit-frame-pointer -fno-sanitize-recover=all)
  add_link_options(-fsanitize=${RTN_SANITIZE})
endif()

add_library(rtn
  src/crc32.cpp
  src/frame.cpp
  src/telemetry.cpp
  src/seq_tracker.cpp
  src/backoff.cpp
  src/socket.cpp
  src/event_loop.cpp
  src/connection.cpp
  src/tcp_server.cpp
  src/tcp_client.cpp
  src/udp.cpp
  src/stats.cpp
  src/shm.cpp
  src/logfile.cpp
  src/recorder.cpp
)
add_library(rtn::rtn ALIAS rtn)
target_include_directories(rtn PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(rtn PUBLIC Threads::Threads rt)  # rt: shm_open on older glibc

if(RTN_BUILD_TOOLS)
  add_subdirectory(tools)
endif()

if(RTN_BUILD_TESTS)
  enable_testing()
  add_subdirectory(tests)
endif()

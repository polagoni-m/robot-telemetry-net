add_executable(telemetry_server telemetry_server.cpp)
target_link_libraries(telemetry_server PRIVATE rtn)

add_executable(telemetry_client telemetry_client.cpp)
target_link_libraries(telemetry_client PRIVATE rtn)

add_executable(rtn_loadgen loadgen.cpp)
target_link_libraries(rtn_loadgen PRIVATE rtn)

add_executable(rtn_shm rtn_shm.cpp)
target_link_libraries(rtn_shm PRIVATE rtn)

add_executable(rtn_ipc_bench ipc_bench.cpp)
target_link_libraries(rtn_ipc_bench PRIVATE rtn)

add_executable(rtn_recorder rtn_recorder.cpp)
target_link_libraries(rtn_recorder PRIVATE rtn)

add_executable(rtn_logtool rtn_logtool.cpp)
target_link_libraries(rtn_logtool PRIVATE rtn)

add_executable(rtn_recorder_crashtest recorder_crashtest.cpp)
target_link_libraries(rtn_recorder_crashtest PRIVATE rtn)
add_dependencies(rtn_recorder_crashtest rtn_recorder)  # execs it from the same directory

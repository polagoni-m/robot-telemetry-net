add_executable(telemetry_server telemetry_server.cpp)
target_link_libraries(telemetry_server PRIVATE rtn)

add_executable(telemetry_client telemetry_client.cpp)
target_link_libraries(telemetry_client PRIVATE rtn)

add_executable(rtn_loadgen loadgen.cpp)
target_link_libraries(rtn_loadgen PRIVATE rtn)

add_executable(rtn_shm rtn_shm.cpp)
target_link_libraries(rtn_shm PRIVATE rtn)

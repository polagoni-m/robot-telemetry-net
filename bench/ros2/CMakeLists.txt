# ROS 2 comparison benchmark, built separately from the main project
# (it needs a sourced ROS 2 environment):
#   source /opt/ros/jazzy/setup.bash
#   cmake -S bench/ros2 -B build-ros2 -G Ninja -DCMAKE_BUILD_TYPE=Release && cmake --build build-ros2
cmake_minimum_required(VERSION 3.16)
project(rtn_ros2_bench LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

find_package(rclcpp REQUIRED)
find_package(std_msgs REQUIRED)

set(RTN_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/../..)
add_executable(ros2_ipc_bench ros2_ipc_bench.cpp ${RTN_ROOT}/src/stats.cpp)
target_include_directories(ros2_ipc_bench PRIVATE ${RTN_ROOT}/include)
target_link_libraries(ros2_ipc_bench rclcpp::rclcpp ${std_msgs_TARGETS})

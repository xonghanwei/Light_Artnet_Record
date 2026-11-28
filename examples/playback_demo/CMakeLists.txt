# examples/playback_demo/CMakeLists.txt — 录制/回放引擎 + 完整应用骨架示例
#
# 仅随主工程构建 (需要 artnet_component):
#   cmake -S . -B build -DBUILD_EXAMPLES=ON
#   cmake --build build --target PlaybackDemo
#   build/bin/PlaybackDemo.exe [seconds]
cmake_minimum_required(VERSION 3.16)

if(NOT TARGET artnet_component)
    message(STATUS "PlaybackDemo: 需要主工程构建 (-DBUILD_EXAMPLES=ON), 已跳过")
    return()
endif()

add_executable(PlaybackDemo main.cpp)
target_link_libraries(PlaybackDemo PRIVATE artnet_component)
set_target_properties(PlaybackDemo PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin
)

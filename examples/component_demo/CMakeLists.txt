# examples/component_demo/CMakeLists.txt — C++ 组件调用示例
#
# 两种用法:
#   A. 随主工程构建 (推荐): 根 CMake 中 BUILD_EXAMPLES=ON, 自动加入, 链接 artnet_component
#        cmake -S . -B build -DBUILD_EXAMPLES=ON
#        cmake --build build --target ComponentDemo
#   B. 独立构建: 自行编译最小源码集 (不依赖主工程)
#        cmake -S examples/component_demo -B build/component_demo -G "MinGW Makefiles"
#        cmake --build build/component_demo
cmake_minimum_required(VERSION 3.16)

set(ARTNET_ROOT "${CMAKE_CURRENT_LIST_DIR}/../.." CACHE PATH "Light_Artnet_Record 根目录")

# 独立构建时自行初始化工程; 由主工程 add_subdirectory 引入时复用主工程设置
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    project(ComponentDemo LANGUAGES CXX)
    set(CMAKE_CXX_STANDARD 11)
    set(CMAKE_CXX_STANDARD_REQUIRED ON)
    set(CMAKE_AUTOMOC ON)
    find_package(Qt5 REQUIRED COMPONENTS Core Network)
endif()

add_executable(ComponentDemo main.cpp)

if(TARGET artnet_component)
    # A. 主工程内: 复用组件静态库 (含 FFmpeg / MIDI 等全部依赖)
    target_link_libraries(ComponentDemo PRIVATE artnet_component)
    message(STATUS "ComponentDemo: 链接 artnet_component (主工程构建)")
else()
    # B. 独立构建: 只编译本示例用到的源码
    target_sources(ComponentDemo PRIVATE
        ${ARTNET_ROOT}/src/sync/ISyncClock.cpp
        ${ARTNET_ROOT}/src/sync/clocks/ExternalTimecodeClock.cpp
        ${ARTNET_ROOT}/src/sync/clocks/UdpTimeCodeClock.cpp
        ${ARTNET_ROOT}/src/core/Logger.cpp
    )
    target_include_directories(ComponentDemo PRIVATE
        ${ARTNET_ROOT}/src
        ${ARTNET_ROOT}/src/core
        ${ARTNET_ROOT}/src/sync
        ${ARTNET_ROOT}/src/sync/clocks
    )
    target_link_libraries(ComponentDemo PRIVATE Qt5::Core Qt5::Network)
    if(WIN32)
        target_link_libraries(ComponentDemo PRIVATE ws2_32)
    endif()
    message(STATUS "ComponentDemo: 独立构建 (组件源码: ${ARTNET_ROOT}/src)")
endif()

set_target_properties(ComponentDemo PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin
)

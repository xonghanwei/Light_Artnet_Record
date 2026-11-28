# sdk/CMakeLists.txt — 第三方 SDK DLL (无 Qt Widgets 依赖, 不依赖 FFmpeg)
find_package(Qt5 5.15 REQUIRED COMPONENTS Core Network SerialPort Xml)

# SDK 不带音视频解码: 移除根目录继承的 FFmpeg 编译定义
# (ffmpeg 仅供宿主测试 UI 的音视频时间码源使用, 组件本身只需 UDP/MIDI 时间码同步)
get_directory_property(_ans_inherited_defs COMPILE_DEFINITIONS)
list(REMOVE_ITEM _ans_inherited_defs ARTNET_WITH_FFMPEG)
list(REMOVE_ITEM _ans_inherited_defs FFMPEG_AVCODEC_VERSION_CHECK)
set_directory_properties(PROPERTIES COMPILE_DEFINITIONS "${_ans_inherited_defs}")

# 复用生产源码 (协议 / 输出 / 录制 / 文件格式 / 同步)
file(GLOB_RECURSE SDK_CORE_SOURCES
    "${CMAKE_SOURCE_DIR}/src/core/*.h"     "${CMAKE_SOURCE_DIR}/src/core/*.cpp"
    "${CMAKE_SOURCE_DIR}/src/network/*.h"  "${CMAKE_SOURCE_DIR}/src/network/*.cpp"
    "${CMAKE_SOURCE_DIR}/src/sync/*.h"     "${CMAKE_SOURCE_DIR}/src/sync/*.cpp"
    "${CMAKE_SOURCE_DIR}/src/protocol/*.h" "${CMAKE_SOURCE_DIR}/src/protocol/*.cpp"
    "${CMAKE_SOURCE_DIR}/src/output/*.h"   "${CMAKE_SOURCE_DIR}/src/output/*.cpp"
    "${CMAKE_SOURCE_DIR}/src/storage/*.h"  "${CMAKE_SOURCE_DIR}/src/storage/*.cpp"
    "${CMAKE_SOURCE_DIR}/src/fileformat/*.h" "${CMAKE_SOURCE_DIR}/src/fileformat/*.cpp"
    "${CMAKE_SOURCE_DIR}/src/recorder/*.h" "${CMAKE_SOURCE_DIR}/src/recorder/*.cpp"
)
# 组件时间码源仅保留 MIDI 与 UDP:
#   - VideoFileClock/AudioFileClock 依赖 FFmpeg, 剔除
#   - TimecodeFileClock 为文件驱动, 组件不需要, 剔除 (宿主测试 UI 目标仍保留)
list(FILTER SDK_CORE_SOURCES EXCLUDE REGEX "/(VideoFileClock|AudioFileClock|TimecodeFileClock)\\.(h|cpp)$")

add_library(artnet_sdk SHARED
    ${SDK_CORE_SOURCES}
    ${CMAKE_CURRENT_SOURCE_DIR}/src/ArtNetSdk.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/include/ArtNetSdk.h
)
target_compile_definitions(artnet_sdk PRIVATE
    ARTNET_SDK_BUILD
    ARTNET_COMPONENT_ONLY   # 时间码仅 MIDI + UDP (同步时钟工厂裁剪文件源)
)
target_include_directories(artnet_sdk PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/src/core
    ${CMAKE_SOURCE_DIR}/src/network
    ${CMAKE_SOURCE_DIR}/src/recorder
    ${CMAKE_SOURCE_DIR}/src/storage
    ${CMAKE_SOURCE_DIR}/src/output
    ${CMAKE_SOURCE_DIR}/src/protocol
    ${CMAKE_SOURCE_DIR}/src/sync
    ${CMAKE_SOURCE_DIR}/src/sync/clocks
    ${CMAKE_SOURCE_DIR}/src/fileformat
)
target_link_libraries(artnet_sdk PRIVATE
    Qt5::Core Qt5::Network Qt5::SerialPort Qt5::Xml
)
if(WIN32)
    target_link_libraries(artnet_sdk PRIVATE ws2_32 winmm)
endif()

set_target_properties(artnet_sdk PROPERTIES
    PREFIX ""                                   # Windows: artnet_sdk.dll, Linux: artnet_sdk.so
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}"
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}"
    ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}"
)

if(UNIX AND NOT APPLE)
    # Linux：SDK 不依赖 FFmpeg, 仅需 $ORIGIN 便于与 Qt 运行库同目录部署
    set_target_properties(artnet_sdk PROPERTIES
        BUILD_RPATH "\$ORIGIN"
        INSTALL_RPATH "\$ORIGIN"
    )
endif()

# 第三方调用方式演示 + 自动化测试 (纯 Win32 动态加载, 不链接 SDK)
# 仅 Windows 构建: 源文件使用 LoadLibrary/windows.h
if(WIN32)
    add_executable(artnet_sdk_test test/main.cpp)
    set_target_properties(artnet_sdk_test PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}"
    )
    add_dependencies(artnet_sdk_test artnet_sdk)
endif()

# 内建时间码监听验证 (需要 Qt 事件循环, 直连 SDK 导入库)
add_executable(artnet_sdk_tc_test test/tc_listener_test.cpp)
target_include_directories(artnet_sdk_tc_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(artnet_sdk_tc_test PRIVATE artnet_sdk Qt5::Core Qt5::Network)
set_target_properties(artnet_sdk_tc_test PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}"
)

message(STATUS "  artnet_sdk — 第三方 C API DLL (artnet_sdk.dll)")
message(STATUS "  artnet_sdk_test — 动态加载测试程序")
message(STATUS "  artnet_sdk_tc_test — 外部时间码监听/同步重演测试")

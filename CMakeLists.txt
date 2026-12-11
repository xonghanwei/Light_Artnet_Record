cmake_minimum_required(VERSION 3.16)
project(Light_Artnet_Record VERSION 1.2.0 LANGUAGES CXX)

# ============================================================
# C++ 标准 + Qt 自动工具
# ============================================================
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTOUIC OFF)
set(CMAKE_AUTORCC OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

# 输出目录 (统一)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)

# ============================================================
# 平台检测 + 编译选项
# ============================================================
message(STATUS "")
message(STATUS "=== Platform Detection ===")

if(WIN32)
    message(STATUS "  Target: Windows")
    set(PLATFORM_WINDOWS TRUE)
    if(MSVC)
        add_compile_options(/W3 /MP)
    else()
        # MinGW / Clang-cl on Windows
        add_compile_options(-Wall -Wextra -Wpedantic)
    endif()
    add_definitions(-DUNICODE -D_UNICODE)
elseif(APPLE)
    message(STATUS "  Target: macOS")
    set(PLATFORM_MACOS TRUE)
    set(CMAKE_OSX_ARCHITECTURES "x86_64;arm64" CACHE STRING "Build architectures")
    add_compile_options(-Wall -Wextra -Wpedantic)
elseif(UNIX)
    if(CMAKE_SYSTEM_NAME STREQUAL "Android" OR ANDROID)
        message(STATUS "  Target: Android")
        set(PLATFORM_ANDROID TRUE)
    else()
        message(STATUS "  Target: Linux")
        set(PLATFORM_LINUX TRUE)
    endif()
    add_compile_options(-Wall -Wextra -Wpedantic)
    find_package(Threads REQUIRED)
    link_libraries(Threads::Threads)   # std::thread (ALSA 轮询线程等)

    # MIDI 输入: Windows 用 WinMM, Linux 用 ALSA sequencer
    if(PLATFORM_LINUX)
        find_path(ALSA_INCLUDE_DIR alsa/asoundlib.h)
        find_library(ALSA_LIBRARY NAMES asound)
        if(ALSA_INCLUDE_DIR AND ALSA_LIBRARY)
            add_definitions(-DARTNET_WITH_ALSA)
            link_libraries(${ALSA_LIBRARY})
            message(STATUS "  MIDI: ALSA (${ALSA_LIBRARY})")
        else()
            message(STATUS "  MIDI: ALSA 未找到 (Linux MIDI 输入不可用; 安装 libasound2-dev)")
        endif()
    endif()
endif()

# 通用 Release 优化
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

message(STATUS "  Build Type: ${CMAKE_BUILD_TYPE}")
message(STATUS "  Compiler:   ${CMAKE_CXX_COMPILER_ID} ${CMAKE_CXX_COMPILER_VERSION}")
message(STATUS "")

# ============================================================
# Qt5 查找 (Core + Network + SerialPort 全平台通用)
# ============================================================
find_package(Qt5 5.15 REQUIRED COMPONENTS Core Network SerialPort Xml)

# Linux/macOS 下也需要 Test (测试用)
if(BUILD_TESTING)
    find_package(Qt5 5.15 REQUIRED COMPONENTS Test Xml)
endif()

# ============================================================
# FFmpeg 第三方库 (严格使用 third_party/ 内置包, 不回落系统安装)
#   目录约定: third_party/ffmpeg 或 third_party/ffmpeg-<版本/平台>
#   自动挑选包含"当前平台库文件"的目录:
#     Windows: lib/*.lib 或 lib/*.dll.a
#     Linux:   lib/*.so 或 lib/*.a
#     Android: lib/<ABI>/*.so 或 lib/*.so
# ============================================================
set(FFMPEG_ROOT "")
set(FFMPEG_LIBRARIES "")

# Linux aarch64/arm64 (RK3576 等嵌入式板): 优先使用系统安装的 FFmpeg (pkg-config)
if(PLATFORM_LINUX AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64)$")
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(FFMPEG_PC REQUIRED IMPORTED_TARGET
        libavformat libavcodec libavutil libswresample libswscale)
    set(FFMPEG_INCLUDE_DIRS ${FFMPEG_PC_INCLUDE_DIRS})
    set(FFMPEG_LIBRARIES PkgConfig::FFMPEG_PC)
    add_definitions(-DFFMPEG_AVCODEC_VERSION_CHECK)
    add_definitions(-DARTNET_WITH_FFMPEG)
    message(STATUS "FFmpeg: using system pkg-config (${CMAKE_SYSTEM_PROCESSOR})")
endif()

if(NOT FFMPEG_LIBRARIES)
file(GLOB _FFMPEG_DIRS LIST_DIRECTORIES TRUE
    "${CMAKE_SOURCE_DIR}/third_party/ffmpeg"
    "${CMAKE_SOURCE_DIR}/third_party/ffmpeg-*")
list(SORT _FFMPEG_DIRS)
foreach(_dir ${_FFMPEG_DIRS})
    if(NOT IS_DIRECTORY "${_dir}/lib" OR NOT IS_DIRECTORY "${_dir}/include")
        continue()
    endif()
    set(_libs "")
    if(WIN32)
        if(MINGW)
            # MinGW 优先 .dll.a 导入库 (同目录可能同时存在 MSVC 的 .lib)
            file(GLOB _libs "${_dir}/lib/*.dll.a")
            if(NOT _libs)
                file(GLOB _libs "${_dir}/lib/*.lib")
            endif()
        else()
            file(GLOB _libs "${_dir}/lib/*.lib")
        endif()
    elseif(PLATFORM_ANDROID)
        file(GLOB _libs "${_dir}/lib/${ANDROID_ABI}/*.so")
        if(NOT _libs)
            file(GLOB _libs "${_dir}/lib/*.so")
        endif()
    else()
        file(GLOB _libs
            "${_dir}/lib/*.so"
            "${_dir}/lib/*.a"
            "${_dir}/lib/*.dylib"
        )
        # *.a 会误匹配 Windows 的 MinGW 导入库 *.dll.a, 需排除
        list(FILTER _libs EXCLUDE REGEX "\\.dll\\.a$")
    endif()
    if(_libs)
        set(FFMPEG_ROOT "${_dir}")
        set(FFMPEG_LIBRARIES ${_libs})
        break()
    endif()
endforeach()

if(FFMPEG_ROOT)
    set(FFMPEG_INCLUDE_DIRS "${FFMPEG_ROOT}/include")
    add_definitions(-DFFMPEG_AVCODEC_VERSION_CHECK)
    add_definitions(-DARTNET_WITH_FFMPEG)   # 启用 FFmpeg 时钟/解码实现
    message(STATUS "FFmpeg: using third_party ${FFMPEG_ROOT}")
else()
    message(FATAL_ERROR
        "FFmpeg 第三方库缺失: third_party/ffmpeg* 中没有包含当前平台 "
        "(${CMAKE_SYSTEM_NAME} ${ANDROID_ABI}) 库文件的预编译包。\n"
        "  请将预编译包放到 third_party/ffmpeg-<平台>/, 目录需含 include/ 与 lib/。\n"
        "  参考: Windows 已内置 ffmpeg-9.0.2 (gyan); Linux 可用 BtbN FFmpeg-Builds "
        "shared 包; Android 可用含 lib/arm64-v8a/*.so + include/ 的预编译包。")
endif()
endif()

# Linux: 让构建产物通过 RPATH 直接找到 third_party 内的共享库
if(PLATFORM_LINUX AND FFMPEG_ROOT)
    set(CMAKE_BUILD_RPATH "${FFMPEG_ROOT}/lib")
    set(CMAKE_INSTALL_RPATH "${FFMPEG_ROOT}/lib")
endif()

message(STATUS "FFmpeg Include: ${FFMPEG_INCLUDE_DIRS}")
message(STATUS "FFmpeg Libs:     ${FFMPEG_LIBRARIES}")

# ============================================================
# 添加子目录
# ============================================================
add_subdirectory(src)

# ============================================================
# C++ 组件调用示例 (链接 artnet_component 静态库)
# ============================================================
option(BUILD_EXAMPLES "Build C++ component examples" ON)
if(BUILD_EXAMPLES AND NOT PLATFORM_ANDROID)
    add_subdirectory(examples/component_demo)
    add_subdirectory(examples/playback_demo)
endif()

# ============================================================
# 第三方 SDK (无界面 C API DLL: artnet_sdk.dll)
#   需在 tests 之前定义: TestTransport 直接链接 artnet_sdk
# ============================================================
option(BUILD_SDK "Build third-party SDK DLL" ON)
if(BUILD_SDK)
    add_subdirectory(sdk)
    add_subdirectory(dmx_sdk)
endif()

# ============================================================
# 命令行工具 (Art-Net → COM/CDC 测试等)
# ============================================================
option(BUILD_TOOLS "Build command line tools" ON)
if(BUILD_TOOLS AND NOT PLATFORM_ANDROID)
    add_subdirectory(tools)
endif()

# Android 交叉编译无法本地运行 ctest, 默认不构建测试
if(PLATFORM_ANDROID)
    option(BUILD_TESTING "Build unit and integration tests" OFF)
else()
    option(BUILD_TESTING "Build unit and integration tests" ON)
endif()
if(BUILD_TESTING)
    enable_testing()
    add_subdirectory(tests)
endif()

# ============================================================
# 安装规则 (跨平台)
# ============================================================
install(TARGETS artnet_recorder
    RUNTIME DESTINATION bin
    LIBRARY DESTINATION lib
    ARCHIVE DESTINATION lib
)

# FFmpeg DLL 一并安装 (Windows)
if(WIN32 AND FFMPEG_LIBRARIES)
    install(DIRECTORY "${FFMPEG_ROOT}/bin/"
        DESTINATION bin
        FILES_MATCHING PATTERN "*.dll"
    )
endif()

# ============================================================
# CPack 打包 (可选, 构建时 -DCPACK_GENERATOR=ZIP)
# ============================================================
option(ENABLE_CPACK "Enable CPack packaging" OFF)
if(ENABLE_CPACK)
    include(CPack)
    set(CPACK_PACKAGE_NAME "Light_Artnet_Record")
    set(CPACK_PACKAGE_VERSION "${PROJECT_VERSION}")
    set(CPACK_PACKAGE_DESCRIPTION_SUMMARY "ArtNet/DMX512/NPU protocol recorder")
    set(CPACK_PACKAGE_CONTACT "developer@example.com")
    set(CPACK_RESOURCE_FILE_LICENSE "${CMAKE_SOURCE_DIR}/LICENSE")

    if(WIN32)
        set(CPACK_GENERATOR "ZIP;NSIS")
    elseif(APPLE)
        set(CPACK_GENERATOR "TGZ;dragdrop")
    else()
        set(CPACK_GENERATOR "TGZ;DEB;RPM")
    endif()
endif()

# ============================================================
# 最终状态
# ============================================================
message(STATUS "")
message(STATUS "========================================")
message(STATUS "  Light_Artnet_Record CMake Configuration")
message(STATUS "========================================")
message(STATUS "  C++ Standard:   C++${CMAKE_CXX_STANDARD}")
message(STATUS "  Build Type:     ${CMAKE_BUILD_TYPE}")
message(STATUS "  Build Tests:    ${BUILD_TESTING}")
message(STATUS "  FFmpeg Found:   ${FFMPEG_INCLUDE_DIRS}")
message(STATUS "========================================")
message(STATUS "")

#!/usr/bin/env bash
# build-linux.sh — Linux 本地构建脚本 (原生 Linux 或 WSL 均可)
#
# 依赖 (Ubuntu/Debian):
#   sudo apt-get install -y qtbase5-dev libqt5serialport5-dev \
#       qtmultimedia5-dev libqt5multimedia5-plugins cmake ninja-build
#   FFmpeg 严格使用仓库内置第三方包: third_party/ffmpeg-linux-*
#   (缺失时 configure 报错; 可用 scripts/fetch-ffmpeg-thirdparty.sh 拉取)
#
# 用法:
#   ./scripts/build-linux.sh                 # Release 构建 + ctest
#   ./scripts/build-linux.sh -t Debug        # Debug 构建
#   ./scripts/build-linux.sh --no-tests      # 跳过测试
#   ./scripts/build-linux.sh --source /path  # 指定源码目录 (WSL 挂载路径等)
set -euo pipefail

BUILD_TYPE="Release"
RUN_TESTS=1
SOURCE_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"

while [[ $# -gt 0 ]]; do
    case "$1" in
        -t|--build-type) BUILD_TYPE="$2"; shift 2 ;;
        --no-tests)      RUN_TESTS=0; shift ;;
        --source)        SOURCE_DIR="$2"; shift 2 ;;
        -h|--help)       grep '^# ' "$0" | sed 's/^# //'; exit 0 ;;
        *) echo "未知参数: $1" >&2; exit 1 ;;
    esac
done

BUILD_DIR="${SOURCE_DIR}/build-linux"
JOBS="$(nproc)"

echo "== 环境 =="
echo "  源码:   $SOURCE_DIR"
echo "  构建:   $BUILD_DIR"
echo "  类型:   $BUILD_TYPE"
command -v cmake  >/dev/null || { echo "缺少 cmake"  >&2; exit 1; }
command -v g++    >/dev/null || { echo "缺少 g++"    >&2; exit 1; }
pkg-config --exists Qt5Core || { echo "缺少 Qt5 开发包 (qtbase5-dev)" >&2; exit 1; }

GENERATOR="Unix Makefiles"
command -v ninja >/dev/null && GENERATOR="Ninja"

echo "== Configure =="
cmake -S "$SOURCE_DIR" -B "$BUILD_DIR" \
    -G "$GENERATOR" \
    -DCMAKE_BUILD_TYPE="$BUILD_TYPE" \
    -DBUILD_TESTING="$([ "$RUN_TESTS" = 1 ] && echo ON || echo OFF)"

echo "== Build (-j$JOBS) =="
cmake --build "$BUILD_DIR" --parallel "$JOBS"

if [[ "$RUN_TESTS" = 1 ]]; then
    echo "== CTest =="
    # FFmpeg 共享库自身无 RUNPATH, 传递依赖 (如 libswresample.so.N) 无法通过
    # 可执行文件的 RUNPATH 解析, 需 LD_LIBRARY_PATH 指向 third_party lib
    FFMPEG_LIB_DIR="$(cd "$SOURCE_DIR"/third_party/ffmpeg-linux*/lib 2>/dev/null && pwd || true)"
    if [[ -n "$FFMPEG_LIB_DIR" ]]; then
        export LD_LIBRARY_PATH="$FFMPEG_LIB_DIR${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
    fi
    # TestSyncClockIntegration 在部分环境进程退出异常, 与 Windows CI 保持一致排除
    (cd "$BUILD_DIR" && ctest --output-on-failure --timeout 300 -E TestSyncClockIntegration)
fi

echo "== 产物 =="
# 附带 third_party FFmpeg 运行库, 使 bin/ 目录可独立运行 (-d 保留符号链接, 避免实体复制)
cp -dn "$SOURCE_DIR"/third_party/ffmpeg-linux*/lib/*.so* "$BUILD_DIR/bin/" 2>/dev/null || true
ls -lh "$BUILD_DIR"/bin/ | sed 's/^/  /'
echo "完成."

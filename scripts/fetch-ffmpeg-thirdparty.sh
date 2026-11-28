#!/bin/bash
# fetch-ffmpeg-thirdparty.sh — 准备 Linux / Android 的 FFmpeg 第三方包
# (需在 Linux/WSL 下运行)
#
#   下载归档保存到 D:\FFMpeg (WSL: /mnt/d/FFMpeg)
#   最终包安装到项目 third_party/:
#     Linux:   BtbN FFmpeg-Builds linux64 shared -> third_party/ffmpeg-linux-<版本>
#     Android: ffmpeg-kit-min LGPL 的 libav*.so   -> third_party/ffmpeg-android-6.0/lib/<ABI>
#              FFmpeg 6.0 源码公开头文件          -> third_party/ffmpeg-android-6.0/include
set -euo pipefail
TP="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/third_party"
DL=/mnt/d/FFMpeg
# GitHub 直连偶发 HTTP/2 PROTOCOL_ERROR, 强制 HTTP/1.1 并支持断点续传
CURL="curl -fL --retry 5 --retry-all-errors --http1.1 -C -"
mkdir -p "$DL" "$TP"

echo "== 1/3 Linux: BtbN FFmpeg-Builds shared =="
if ls -d "$TP"/ffmpeg-linux-* >/dev/null 2>&1; then
    echo "  third_party 已存在, 跳过"
else
    ARCHIVE="$DL/ffmpeg-master-latest-linux64-gpl-shared.tar.xz"
    # 已存在但不完整时续传/重下
    if [ -f "$ARCHIVE" ] && ! tar tJf "$ARCHIVE" >/dev/null 2>&1; then
        echo "  归档损坏, 断点续传"
    fi
    if [ ! -f "$ARCHIVE" ] || ! tar tJf "$ARCHIVE" >/dev/null 2>&1; then
        $CURL -o "$ARCHIVE" \
            https://github.com/BtbN/FFmpeg-Builds/releases/latest/download/ffmpeg-master-latest-linux64-gpl-shared.tar.xz
    fi
    TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT
    tar xJf "$ARCHIVE" -C "$TMP"
    SRC=$(find "$TMP" -maxdepth 1 -type d -name 'ffmpeg-*' | head -1)
    # master 构建版本串形如 "ffmpeg version git-2026-11-24-xxxx", 无 X.Y 时回退取日期
    VLINE=$("$SRC/bin/ffmpeg" -version | head -1) || VLINE=""
    VER=$(echo "$VLINE" | grep -oE '[0-9]+\.[0-9]+(\.[0-9]+)?' | head -1) || VER=""
    [ -n "$VER" ] || VER=$(echo "$VLINE" | grep -oE '20[0-9]{2}-[0-9]{2}-[0-9]{2}') || VER="latest"
    rm -rf "$TP/ffmpeg-linux-$VER"
    mv "$SRC" "$TP/ffmpeg-linux-$VER"
    echo "  -> third_party/ffmpeg-linux-$VER"
fi

echo "== 2/3 Android: ffmpeg-kit-min 6.0.LTS (libav*.so) =="
if ls -d "$TP"/ffmpeg-android-*/lib/arm64-v8a >/dev/null 2>&1; then
    echo "  third_party 已存在, 跳过"
else
    ARCHIVE="$DL/ffmpeg-kit-min-6.0.LTS.aar"
    [ -f "$ARCHIVE" ] && ! python3 -m zipfile -l "$ARCHIVE" >/dev/null 2>&1 && rm -f "$ARCHIVE"
    [ -f "$ARCHIVE" ] || $CURL -o "$ARCHIVE" \
        https://repo1.maven.org/maven2/com/arthenica/ffmpeg-kit-min/6.0.LTS/ffmpeg-kit-min-6.0.LTS.aar
    TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT
    python3 -m zipfile -e "$ARCHIVE" "$TMP/ffk"
    DST="$TP/ffmpeg-android-6.0/lib"
    for ABI in arm64-v8a armeabi-v7a x86 x86_64; do
        [ -d "$TMP/ffk/jni/$ABI" ] || continue
        mkdir -p "$DST/$ABI"
        cp "$TMP/ffk/jni/$ABI"/libav*.so "$TMP/ffk/jni/$ABI"/libsw*.so "$DST/$ABI/"
    done
    ls -l "$DST/arm64-v8a"
fi

echo "== 3/3 Android: FFmpeg 6.0 公开头文件 =="
INCD="$TP/ffmpeg-android-6.0/include"
if [ -d "$INCD/libavcodec" ]; then
    echo "  third_party 已存在, 跳过"
else
    ARCHIVE="$DL/ffmpeg-6.0.tar.xz"
    if [ ! -f "$ARCHIVE" ] || ! tar tJf "$ARCHIVE" >/dev/null 2>&1; then
        $CURL -o "$ARCHIVE" https://ffmpeg.org/releases/ffmpeg-6.0.tar.xz
    fi
    TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT
    tar xJf "$ARCHIVE" -C "$TMP"
    mkdir -p "$INCD"
    for d in libavcodec libavformat libavutil libavfilter libavdevice libswresample libswscale; do
        mkdir -p "$INCD/$d"
        cp "$TMP/ffmpeg-6.0/$d"/*.h "$INCD/$d/"
    done
    echo "  -> third_party/ffmpeg-android-6.0/include"
fi

echo "== 完成 =="
ls -d "$TP"/ffmpeg-*

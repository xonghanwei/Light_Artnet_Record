# build-android.ps1 — Android 交叉编译脚本 (Qt 5.15.2 android kit + NDK)
#
# 前置条件:
#   - Qt 5.15.2 for Android 已安装 (默认 C:\Qt\5.15.2\android)
#   - Android SDK + NDK (默认 %ANDROID_HOME%\ndk 下自动选择最高版本)
#   - PATH 中有 cmake 与 ninja (或使用 C:\Qt\Tools 下的版本)
#
# 用法:
#   .\scripts\build-android.ps1                        # arm64-v8a Release
#   .\scripts\build-android.ps1 -Abi armeabi-v7a
#   .\scripts\build-android.ps1 -NdkDir D:\ndk\25.2.9519653
#
# 说明: 仅验证交叉编译 (产出 lib/*.so), 不含 APK 打包。
#       FFmpeg 严格使用内置第三方包 third_party/ffmpeg-android-*
#       (缺失时 configure 报错; 可用 scripts/fetch-ffmpeg-thirdparty.sh 拉取);
#       测试目标默认不构建 (BUILD_TESTING=OFF)。
param(
    [string]$Abi = "arm64-v8a",
    [string]$QtDir = "C:\Qt\5.15.2\android",
    [string]$NdkDir = "",
    [string]$BuildType = "Release",
    [string]$ApiLevel = "21"
)
$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot

# ===== 定位 NDK =====
if (-not $NdkDir) {
    $sdk = if ($env:ANDROID_HOME) { $env:ANDROID_HOME }
           elseif ($env:ANDROID_SDK_ROOT) { $env:ANDROID_SDK_ROOT }
           else { Join-Path $env:LOCALAPPDATA "Android\Sdk" }
    $ndkRoot = Join-Path $sdk "ndk"
    if (-not (Test-Path $ndkRoot)) { throw "未找到 Android NDK (搜索: $ndkRoot), 请用 -NdkDir 指定" }
    $NdkDir = (Get-ChildItem $ndkRoot -Directory |
               Sort-Object { [version]($_.Name.Split('_')[0]) } -Descending |
               Select-Object -First 1).FullName
}
$toolchain = Join-Path $NdkDir "build\cmake\android.toolchain.cmake"
if (-not (Test-Path $toolchain)) { throw "NDK 工具链文件不存在: $toolchain" }
if (-not (Test-Path $QtDir)) { throw "Qt for Android 不存在: $QtDir" }

# ===== 定位 cmake / ninja =====
foreach ($t in "cmake", "ninja") {
    if (-not (Get-Command $t -ErrorAction SilentlyContinue)) {
        $qtTool = Get-ChildItem "C:\Qt\Tools" -Directory -ErrorAction SilentlyContinue |
                  Where-Object { Test-Path (Join-Path $_.FullName "bin\$t.exe") } |
                  Select-Object -First 1
        if ($qtTool) { $env:PATH = (Join-Path $qtTool.FullName "bin") + ";$env:PATH" }
        else { throw "未找到 $t, 请加入 PATH" }
    }
}

$buildDir = Join-Path $root "build-android-$Abi"
Write-Host "== Android 交叉编译 ==" -ForegroundColor Cyan
Write-Host "  源码:   $root"
Write-Host "  构建:   $buildDir"
Write-Host "  Qt:     $QtDir"
Write-Host "  NDK:    $NdkDir"
Write-Host "  ABI:    $Abi (min API $ApiLevel, $BuildType)"

# ===== Configure =====
& cmake -S $root -B $buildDir -G Ninja `
    "-DCMAKE_TOOLCHAIN_FILE=$toolchain" `
    "-DANDROID_ABI=$Abi" `
    "-DANDROID_PLATFORM=android-$ApiLevel" `
    "-DANDROID_STL=c++_shared" `
    "-DCMAKE_PREFIX_PATH=$QtDir" `
    "-DCMAKE_FIND_ROOT_PATH=$QtDir" `
    "-DCMAKE_FIND_ROOT_PATH_MODE_PACKAGE=BOTH" `
    "-DCMAKE_FIND_ROOT_PATH_MODE_LIBRARY=BOTH" `
    "-DCMAKE_FIND_ROOT_PATH_MODE_INCLUDE=BOTH" `
    "-DCMAKE_POLICY_VERSION_MINIMUM=3.5" `
    "-DCMAKE_BUILD_TYPE=$BuildType" `
    -DBUILD_TESTING=OFF `
    -DENABLE_CPACK=OFF
if ($LASTEXITCODE -ne 0) { throw "CMake configure 失败" }

# ===== Build =====
& cmake --build $buildDir --parallel
if ($LASTEXITCODE -ne 0) { throw "编译失败" }

Write-Host "`n== 产物 ==" -ForegroundColor Green
Get-ChildItem (Join-Path $buildDir "bin") -Filter "*.so" -ErrorAction SilentlyContinue |
    ForEach-Object { Write-Host "  $($_.Name)  ($([math]::Round($_.Length/1KB)) KB)" }
Write-Host "Android 交叉编译完成."

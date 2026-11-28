# ArtNetSdk.dll API 使用文档

**版本**：1.9.0
**文件**：`artnet_sdk.dll`（Windows x64）/ `artnet_sdk.so`（Linux x86_64），C ABI，94 个导出函数
**依赖**：Qt 5.15.2（Core / Network / SerialPort / Xml）、MinGW 运行库
**头文件**：`sdk/include/ArtNetSdk.h`

---

## 目录

1. [概述](#1-概述)
2. [快速开始](#2-快速开始)
3. [集成方式](#3-集成方式)
4. [生命周期与线程模型](#4-生命周期与线程模型)
5. [数据结构与常量](#5-数据结构与常量)
6. [API 参考](#6-api-参考)
   - 6.1 [版本与生命周期](#61-版本与生命周期)
   - 6.2 [输出目标](#62-输出目标)
   - 6.3 [直接发送 DMX](#63-直接发送-dmx)
   - 6.4 [录制 .artrec](#64-录制-artrec)
   - 6.5 [打开与回放](#65-打开与回放)
   - 6.6 [外部时间码（宿主推送）](#66-外部时间码宿主推送)
   - 6.7 [外部时间码（DLL 监听）](#67-外部时间码dll-监听)
   - 6.8 [自检](#68-自检)
   - 6.9 [多端口同步与降级约束](#69-多端口同步与降级约束)
   - 6.10 [多节目与协议触发（1.2）](#610-多节目与协议触发12)
   - 6.11 [LATRIG 联动协议（1.2）](#611-latrig-联动协议12)
   - 6.12 [UDP 时间码协议](#612-udp-时间码协议json-优先--latcu-兼容12)
   - 6.13 [传输控制与播放器同步](#613-传输控制与播放器同步12)
   - 6.14 [外部输入与动态文件管理规范](#614-外部输入与动态文件管理规范12)
   - 6.15 [灯光文件 ↔ 素材文件关联表（1.3）](#615-灯光文件--素材文件关联表13-新增)
   - 6.16 [C++ 组件调用示例](#616-c-组件调用示例13)
   - 6.17 [Linux 环境调用示例](#617-linux-环境调用示例13)
   - 6.18 [统一错误回调](#618-统一错误回调16-新增)
   - 6.19 [边界与降级约定](#619-边界与降级约定)
7. [时间码换算规则](#7-时间码换算规则)
8. [典型工作流](#8-典型工作流)
9. [性能与实时性](#9-性能与实时性)
10. [.artrec 文件格式](#10-artrec-文件格式)
11. [错误排查](#11-错误排查)
12. [版本与兼容性](#12-版本与兼容性)

---

## 1. 概述

`artnet_sdk.dll`（Windows）/ `artnet_sdk.so`（Linux）把 Light Artnet Record 的协议能力封装为无界面 C 接口，供第三方程序集成：

| 能力 | 说明 |
|---|---|
| 协议输出 | Art-Net 单播（UDP 6454，512 通道/域）、DMX512 串口（250000 bps，8N2） |
| 录制 | 宿主逐帧推送 DMX 数据与时间戳 → 生成 `.artrec` 录制文件 |
| 回放 | 打开 `.artrec`，按外部时间码定位并输出对应帧，实现同步重演 |
| 多节目 | 一次加载多个 `.artrec`，由联动协议（LATRIG UDP / MIDI Program Change）触发切换播放哪一个 |
| 时间码 | 宿主推送（微秒 / SMPTE / 帧号）或 DLL 内建监听（Art-Net TimeCode、MIDI MTC） |
| 自检 | 内置录制→回放→UDP 校验闭环，用于部署验证 |

设计要点：

- **纯 C ABI**：函数名 `ans_*`，不要求调用方使用 C++ 或 Qt 头文件。
- **单实例句柄**：所有状态保存在 `ArtNetSdk*` 中，可创建多个实例（各自独立输出/回放）。
- **无界面**：不依赖 Qt Widgets。
- **不接管主循环**：除监听模式外，不要求宿主事件循环。

---

## 2. 快速开始

### 2.1 最小可运行代码

```c
#include "ArtNetSdk.h"
#include <stdio.h>

int main(void) {
    ArtNetSdk *sdk = ans_create();

    ans_add_artnet_target(sdk, "192.168.1.100", 6454);
    if (ans_start_outputs(sdk) != 0) {
        printf("输出启动失败: %s\n", ans_last_error(sdk));
    }

    if (ans_open_recording(sdk, "show.artrec") == 0) {
        ans_set_timecode_offset(sdk, 3600LL * 1000000LL);  // 01:00:00:00 = 第 0 帧

        // 每收到一个外部时间码调用一次
        ans_set_timecode_string(sdk, "01:00:05:12", 25);
    }

    ans_destroy(sdk);
    return 0;
}
```

### 2.2 构建 SDK 与运行自检

在本项目根目录：

```
cmake -S . -B build -G "MinGW Makefiles"
cmake --build build --target artnet_sdk artnet_sdk_test -j 8
build\bin\artnet_sdk_test.exe
```

预期最后两行：

```
[PASS] 录制 + 时间码回放自检 — ...
结果: 20 通过, 0 失败
```

---

## 3. 集成方式

### 3.1 需要分发的文件

| 文件 | 时机 |
|---|---|
| `ArtNetSdk.h` | 编译期 |
| `libartnet_sdk.dll.a`（MinGW） | 链接期 |
| `artnet_sdk.dll` | 运行期 |
| `Qt5Core.dll` `Qt5Network.dll` `Qt5SerialPort.dll` `Qt5Xml.dll` | 运行期 |
| `libgcc_s_seh-1.dll` `libstdc++-6.dll` `libwinpthread-1.dll` | 运行期（MinGW） |
| `artnet_sdk.so`（Linux） | 链接期 + 运行期 |

> 1.2 起 SDK 不再依赖 FFmpeg：DLL 只加载 Qt 与 MinGW 运行库（`avcodec/avformat` 为宿主测试 UI 使用，与 SDK 无关）。

运行库必须与宿主 exe 同目录，或位于 `PATH`。可用 `windeployqt artnet_sdk.dll` 自动收集 Qt/MinGW 运行库。

### 3.2 MinGW（推荐）

```cmake
add_executable(MyApp main.c)
target_include_directories(MyApp PRIVATE ${SDK_ROOT}/include)
target_link_libraries(MyApp PRIVATE ${SDK_ROOT}/lib/libartnet_sdk.dll.a)
```

### 3.3 MSVC

`libartnet_sdk.dll.a` 不能直接被 MSVC 使用，二选一：

1. 用 MSVC 重新构建 SDK（`cmake -G "Visual Studio 17 2022"`），得到 `artnet_sdk.lib`；
2. 运行时动态加载，不需要导入库：

```c
HMODULE h = LoadLibraryA("artnet_sdk.dll");
typedef ArtNetSdk* (*FnCreate)(void);
FnCreate create = (FnCreate)GetProcAddress(h, "ans_create");
```

完整动态加载示例见 `sdk/test/main.cpp`。

### 3.4 运行期定位 DLL

Windows 先搜索 exe 所在目录；把 `artnet_sdk.dll` 与运行库放同一目录即可，无需注册表或环境变量。

### 3.5 Linux

```bash
# .so 文件名无 lib 前缀, 用 -l: 精确指定; rpath 让运行期找到同目录库
gcc demo.c -o demo -I sdk/include -L build-linux/bin \
    -Wl,-rpath,'$ORIGIN' -l:artnet_sdk.so
```

也可 `dlopen("artnet_sdk.so", RTLD_NOW)`。完整构建/依赖/串口权限说明见 **6.17**。

---

## 4. 生命周期与线程模型

### 4.1 生命周期

```
ans_create()
   ├─ 可选: ans_start_recording() → ans_record_frame()×N → ans_stop_recording()
   ├─ ans_add_artnet_target() / ans_add_dmx512_target()
   ├─ ans_start_outputs()
   ├─ ans_open_recording()
   ├─ 时间码: ans_set_timecode*()  或  ans_start_timecode_listener()
   └─ ans_destroy()
```

`ans_destroy()` 内部顺序：停止时间码监听 → 若仍在录制则收尾 → 停止输出 → 释放资源。即使遗漏 `ans_stop_*` 也不会泄漏或损坏文件。

### 4.2 线程规则

| 场景 | 规则 |
|---|---|
| 常规调用 | 所有函数必须与 `ans_create()` 处于**同一线程**（SDK 内部使用 Qt 对象，具有线程亲和性） |
| 宿主推送时间码 | 同线程调用；建议由宿主的帧定时器/MTC 回调线程切换后调用 |
| `ans_start_timecode_listener()` | 调用线程**必须存在 Qt 事件循环**（`QApplication/QCoreApplication::exec()`，或周期性 `processEvents()`）；否则套接字与定时器不会派发 |
| 多实例 | 每个实例独立，但仍应各自在创建线程内使用 |

### 4.3 错误处理约定

- 返回 `int` 的函数：`0` 成功，`-1` 失败（部分接口另有 `1` 表示"已忽略"）。
- 失败原因通过 `ans_last_error(sdk)` 读取（UTF-8）。
- `ans_last_error` 与 `ans_selftest_result` 返回**静态缓冲区**，内容在下一次调用时被覆盖；需要保留请立即拷贝。
- 成功调用通常不清空错误文本；`ans_open_recording`、`ans_start_recording`、`ans_start_timecode_listener` 启动成功时会清空。

---

## 5. 数据结构与常量

### 5.1 `AnsPlaybackInfo`

```c
typedef struct AnsPlaybackInfo {
    int       frameRateX100;    /* 2400 / 2500 / 2997 / 3000 / 5994 / 6000 */
    int       totalFrames;      /* 总帧数 */
    long long totalDurationUs;  /* 总时长（微秒） */
    int       universeCount;    /* Universe 数量 */
} AnsPlaybackInfo;
```

`frameRateX100` 是帧率 ×100：`2500` = 25 fps，`2997` = 29.97 fps，`5994` = 59.94 fps。

### 5.2 `AnsDmxPortStatus`（1.1 新增）

```c
typedef struct AnsDmxPortStatus {
    char      port[32];       /* 串口名, 如 "COM3" (UTF-8, 以 \0 结尾) */
    int       open;           /* 1 = 串口当前已打开 */
    long long framesSent;     /* 该端口累计已上线帧数 */
    int       boundUniverse;  /* 绑定的 Universe (15 位编码); -1 = 未绑定/不过滤 */
} AnsDmxPortStatus;
```

### 5.3 时间码源常量

```c
#define ANS_TC_SOURCE_ARTNET 1   /* Art-Net TimeCode, OpCode 0x0D00 (UDP) */
#define ANS_TC_SOURCE_MTC    2   /* MIDI Time Code (quarter-frame / full-frame) */
#define ANS_TC_SOURCE_UDP    3   /* 约定 UDP 时间码: JSON / LATCU / SysEx */
#define ANS_TC_SOURCE_EXTERNAL 4 /* 进程内推送: ans_submit_timecode_frame (1.3) */
```

### 5.4 Universe 编码

Universe 使用 Art-Net 15 位编码：`(net << 8) | (subnet << 4) | universe`，取值 `0–32767`。

| 参数 | 含义 |
|---|---|
| `0` | Net 0 / SubNet 0 / Universe 0 |
| `1` | Net 0 / SubNet 0 / Universe 1 |
| `256` | Net 1 / SubNet 0 / Universe 0 |

### 5.5 触发源常量（1.2 新增）

```c
#define ANS_TRIGGER_SOURCE_UDP  1   /* UDP 监听 LATRIG 包, param = 端口 (0 → 6460) */
#define ANS_TRIGGER_SOURCE_MIDI 2   /* MIDI Program Change, param = 设备索引 (-1 → 自动) */
```

### 5.6 `AnsFrameInfo` / `AnsEndpointHeader`（1.8 新增）

```c
typedef struct AnsFrameInfo {
    long long timestampUs;    /* 帧时间戳（微秒） */
    int       protocol;       /* 0=ArtNet 1=Dmx512 2=Sacn */
    int       endpointCount;  /* 本帧端点数量 */
    int       dataLength;     /* 本帧数据区总字节（含端点头） */
    int       hours;          /* SMPTE 时 */
    int       minutes;        /* SMPTE 分 */
    int       seconds;        /* SMPTE 秒 */
    int       frames;         /* SMPTE 帧 */
    int       dropFrame;      /* 旧文件丢帧标志；归一化文件为 0 */
} AnsFrameInfo;

typedef struct AnsEndpointHeader {
    int endpointIndex;  /* 端点表下标 */
    int protocol;       /* 0=ArtNet 1=Dmx512 2=Sacn */
    int address;        /* Art-Net 编码 universe / DMX 端口号 / sACN universe */
    int length;         /* 后续数据字节数 */
} AnsEndpointHeader;
```

每帧数据区结构为：`AnsEndpointHeader × endpointCount` 与对应端点数据依次排列；批量读取时按 `infos[i].dataLength` 逐帧切分。

---

## 6. API 参考

> 约定：下文中"帧"指 `.artrec` 文件内的帧序号（从 0 开始）。

### 函数总览与索引

以下索引与 `ArtNetSdk.h` 的 **94 个导出声明**一致；在同一章节集中说明的接口合并列示。

| 分组 | API |
|---|---|
| [6.1 版本与生命周期](#61-版本与生命周期) | `ans_version`、`ans_qt_version`、`ans_create`、`ans_destroy`、`ans_last_error` |
| [6.2 输出目标](#62-输出目标) | `ans_add_artnet_target`、`ans_add_dmx512_target`、`ans_add_dmx512_target_ex`、`ans_advance_timecode`、`ans_blackout`、`ans_playback_universes`、`ans_set_playback_universe_filter`、`ans_clear_playback_universe_filter`、`ans_has_capability`、`ans_dmx_port_status` |
| [6.2 DMX 降级与控制](#62-输出目标) | `ans_set_dmx_degrade`、`ans_dmx_output_mode`、`ans_set_dmx_backup_port`、`ans_dmx_backup_port`、`ans_dmx_degraded_universes`、`ans_clear_targets`、`ans_start_outputs`、`ans_stop_outputs` |
| [6.3 直接发送 DMX](#63-直接发送-dmx) | `ans_send_dmx`、`ans_packets_sent` |
| [6.4 录制](#64-录制-artrec) | `ans_start_recording`、`ans_start_recording_ex`、`ans_record_frame`、`ans_record_packet`、`ans_stop_recording`、`ans_recorded_frames` |
| [6.5 打开与回放](#65-打开与回放) | `ans_open_recording`、`ans_reset_playback`、`ans_set_playback_paused`、`ans_current_frame`、`ans_total_frames`、`ans_frames_sent`、`ans_playback_state`、`ans_playback_info` |
| [6.6 宿主推送时间码](#66-外部时间码宿主推送) | `ans_set_timecode`、`ans_set_timecode_smpte`、`ans_set_timecode_string`、`ans_set_timecode_frame`、`ans_set_timecode_offset` |
| [6.7 DLL 监听时间码](#67-外部时间码dll-监听) | `ans_start_timecode_listener`、`ans_stop_timecode_listener`、`ans_submit_timecode_frame` |
| [6.8 自检](#68-自检) | `ans_selftest`、`ans_selftest_result` |
| [6.10 播放列表](#610-多节目与协议触发12) | `ans_playlist_clear`、`ans_playlist_add`、`ans_playlist_count`、`ans_playlist_current`、`ans_playlist_select`、`ans_playlist_next`、`ans_playlist_prev`、`ans_playlist_path`、`ans_playlist_find`、`ans_playlist_select_name` |
| [6.10 协议触发](#610-多节目与协议触发12) | `ans_bind_trigger`、`ans_clear_triggers`、`ans_trigger_count`、`ans_trigger_at`、`ans_deliver_trigger`、`ans_deliver_trigger_name`、`ans_start_trigger_listener`、`ans_stop_trigger_listener` |
| [6.13 传输控制](#613-传输控制与播放器同步12) | `ans_play`、`ans_pause`、`ans_stop`、`ans_seek_frame`、`ans_seek_us`、`ans_transport_state`、`ans_transport_position_us`、`ans_player_event` |
| [6.14 外部输入与动态文件管理](#614-外部输入与动态文件管理规范12) | `ans_playlist_insert`、`ans_playlist_remove`、`ans_playlist_remove_name`、`ans_input_timecode`、`ans_input_timecode_smpte`、`ans_input_file_index`、`ans_input_file_name` |
| [6.15 素材关联表](#615-灯光文件--素材文件关联表13-新增) | `ans_playlist_add_pair`、`ans_playlist_add_spec`、`ans_playlist_insert_pair`、`ans_playlist_set_material`、`ans_playlist_material`、`ans_material_map_save`、`ans_material_map_load` |
| [6.18 错误与消息回调](#618-统一错误回调16-新增) | `ans_set_error_callback`、`ans_set_message_callback` |
| [6.20 直接读取文件帧](#620-直接读取文件帧18-新增) | `ans_read_frames`、`ans_find_frame_by_timecode`、`ans_read_frames_at_timecode` |

### 6.1 版本与生命周期

#### `ans_version`

```c
const char* ans_version(void);
```

返回 SDK 版本字符串（当前为 `"1.9.0"`），静态常量，无需释放。

#### `ans_qt_version`

```c
const char* ans_qt_version(void);
```

返回编译 SDK 时使用的 Qt 版本（如 `"5.15.2"`）。宿主若也使用 Qt，应保持主版本一致，避免同一进程加载两套 Qt 运行库。

#### `ans_create`

```c
ArtNetSdk* ans_create(void);
```

创建实例。内部创建 `OutputManager`（Art-Net / DMX512 输出），初始无目标、输出未启动、无录制/回放。

返回实例指针；`NULL` 表示内存不足。

```c
ArtNetSdk *sdk = ans_create();
```

#### `ans_destroy`

```c
void ans_destroy(ArtNetSdk* sdk);
```

销毁实例，内部依次：停止时间码监听 → 若在录制中则收尾写入文件头 → 停止并释放输出 → 释放内存。传入 `NULL` 安全。

销毁后句柄不可再用。

#### `ans_last_error`

```c
const char* ans_last_error(ArtNetSdk* sdk);
```

返回最近一次设置的错误文本（UTF-8）；`sdk` 为 `NULL` 时返回 `"invalid sdk handle"`。

返回值为静态缓冲区，**下一次调用即失效**。

### 6.2 输出目标

输出目标在 `ans_start_outputs()` 时统一启动。目标带有 Universe 过滤能力（SDK 封装层默认不过滤，全部转发）。

#### `ans_add_artnet_target`

```c
int ans_add_artnet_target(ArtNetSdk* sdk, const char* ip, int port);
```

| 参数 | 说明 |
|---|---|
| `ip` | 目标 IPv4 地址，如 `"192.168.1.100"`；不可为空 |
| `port` | UDP 端口，`<=0` 时使用 6454 |

返回目标 ID（从 1 开始，>0），失败返回 `-1`。

说明：Art-Net 为单播；同一 Universe 会分别发往每个匹配目标。

```c
int id = ans_add_artnet_target(sdk, "192.168.1.100", 6454);
```

#### `ans_add_dmx512_target`

```c
int ans_add_dmx512_target(ArtNetSdk* sdk, const char* portName, int baudRate);
```

| 参数 | 说明 |
|---|---|
| `portName` | 串口名，如 `"COM3"`；不可为空 |
| `baudRate` | `<=0` 时使用 250000；DMX512 固定 8 数据位、2 停止位、无校验 |

返回目标 ID，失败返回 `-1`。

注意：

- 1.1.0 起支持多路 DMX512：可多次调用 `ans_add_dmx512_target_ex`（见下节），SDK 内部用同步组同相位提交；
- 同一个串口只应添加一次；重复添加会在启动阶段失败或争用端口。
- 一个串口同一时刻只能发送一个 Universe 的一帧（约 22.6 ms / 帧）。
- 物理层需要能产生 Break 的发送器；普通 RS485 芯片需由驱动/硬件产生 Break，SDK 按标准 250000/8N2 输出。

#### `ans_add_dmx512_target_ex`（1.1.0 新增）

```c
int ans_add_dmx512_target_ex(ArtNetSdk* sdk, const char* portName, int baudRate,
                             int encodedUniverse);
```

| 参数 | 说明 |
|---|---|
| `portName` | 串口名，如 `"COM3"` |
| `baudRate` | `<=0` 时使用 250000 |
| `encodedUniverse` | 15 位 Art-Net 编码（`net<<8 | subNet<<4 | universe`），`-1` 表示不过滤 |

返回目标 ID，失败 `-1`。可多次调用：每个串口只输出绑定的 Universe；节目中没有该 Universe 时向该端口写 0。多路输出由内部同步组按同一节拍提交，不串行排队。

`encodedUniverse = -1` 表示不按 Universe 过滤。由于一个串口一帧只能承载一个 Universe，该端口按 Universe 升序**轮转输出**本帧的每一个 Universe（每个节拍推进一格），节目中的全部 Universe 都会依次到达该端口，而不是固定只发其中一个。需要固定映射时请显式传入 Universe。

#### `ans_advance_timecode`（1.1.0 新增）

```c
int ans_advance_timecode(ArtNetSdk* sdk, long long timestampUs, int fps);
```

与 `ans_set_timecode` 语义一致（0=已发送，1=重复帧忽略，-1=失败），但目标帧前进且跨度 ≤120 帧时**顺序读取、只提交最后一帧**；回退或跨度较大才定位一次。长节目连续回放应使用本接口。

#### `ans_blackout`（1.1.0 新增）

```c
int ans_blackout(ArtNetSdk* sdk);
```

向当前实例全部已启动输出写入一帧 512 通道全 0，各协议使用自己的数据格式。Art-Net 等网络输出覆盖全部目标及已配置/已输出 Universe（完全无记录时回退 Universe 0），DMX512 覆盖全部串口；NPU 同样经独立 `blackout()` 实现发送。返回 0 成功，未创建输出返回 -1。

#### `ans_playback_universes`（1.1.0 新增）

```c
int ans_playback_universes(ArtNetSdk* sdk, int* encodedOut, int capacity);
```

返回节目 Universe 总数；`encodedOut` 非空时按容量写入 15 位编码列表；未打开返回 -1。

#### `ans_set_playback_universe_filter` / `ans_clear_playback_universe_filter`（1.5.0 新增）

```c
int ans_set_playback_universe_filter(ArtNetSdk* sdk,
                                     const int* encodedUniverses, int count);
int ans_clear_playback_universe_filter(ArtNetSdk* sdk);
```

重演输出按 Universe 过滤：`encodedUniverses` 为 15 位 Art-Net 编码数组（0..32767），`count` 为长度；`count<=0` 或指针为 `NULL` 等价于“不过滤”，维持当前全 Universe 输出。过滤只作用于回放输出（`ans_set_timecode` / `ans_advance_timecode` / 内建时钟），不影响 `ans_send_dmx` 与录制；打开新文件后过滤集合保持不变。返回 0 成功，sdk 无效返回 -1。

典型用法：

```c
int only[] = { (0 << 8) | (0 << 4) | 1 };   // net=0, subnet=0, universe=1
ans_set_playback_universe_filter(sdk, only, 1);
ans_open_recording(sdk, path);
// ...时间码驱动重演，只输出 Universe 1
ans_clear_playback_universe_filter(sdk);    // 恢复全输出
```

能力探测：`ans_has_capability("playback-universe-filter")` 返回 1 表示支持；旧版 DLL 返回 0，集成方应退回“全 Universe 输出”并在 UI 上提示。

#### `ans_has_capability`（1.1.0 新增）

```c
int ans_has_capability(const char* name);
```

返回 1 表示支持。当前能力名：`dmx-multi-port`、`dmx-universe-binding`、`advance-timecode`、`blackout`、`playback-universes`、`playback-universe-filter`、`playback-pause`、`dmx-port-status`、`playlist`、`protocol-trigger`、`udp-timecode`、`midi-timecode`、`trigger-by-name`、`transport-playback`、`seek`、`playlist-nav`、`playlist-select-name`、`playlist-edit`、`external-input`、`material-map`、`dmx-degrade`。

#### `ans_clear_targets`

```c
void ans_clear_targets(ArtNetSdk* sdk);
```

停止输出（若在运行）并删除全部目标。

#### `ans_start_outputs`

```c
int ans_start_outputs(ArtNetSdk* sdk);
```

按顺序启动所有目标：

- Art-Net：创建 UDP 套接字（本地端口自动分配）；
- DMX512：打开串口并配置 250000/8N2。

返回 `0` 成功；`-1` 失败：Art-Net 套接字创建失败，或已配置的 DMX512 串口无法打开（端口不存在/被占用），错误文本用 `ans_last_error` 读取。已启动时再次调用为幂等操作。

目标应在调用本函数前添加完毕；运行中新增目标需 `ans_stop_outputs` → `ans_start_outputs` 后才会注册。

#### `ans_stop_outputs`

```c
void ans_stop_outputs(ArtNetSdk* sdk);
```

停止全部输出。目标配置保留，可再次 `ans_start_outputs` 恢复。

#### `ans_dmx_port_status`（1.1.0 新增）

```c
int ans_dmx_port_status(ArtNetSdk* sdk, int index, AnsDmxPortStatus* out);
```

逐端口查询 DMX512 输出状态（结构定义见 5.2，能力名 `dmx-port-status`）。

| 参数 | 说明 |
|---|---|
| `index` | 端口序号（0 起，与添加顺序一致） |
| `out` | 输出结构指针；传 `NULL` 时仅查询端口总数 |

| 返回值 | 含义 |
|---|---|
| `out == NULL` | 返回 DMX512 端口总数（能力探测/降级判断用；未启动或无 DMX 目标为 `0`） |
| `0` | 成功，已填写 `*out` |
| `-1` | `index` 越界或 `sdk` 无效 |

- 多端口模式（≥2 路）每路对应一个独立 worker 线程，`open`/`framesSent` 反映该线程串口实际状态；
- 单端口模式返回 1 条；串口打开失败时 `open=0`（可用于区分"配置了但没发出去"）；
- `boundUniverse` 为该端口绑定的首个 Universe（`ans_add_dmx512_target` 旧接口未绑定，返回 `-1`）。

```c
int n = ans_dmx_port_status(sdk, 0, NULL);          // 端口总数
for (int i = 0; i < n; ++i) {
    AnsDmxPortStatus st;
    if (ans_dmx_port_status(sdk, i, &st) == 0)
        printf("%s open=%d sent=%lld uni=%d\n",
               st.port, st.open, st.framesSent, st.boundUniverse);
}
```

#### DMX512 硬件不足降级（1.4 新增）

硬件 COM 口不满足配置时的输出边界（能力名 `dmx-degrade`）：

| 情况 | 行为 |
|---|---|
| 没有任何串口可用 | 自动改用 Art-Net 输出到 `fallbackIp:fallbackPort`（默认 `255.255.255.255:8000`），发送全部 Universe；`ans_start_outputs` 仍返回 `0` |
| 只打开部分串口 | 仅已映射的 Universe 输出到串口，其余 Universe 丢弃（不轮转、不串行错发） |
| 关闭降级 | 串口失败时 `ans_start_outputs` 返回 `-1`（1.3 及以前的行为） |

端口→Universe 映射规则：绑定了 Universe 的端口只取自己的域；未绑定端口按 Universe 升序领取剩余域；
端口不足导致未被领取的域直接丢弃，可通过 `ans_dmx_degraded_universes` 查询。

```c
#define ANS_DMX_MODE_NORMAL           0
#define ANS_DMX_MODE_ARTNET_FALLBACK  1
#define ANS_DMX_MODE_PARTIAL          2

int ans_set_dmx_degrade(ArtNetSdk* sdk, const char* fallbackIp,
                        int fallbackPort, int enabled);
int ans_dmx_output_mode(ArtNetSdk* sdk);
int ans_dmx_degraded_universes(ArtNetSdk* sdk, int* out, int capacity);

/* 备用输出端口 (Art-Net), 组件默认 8000, 可在启动前修改 */
int ans_set_dmx_backup_port(ArtNetSdk* sdk, int port);
int ans_dmx_backup_port(ArtNetSdk* sdk);
```

| 接口 | 说明 |
|---|---|
| `ans_set_dmx_degrade` | 在 `ans_start_outputs` 之前调用；`fallbackIp=NULL/空` → 广播，`fallbackPort<=0` → 使用当前备用端口（默认 8000），`enabled=0` 关闭 |
| `ans_dmx_output_mode` | 返回 `ANS_DMX_MODE_*`；未启动或 `sdk` 无效时分别为 `0` / `-1` |
| `ans_dmx_degraded_universes` | 最近一帧被丢弃的 Universe 总数；`out` 最多写 `capacity` 个，`out=NULL` 只查数量 |
| `ans_set_dmx_backup_port` | 设置备用端口（默认 8000）；`port<=0` 恢复 8000；启动前调用 |
| `ans_dmx_backup_port` | 查询当前备用端口；`sdk` 无效返回 `-1` |

```c
ans_set_dmx_backup_port(sdk, 8000);                  // 备用端口 (默认即 8000)
ans_set_dmx_degrade(sdk, "255.255.255.255", 0, 1);   // 端口传 0 表示用备用端口
ans_add_dmx512_target(sdk, "COM3", 250000);
if (ans_start_outputs(sdk) == 0) {
    int mode = ans_dmx_output_mode(sdk);   // 1 = 无串口, 已降级为 Art-Net 备用端口
    (void)mode;
}
```

### 6.3 直接发送 DMX

#### `ans_send_dmx`

```c
int ans_send_dmx(ArtNetSdk* sdk, int universe, const unsigned char* data, int length);
```

| 参数 | 说明 |
|---|---|
| `universe` | 0–32767，按 15 位 Art-Net 编码；越界位会被掩码 |
| `data` | 通道数据指针，不可为 `NULL` |
| `length` | 数据字节数，钳制到 `0–512` |

返回 `0` 成功，`-1` 参数非法。

行为说明：

- 输出未启动时调用为**静默丢弃**（不报错），因此务必先 `ans_start_outputs`。
- Art-Net 包固定携带 512 通道，`length < 512` 时高位补 0；`length > 512` 截断。
- DMX512 目标同样按 512 通道帧发送。

```c
unsigned char dmx[512] = {0};
dmx[0] = 255;                       // CH1 = 100%
ans_send_dmx(sdk, 0, dmx, 512);     // Universe 0
```

#### `ans_packets_sent`

```c
unsigned long long ans_packets_sent(ArtNetSdk* sdk);
```

返回累计发送计数，**按 "Universe 帧" 计**：

- 每调用一次 `ans_send_dmx` / 回放一帧的每个 Universe，计数 +1（仅 Art-Net 路径）；
- 同一 Universe 发往多个 Art-Net 目标时仍只 +1；
- DMX512 串口发送**不计入**。

适合用于判断"是否在出数据"，不等同于 UDP 数据报总数。

### 6.4 录制 .artrec

#### `ans_start_recording`

```c
int ans_start_recording(ArtNetSdk* sdk, const char* path, int fps,
                        const int* universes, int universeCount);
```

| 参数 | 说明 |
|---|---|
| `path` | 输出文件路径（UTF-8）。若已存在会先删除 |
| `fps` | 文件帧率，`<=0` 时使用 30；支持 24/25/29.97/30/59.94/60 等 |
| `universes` | Universe 编码数组，如 `{0, 1}` |
| `universeCount` | 数组长度，必须 >0 |

返回 `0` 成功；`-1` 失败（已在录制、路径为空、参数非法、文件无法创建）。

说明：

- 每个 Universe 固定按 512 通道记录。
- 录制头中的总帧数/总时长在 `ans_stop_recording` 时回写。
- 录制期间仍可正常回放与输出（互不干扰），但通常不建议同时使用同一实例。

#### `ans_record_frame`

```c
int ans_record_frame(ArtNetSdk* sdk, long long timestampUs,
                     const int* universes,
                     const unsigned char* const* dmxData,
                     const int* dmxLen, int count);
```

| 参数 | 说明 |
|---|---|
| `timestampUs` | 本帧时间戳（微秒），相对录制起点；用于计算总时长 |
| `universes` | Universe 编码数组，长度为 `count` |
| `dmxData` | 各 Universe 的数据指针数组，元素可为 `NULL`（跳过） |
| `dmxLen` | 各 Universe 的数据长度数组；传 `NULL` 时按 512；单元素钳制到 0–512 |
| `count` | 本次写入的 Universe 数量 |

返回 `0` 成功；`-1` 失败（未开始录制、无有效数据、写盘失败）。

```c
const int unis[2] = {0, 1};
unsigned char a[512] = {0}, b[512] = {0};
const unsigned char *data[2] = {a, b};
const int lens[2] = {512, 512};

ans_start_recording(sdk, "demo.artrec", 25, unis, 2);
for (int i = 0; i < 75; ++i) {
    a[0] = (unsigned char)i;
    ans_record_frame(sdk, (long long)i * 1000000LL / 25, unis, data, lens, 2);
}
ans_stop_recording(sdk);
```

#### `ans_stop_recording`

```c
int ans_stop_recording(ArtNetSdk* sdk);
```

收尾：回写总帧数与总时长（`lastTs - firstTs`；时间戳无效时按 `帧数 / fps` 估算），关闭文件。

返回 `0` 成功，`-1` 失败或当前未在录制。

#### `ans_recorded_frames`

```c
long long ans_recorded_frames(ArtNetSdk* sdk);
```

返回当前录制已写入的帧数（停止后仍可读取）。

### 6.5 打开与回放

#### `ans_open_recording`

```c
int ans_open_recording(ArtNetSdk* sdk, const char* path);
```

打开 `.artrec` 用于回放。副作用：

- 停止正在运行的时间码监听；
- 当前帧复位为 `-1`，已发送帧计数清零；
- 时间码偏移（`ans_set_timecode_offset`）**保留**。

返回 `0` 成功；`-1` 失败（文件不存在、格式不符、路径为空）。

#### `ans_reset_playback`

```c
void ans_reset_playback(ArtNetSdk* sdk);
```

仅把当前帧位置复位为 `-1`（下一次相同时间码会重新发送该帧）。不改变文件、偏移与统计。

#### `ans_set_playback_paused`（1.1.0 新增）

```c
int ans_set_playback_paused(ArtNetSdk* sdk, int paused);
```

暂停/恢复时间码驱动的帧输出（能力名 `playback-pause`）。

| 参数 | 说明 |
|---|---|
| `paused` | 非 0 = 暂停；0 = 恢复 |

返回 `0` 成功；`-1` 句柄无效。

行为说明：

- 暂停期间所有时间码入口（`ans_set_timecode` / `ans_advance_timecode` / SMPTE / 帧号 / 内建监听）均返回 `1` 且不发帧，当前帧位置保持不变；
- 恢复后下一次时间码送入按当前位置正常输出；
- `ans_reset_playback` 会把当前帧复位为 `-1` 并清除暂停态。

```c
ans_set_playback_paused(sdk, 1);    // 暂停: 时间码继续送入但不出帧
ans_set_playback_paused(sdk, 0);    // 恢复: 下一次时间码按当前位置输出
```

#### `ans_current_frame`

```c
long long ans_current_frame(ArtNetSdk* sdk);
```

返回最近一次成功输出的文件帧序号；尚未输出过为 `-1`。

#### `ans_total_frames`

```c
int ans_total_frames(ArtNetSdk* sdk);
```

返回文件总帧数；未打开时返回 `0`。

#### `ans_frames_sent`

```c
int ans_frames_sent(ArtNetSdk* sdk);
```

返回本次打开以来成功输出的帧数（重复帧不计）。用于判断回放是否推进。

#### `ans_playback_state`

```c
int ans_playback_state(ArtNetSdk* sdk);
```

| 返回值 | 含义 |
|---|---|
| `0` | 未打开文件 |
| `1` | 已打开，尚未收到时间码 |
| `2` | 已收到时间码（或监听已启动） |

#### `ans_playback_info`

```c
int ans_playback_info(ArtNetSdk* sdk, AnsPlaybackInfo* info);
```

读取文件元信息。返回 `0` 成功；`-1` 未打开或 `info` 为空。

```c
AnsPlaybackInfo info;
if (ans_playback_info(sdk, &info) == 0)
    printf("%d.%02d fps, %d 帧, %d 个域\n",
           info.frameRateX100 / 100, info.frameRateX100 % 100,
           info.totalFrames, info.universeCount);
```

### 6.6 外部时间码（宿主推送）

所有时间码入口共享同一套定位逻辑：

1. `rel = 时间码 - offset`；
2. `frame = round(rel × fps / 1e6)`，钳制到 `[0, totalFrames-1]`；
3. 与当前帧相同 → 返回 `1`（忽略）；
4. 否则定位并输出该帧 → 返回 `0`。

#### `ans_set_timecode`

```c
int ans_set_timecode(ArtNetSdk* sdk, long long timestampUs, int fps);
```

| 参数 | 说明 |
|---|---|
| `timestampUs` | 绝对时间码（微秒），不小于 0 |
| `fps` | `0` = 使用文件帧率；`2997` = 29.97；`5994` = 59.94；其它整数为该帧率 |

返回：`0` 已输出，`1` 忽略（早于偏移起点或重复帧），`-1` 失败。

```c
ans_set_timecode(sdk, 3600LL*1000000LL + 5*40000, 25);  // 01:00:05:00 @25fps
```

#### `ans_set_timecode_smpte`

```c
int ans_set_timecode_smpte(ArtNetSdk* sdk, int hh, int mm, int ss, int ff, int fps);
```

按 **非丢帧** SMPTE 计数的便捷入口：`hh:mm:ss:ff`。

- `fps <= 0` 使用文件帧率；`2997` 表示 29.97；
- `ff` 必须小于名义帧率（29.97 → 30）；
- 内部按名义帧数换算为真实时间后定位，29.97/59.94 下结果与时间轴一致；
- 丢帧计数请使用 `ans_set_timecode_string` 的 `;` 写法。

返回值同 `ans_set_timecode`。

#### `ans_set_timecode_string`

```c
int ans_set_timecode_string(ArtNetSdk* sdk, const char* smpte, int fps);
```

解析 SMPTE 字符串并定位。

| 写法 | 含义 |
|---|---|
| `"01:00:05:12"` | 非丢帧（冒号分隔） |
| `"01:00:05;12"` | 丢帧计数（分号），仅 29.97 / 59.94 生效 |

规则：

- 格式必须为 4 段数字；`hh` 0–23，`mm/ss` 0–59，`ff` < 名义帧率；
- 丢帧换算：每分钟丢 2 帧（29.97）/ 4 帧（59.94），整十分钟不丢；
- 非法格式或数值越界返回 `-1`；
- 其余返回值同 `ans_set_timecode`。

```c
ans_set_timecode_string(sdk, "01:00:00;00", 2997);  // 丢帧 00:00:00 后第 1 分钟
```

#### `ans_set_timecode_frame`

```c
int ans_set_timecode_frame(ArtNetSdk* sdk, long long frameIndex, int fps);
```

时间码源已经给出帧计数（MTC full-frame、LTC 解码器）时使用。内部换算：`ts = frameIndex / fps + offset`。

返回 `0`/`1`/`-1`，语义同上。

#### `ans_set_timecode_offset`

```c
void ans_set_timecode_offset(ArtNetSdk* sdk, long long offsetUs);
```

设置时间码基准偏移，**影响之后所有时间码入口**。

典型场景：演出时间码从 `01:00:00:00` 起算，而文件第 0 帧应对应该时刻：

```c
ans_set_timecode_offset(sdk, 3600LL * 1000000LL);
```

文件重新打开时偏移保留；需要复位传 `0`。

### 6.7 外部时间码（DLL 监听）

让 DLL 自行接收外部时间码并驱动回放，宿主只需负责输出目标与文件。

#### `ans_start_timecode_listener`

```c
int ans_start_timecode_listener(ArtNetSdk* sdk, int source, int param, int fps);
```

前置条件：

- 已 `ans_open_recording`；
- 已 `ans_start_outputs`（否则返回 `-1`，这正是常见错误来源）；
- 调用线程存在 Qt 事件循环。

| `source` | `param` 含义 |
|---|---|
| `ANS_TC_SOURCE_ARTNET` | UDP 监听端口，`0` → 6454。监听 Art-Net TimeCode（OpCode `0x0D00`） |
| `ANS_TC_SOURCE_MTC` | MIDI 输入设备索引，`-1` → 第一个可用设备 |
| `ANS_TC_SOURCE_UDP` | UDP 时间码监听端口（JSON / LATCU / SysEx），`0` → 6461（见 6.12） |
| `ANS_TC_SOURCE_EXTERNAL` | `param` 忽略；由 `ans_submit_timecode_frame` 在进程内推送（见 6.12.4） |

> 组件的时间码源为 MIDI、UDP 与进程内推送三类，不含音视频/文件时间码。

| `fps` | 含义 |
|---|---|
| `0` | 使用文件帧率 |
| 其它 | 时钟期望帧率（用于内部帧序号计算） |

返回 `0` 成功，`-1` 失败。重复调用会先停止旧监听。

收到时间码后按 `6.6` 的规则定位并输出，无需宿主干预。

```c
ans_set_timecode_offset(sdk, 3600LL * 1000000LL);
ans_start_timecode_listener(sdk, ANS_TC_SOURCE_ARTNET, 6454, 0);
```

注意：

- Art-Net TimeCode 的 6454 端口若已被其它 Art-Net 程序占用会启动失败；
- 监听 2 秒收不到新时间码会把超时信息写入 `ans_last_error`，收到新时间码后自动恢复；
- MTC 需要系统存在 MIDI 输入设备；Windows 走 WinMM，Linux 走 ALSA sequencer（需 `libasound2-dev`，设备索引与 `aconnect -l` 顺序一致）。
- `ANS_TC_SOURCE_UDP` 收到非法包（长度不足/magic 不符/时间码越界）会静默丢弃，不触发超时重置。

#### `ans_stop_timecode_listener`

```c
void ans_stop_timecode_listener(ArtNetSdk* sdk);
```

停止并释放监听。未启动时调用安全。`ans_destroy` 会自动调用。

#### `ans_submit_timecode_frame`（1.3 新增）

```c
int ans_submit_timecode_frame(ArtNetSdk* sdk, const char* role, double frameRate,
                              const char* timecode, const char* material,
                              int materialIndex, long long ptsUs,
                              long long wallMsEpoch, long long sequence);
```

进程内直接提交第三方时间码消息（8 字段与 Qt 信号 `timecodeFrame` 一致），无需走 UDP/MIDI。
须先调用 `ans_start_timecode_listener(sdk, ANS_TC_SOURCE_EXTERNAL, 0, fps)`。

| 参数 | 说明 |
|---|---|
| `role` | 来源标识（可空），如 `"host"` |
| `frameRate` | 帧率（可为小数，如 `29.97`）；`<= 0` 用监听配置帧率 |
| `timecode` | SMPTE `HH:MM:SS:FF` / `HH:MM:SS;FF`（可空） |
| `material` / `materialIndex` | 素材名 / 素材库索引；命中关联表（6.15）时自动切换节目 |
| `ptsUs` | 媒体时间（微秒），`< 0` 表示未提供 |
| `wallMsEpoch` | 墙钟毫秒（可传 0） |
| `sequence` | 序号；`< 0` 由组件自动递增 |

- 时间来源优先级：`timecode` > `ptsUs`，两者都无效返回 `-1`；
- 返回 `0` 已接受；`-1` 表示监听未启动、监听源不是 `ANS_TC_SOURCE_EXTERNAL` 或参数无效（原因见 `ans_last_error`）；
- 与 Qt 信号直连等价：`connect(src, &Src::timecodeFrame, clk, &ExternalTimecodeClock::submit)`（见 6.12.4）。

```c
ans_start_timecode_listener(sdk, ANS_TC_SOURCE_EXTERNAL, 0, 30);
ans_submit_timecode_frame(sdk, "host", 29.97, "00:06:51:15",
                          "片头_showcase.mp4", 2, 411729, 0, 1);
```

### 6.8 自检

#### `ans_selftest`

```c
int ans_selftest(void);
```

无参数、全局执行一次完整闭环（不依赖 Qt 事件循环）：

1. 在系统临时目录录制 1801 帧素材（30 fps，1 个 Universe，CH1 = 帧号 × 8）；
2. 打开该文件，添加 `127.0.0.1:<随机端口>` 的 Art-Net 目标并启动输出；
3. 推送 30 个时间码，校验收到 30 个 ArtDmx 包；
4. 校验 SMPTE 字符串、分钟位、丢帧、偏移、帧号、文件信息、SMPTE 便捷入口；
5. 删除临时文件。

返回 `0` 表示全部通过；非 0 为失败步骤：

| 返回 | 失败环节 |
|---|---|
| 1 | 录制启动 |
| 2 | 写入帧 |
| 3 | UDP 绑定 |
| 4 | 打开录制 |
| 5 | 输出启动 |
| 6 | 推送时间码收发校验 |
| 7 | SMPTE 字符串定位 |
| 8 | 分钟位 / 丢帧换算 |
| 9 | 时间码偏移 |
| 10 | 帧号驱动 |
| 11 | 文件信息 |
| 12 | SMPTE 便捷入口 |

#### `ans_selftest_result`

```c
const char* ans_selftest_result(void);
```

返回最近一次自检的详情文本（UTF-8），静态缓冲区，下次调用失效。

### 6.9 多端口同步与降级约束

1.1 起支持一个实例配置多路 DMX512 串口（`ans_add_dmx512_target_ex` 多次调用）。集成方必须理解以下同步与降级约束：

**同相位提交**

- 同一节拍（tick）内多端口必须同相位提交：内部由 `DmxSyncGroup` 为每路端口分配独立 worker 线程，协调者一次性发布（各口帧数据 + 统一绝对时刻），各线程自旋等待到同一时刻同时触发 BREAK，端口间偏差为微秒级；
- **禁止 N 路串行排队发送**：串行逐口发送会让后续端口依次滞后，多路灯具出现可见的"扫出"错位。

**单口带宽上限**

- 单路 512 字节帧 @ 250000 bps、8N2（1 起始 + 8 数据 + 2 停止 = 11 bit/字节）一帧上线时间约 **22.6 ms**，即每端口约 **44 Hz** 上限；
- 若串行发送 N 路，第 k 路滞后约 (k-1)×22.6 ms，总吞吐被端口数线性拖垮——这正是采用同步组的原因。

**能力判定**

集成方在启用多路功能前应做运行时探测，任一成立即视为支持：

- `ans_version()` 返回 ≥ `1.2`；
- `ans_has_capability("dmx-multi-port")`、`ans_has_capability("dmx-universe-binding")`、`ans_has_capability("playback-pause")`、`ans_has_capability("dmx-port-status")`、`ans_has_capability("playlist")`、`ans_has_capability("protocol-trigger")`、`ans_has_capability("dmx-degrade")` 返回 `1`。

**降级行为**

- 宿主配置面板只选 1 个 `dmxPorts` 时，旧接口（`ans_add_dmx512_target` + 时间码回放）即可运行，无需任何 1.1 能力；
- 配置多个端口时，第二路起应在 UI 上标注「需组件支持」；
- 能力缺失（旧版 DLL）时**不得静默错发**：宁可只发第一路并明确报错/告警，也不能把多 Universe 数据串行进单口导致相位错乱；
- 运行期可用 `ans_dmx_port_status` 逐口确认 `open`/`framesSent`，发现某路未打开或帧数停滞时上报告警。

**硬件不足降级（1.4）**

- 没有任何串口可用：自动改用 Art-Net 输出到备用端口（默认 `255.255.255.255:8000`，可用 `ans_set_dmx_backup_port` 改端口、`ans_set_dmx_degrade` 改 IP 或关闭），`ans_start_outputs` 返回 `0`，`ans_dmx_output_mode` 返回 `1`；
- 串口数量少于需要的域：只输出已映射的域，其余域直接丢弃，`ans_dmx_output_mode` 返回 `2`，`ans_dmx_degraded_universes` 可查最近丢弃列表；
- 关闭降级（`enabled=0`）时恢复“串口失败即 `ans_start_outputs` 返回 `-1`”。

### 6.10 多节目与协议触发（1.2 新增）

一次加载多个 `.artrec` 节目，由联动协议（LATRIG UDP 或 MIDI Program Change）触发切换到哪一个，省去宿主每次重新打开文件。能力名：`playlist`、`protocol-trigger`。

> 需要按时间码报文里的素材（`material` / `materialIndex`）自动选择节目时，须先建立「灯光文件 ↔ 素材文件」关联表，见 **6.15**。

#### `ans_playlist_clear`

```c
void ans_playlist_clear(ArtNetSdk* sdk);
```

清空播放列表并关闭当前回放文件（`playbackOpen=false`、`playlistCurrent=-1`），**不停止输出**，也不清空触发绑定。未激活任何节目时调用安全。

#### `ans_playlist_add`

```c
int ans_playlist_add(ArtNetSdk* sdk, const char* path);
```

追加一个 `.artrec` 节目文件，成功返回其索引（从 `0` 起）；`path` 为空或文件不存在返回 `-1`。只登记路径，不在此刻打开文件（打开发生在 `ans_playlist_select`）。

#### `ans_playlist_count`

```c
int ans_playlist_count(ArtNetSdk* sdk);
```

返回节目总数；`sdk` 无效返回 `-1`。

#### `ans_playlist_current`

```c
int ans_playlist_current(ArtNetSdk* sdk);
```

返回当前激活的节目索引；`-1` 表示无（尚未选择，或选择失败/已清空）。

#### `ans_playlist_select`

```c
int ans_playlist_select(ArtNetSdk* sdk, int index);
```

激活第 `index` 个节目：关闭旧文件 → 打开新文件，成功后置 `playbackOpen=true`、`currentFrame=-1`、发送计数基线复位、清空错误。返回 `0`；索引越界、正在录制或文件打开失败返回 `-1`。

- `tcOffsetUs`（时间码基准偏移）与 `playbackPaused`（暂停态）**保持不变**，属于宿主配置，不因切节目重置；
- 录制中调用会被拒绝，避免录制/回放争用同一 reader。

#### `ans_playlist_next` / `ans_playlist_prev`

```c
int ans_playlist_next(ArtNetSdk* sdk);
int ans_playlist_prev(ArtNetSdk* sdk);
```

切换到下一个 / 上一个节目，**循环**（末尾→首个，首个→末尾）。未选中节目时，`next` 从索引 0 开始、`prev` 从最后一个开始。切换前若正在播放，切换成功后自动从新文件头继续播放；否则保持停止态。

返回新节目索引（`>=0`）；播放列表为空或切换失败返回 `-1`。

#### `ans_playlist_path`

```c
int ans_playlist_path(ArtNetSdk* sdk, int index, const char** outPath);
```

读取第 `index` 个节目路径（UTF-8）。`outPath == NULL` 时仅校验索引。返回 `0` 成功，`-1` 越界或 `sdk` 无效。返回的字符串位于**静态缓冲区**，下次调用即失效。

#### `ans_playlist_find`

```c
int ans_playlist_find(ArtNetSdk* sdk, const char* name);
```

按名称查找节目，`name` 必须是 **UTF-8** 编码（中文文件名直接传 UTF-8 字节即可）。匹配优先级：

1. 完整路径相等；
2. 文件名（basename）相等；
3. **不含扩展名**的文件名相等（如 `"节目A"` 可匹配 `"节目A.artrec"`）。

匹配前统一做：去首尾空白、Unicode **NFC 归一化**（兼容 macOS 的 NFD 中文/带音调字符）、路径分隔符归一（`\` 视同 `/`），并忽略大小写。重名取首个。返回索引（`>=0`）；未找到或参数无效返回 `-1`。

#### `ans_playlist_select_name`

```c
int ans_playlist_select_name(ArtNetSdk* sdk, const char* name);
```

按名称激活节目（指定当前播放的灯光文件），匹配规则与 `ans_playlist_find` 完全一致，支持中文文件名。若切换前正在播放，切换成功后自动从新文件头继续播放；否则保持停止态。返回 `0` 成功；未找到或打开失败返回 `-1`（原因写入 `ans_last_error`）。

```c
// 中文文件名示例 (C 源文件以 UTF-8 编码保存)
ans_playlist_add(sdk, "D:/shows/开场灯光.artrec");
ans_playlist_select_name(sdk, "开场灯光");                 // 省略扩展名也可
ans_playlist_select_name(sdk, "开场灯光.artrec");           // 文件名
ans_playlist_select_name(sdk, "D:\\shows\\开场灯光.artrec"); // 完整路径, 反斜杠亦可
```

#### `ans_deliver_trigger_name`

```c
int ans_deliver_trigger_name(ArtNetSdk* sdk, const char* name);
```

按文件名直接切换节目（等价于 `ans_playlist_find` + `ans_playlist_select`），供宿主桥接自定义协议。返回：`0` 已切换；`1` 未找到（同时写 `ans_last_error`）；`-1` 参数无效或打开失败。

#### `ans_bind_trigger`

```c
int ans_bind_trigger(ArtNetSdk* sdk, int code, int playlistIndex);
```

绑定「触发码 → 节目索引」，同一 `code` 重复绑定会覆盖。返回 `0`；`sdk` 无效或 `playlistIndex` 越界返回 `-1`。

#### `ans_clear_triggers`

```c
void ans_clear_triggers(ArtNetSdk* sdk);
```

清空全部触发绑定。不影响播放列表与当前节目。

#### `ans_trigger_count`

```c
int ans_trigger_count(ArtNetSdk* sdk);
```

返回绑定条目数；`sdk` 无效返回 `-1`。

#### `ans_trigger_at`

```c
int ans_trigger_at(ArtNetSdk* sdk, int i, int* outCode, int* outIndex);
```

读取第 `i` 条绑定，`outCode`/`outIndex` 可为 `NULL`。条目按触发码**升序**枚举。返回 `0`；`i` 越界或 `sdk` 无效返回 `-1`。

#### `ans_deliver_trigger`

```c
int ans_deliver_trigger(ArtNetSdk* sdk, int code);
```

宿主直接投递一个触发码（用于自定义协议桥接到本模块）。返回：

| 返回值 | 含义 |
|---|---|
| `0` | 命中绑定且节目切换成功 |
| `1` | 既无绑定、也不在节目索引范围内（同时写 `ans_last_error`） |
| `-1` | `sdk` 无效，或切换节目失败 |

解析优先级：命中 `ans_bind_trigger` 绑定 → 绑定节目；否则把 `code` 当作 0 基节目索引尝试切换。

#### `ans_start_trigger_listener`

```c
int ans_start_trigger_listener(ArtNetSdk* sdk, int source, int param);
```

启动内建触发监听，返回 `0` / `-1`。**不要求已打开节目**——可先启动监听，收到触发包时再切换。重复调用会先停止旧监听。

| `source` | `param` 含义 |
|---|---|
| `ANS_TRIGGER_SOURCE_UDP` | UDP 监听端口，`0` → `6460`（绑定 `AnyIPv4`，允许地址复用） |
| `ANS_TRIGGER_SOURCE_MIDI` | MIDI 输入设备索引，`-1` → 第一个可用设备（Windows: WinMM；Linux: ALSA sequencer） |

- 需要 Qt 事件循环（与时间码监听相同）；
- 可与时间码监听并存；但 MIDI 触发监听与 MTC 时间码监听会争用同一 MIDI 输入设备，无法共用。
- Linux 下需安装 `libasound2-dev`，并用 `aconnect -l` 确认存在 MIDI 输入源；设备索引顺序与 `aconnect -l` 一致。

#### `ans_stop_trigger_listener`

```c
void ans_stop_trigger_listener(ArtNetSdk* sdk);
```

停止并释放触发监听（关闭 UDP 套接字 / MIDI 句柄）。未启动时调用安全。`ans_destroy` 会自动调用。

### 6.11 LATRIG 联动协议（1.2）

DLL 内建 UDP 触发监听所遵循的线上格式。多文件场景下，协议必须能直接指明目标节目，因此提供两种报文：**v2（推荐，可指定索引或文件名）** 与 **v1（兼容旧版，仅索引/绑定码）**。均为小端序。

#### v2（16 + N 字节，推荐）

| 偏移 | 长度 | 类型 | 字段 | 说明 |
|---|---|---|---|---|
| 0 | 8 | char[8] | magic | 固定 ASCII `"LATRIG02"`（无 `\0`） |
| 8 | 1 | uint8 | kind | `0` = 按索引，`1` = 按文件名 |
| 9 | 3 | — | reserved | 保留，填 0 |
| 12 | 4 | int32 | index | `kind=0` 时有效；0 基索引，越界忽略 |
| 16 | N | char[N] | name | `kind=1` 时有效；UTF-8，长度 = 包长 − 16（1..255），可传完整路径或仅文件名 |

#### v1（12 字节，兼容）

| 偏移 | 长度 | 类型 | 字段 | 说明 |
|---|---|---|---|---|
| 0 | 8 | char[8] | magic | 固定 ASCII `"LATRIG01"`（无 `\0`） |
| 8 | 4 | int32 | code | 触发码：命中绑定则用绑定节目，否则视为 0 基索引 |

默认端口 **6460**（`ans_start_trigger_listener` 的 `param` 传 0 时）。

**处理规则**

- v2：`kind=0` → 直接 `ans_playlist_select(index)`；`kind=1` → 按 `ans_playlist_find(name)` 匹配后切换；
- v1：`code` 命中 `ans_bind_trigger` 的绑定则切到绑定节目；未命中则按 0 基索引尝试；仍越界则写 `ans_last_error`（不影响运行）；
- magic/长度不符、索引越界、文件名未找到 → **静默丢弃或仅记错误**，播放器保持原状态；
- 文件名匹配规则同 `ans_playlist_find`：完整路径 / basename / 不含扩展名三者任一相等即命中，支持 UTF-8 中文，做 NFC 归一化与分隔符统一，不区分大小写；重名取首个。

**v2 发送示例（按文件名）**

```c
const char *name = "show_B.artrec";
unsigned char pkt[16 + 255];
memcpy(pkt, "LATRIG02", 8);
pkt[8] = 1;                       // kind = 文件名
pkt[9] = pkt[10] = pkt[11] = 0;
int32_t index = 0;                // kind=1 时忽略
memcpy(pkt + 12, &index, 4);
size_t n = strlen(name);
memcpy(pkt + 16, name, n);
sendto(sock, (const char*)pkt, 16 + n, 0, (struct sockaddr*)&dst, sizeof(dst));
```

**MIDI Program Change 映射**

| MIDI 消息 | 说明 |
|---|---|
| `0xCn pp`（status 低 4 位为通道 `n`，数据字节 `pp`） | `pp` 即触发码（`0..127`）：命中 `ans_bind_trigger` 绑定则切绑定节目，否则作为 0 基索引切换 |

> MIDI 只能携带索引（Program Number），无法携带文件名；需要按文件名触发时请使用 LATRIG v2（`kind=1`）。

两平台统一采用「低字节 = 含通道的 status、次字节 = data1」的布局：Windows 直接取 WinMM 的 `dwParam1`，Linux 由 ALSA `snd_midi_event_decode` 还原后按同一布局编码。SDK 只取 `pp` 作为触发码。

**MIDI 后端说明**

| 平台 | 后端 | 说明 |
|---|---|---|
| Windows | WinMM (`midiInOpen`, `CALLBACK_FUNCTION`) | 回调在系统线程，SDK 排队投递回 Qt 线程 |
| Linux | ALSA sequencer (`snd_seq`) | 独立线程 poll，需 `-lasound`（仅 Linux 构建时启用） |
| 其它 | 不支持 | `ans_start_trigger_listener` 返回 `-1` 并写 `ans_last_error` |

**完整流程示例**

```c
// 1) 一次加载多个节目
int idxA = ans_playlist_add(sdk, "show_A.artrec");
int idxB = ans_playlist_add(sdk, "show_B.artrec");

// 2) 可选: 绑定触发码 → 节目 (未绑定时 code/索引直接当 0 基索引)
ans_bind_trigger(sdk, 1, idxA);
ans_bind_trigger(sdk, 2, idxB);

// 3) 三种指定方式任选:
ans_playlist_select(sdk, idxB);                        // 直接索引
ans_deliver_trigger(sdk, 2);                           // 触发码 (绑定优先, 否则索引)
ans_deliver_trigger_name(sdk, "show_B.artrec");        // 直接文件名
int i = ans_playlist_find(sdk, "show_B.artrec");       // 先查索引

// 4) 启动 LATRIG 监听 (默认 6460), 之后由协议报文直接指定索引或文件名
ans_start_trigger_listener(sdk, ANS_TRIGGER_SOURCE_UDP, 0);
```

联动端发送 v1（12 字节，`code = 2`）的 C 代码：

```c
unsigned char pkt[12];
memcpy(pkt, "LATRIG01", 8);
int32_t code = 2;
memcpy(pkt + 8, &code, 4);            // 小端平台
sendto(sock, (const char*)pkt, 12, 0, (struct sockaddr*)&dst, sizeof(dst));
```

### 6.12 UDP 时间码协议（JSON 优先 / LATCU 兼容，1.2）

组件内建 `ANS_TC_SOURCE_UDP` 监听同一端口，按首字节自动识别三种报文：
`{` 开头为 JSON，`0xF0` 开头为 MIDI SysEx，`LATCU001` 开头为二进制。默认端口 **6461**。

#### 6.12.1 JSON 报文（推荐，主机播放器）

```json
{
  "role": "host",
  "fps": 29.970,
  "frameIndex": 12345,
  "ptsUs": 411729,
  "timecode": "00:06:51:15",
  "wallMs": 1732600000000,
  "seq": 12346,
  "material": "片头_showcase.mp4",
  "materialIndex": 2
}
```

| 字段 | 类型 | 必需 | 说明 |
|---|---|---|---|
| `role` | string | 否 | 来源标识，`"host"` 表示主机播放器；网关转发也接受 |
| `fps` | number | 否 | 帧率，可为小数（`29.970`）；缺省用监听配置帧率 |
| `frameIndex` | int | 否* | 绝对帧号 |
| `ptsUs` | int | 否* | 媒体时间（微秒） |
| `timecode` | string | 否* | SMPTE `HH:MM:SS:FF`，drop-frame 用 `HH:MM:SS;FF` |
| `wallMs` | int | 否 | 墙钟毫秒（发送时刻），可用于延迟统计 |
| `seq` | int | 否 | 序号，用于去重与乱序丢弃 |
| `material` | string | 否 | 素材名（UTF-8，可含中文） |
| `materialIndex` | int | 否 | 素材库顺序索引 |

\* 四者至少提供一个，时间来源优先级：**`timecode` > `ptsUs` > `frameIndex`**。

**处理规则**

- JSON 语法错误或四个时间字段全缺 → 静默丢弃；
- `seq` 重复或倒退（差值 < 1000）→ 丢弃；倒退 ≥ 1000 视为发送端重启并重新接受；
- `material` 或 `materialIndex` 变化 → 组件的 `UdpTimeCodeClock` 发出 `materialChanged(material, index)`；
  监听运行中**按关联表（6.15）自动匹配并切换灯光文件**：精确项（索引+名称）> 素材名 > 素材索引 >
  旧行为（索引视为播放列表索引）> 素材名匹配灯光文件名；已匹配到当前节目时不重复切换，
  切换前在播放则从新文件头继续播放；
- 超过 2 秒未收到合法包 → 写 `ans_last_error` 并结束监听。

**发送示例（C++ / Qt）**

```cpp
QJsonObject o{
    {"role", "host"}, {"fps", 29.970}, {"frameIndex", frameIdx},
    {"ptsUs", ptsUs}, {"timecode", tcStr},
    {"wallMs", QDateTime::currentMSecsSinceEpoch()}, {"seq", ++seq},
    {"material", "片头_showcase.mp4"}, {"materialIndex", 2}
};
sock.writeDatagram(QJsonDocument(o).toJson(QJsonDocument::Compact),
                   QHostAddress::LocalHost, 6461);
```

#### 6.12.2 LATCU 二进制（兼容旧发送端）

**小端序**，固定 16 字节：

| 偏移 | 长度 | 类型 | 字段 | 说明 |
|---|---|---|---|---|
| 0 | 8 | char[8] | magic | 固定 ASCII `"LATCU001"`（无 `\0`） |
| 8 | 8 | int64 | tcUs | 时间码微秒，`>= 0`，上限 `360000000000`（100 小时） |

默认端口 **6461**（`ans_start_timecode_listener` 的 `param` 传 0 时）。

**处理规则**

- 数据报长度 `< 16`、magic 不符或 `tcUs` 越界 → **静默丢弃**（不重置超时）；
- 合法包到达后按 `帧号 = tcUs × fps / 1e6` 换算并驱动回放，与 Art-Net TimeCode 路径一致；
- 超过 2 秒未收到合法包 → 写 `ans_last_error` 并结束监听（与 Art-Net TimeCode 一致）。

**发送示例（C）**

```c
unsigned char pkt[16];
memcpy(pkt, "LATCU001", 8);
int64_t tcUs = 3600LL * 1000000LL;     // 01:00:00:00 基准
memcpy(pkt + 8, &tcUs, 8);             // 小端平台
sendto(sock, (const char*)pkt, 16, 0, (struct sockaddr*)&dst, sizeof(dst));
```

#### 6.12.3 MTC / SyncPlayer SysEx（UDP 承载）

同一端口收到 `0xF0` 开头的报文时按 SysEx 解析；一个数据报可连续拼接多条消息（`F0…F7`）。

| 报文 | 字节序列 | 说明 |
|---|---|---|
| MTC Full Frame | `F0 7F <dev> 01 01 hh mm ss ff F7` | 标准通用实时 SysEx，专业设备通用 |
| SyncPlayer 素材 | `F0 7D 00 53 50 ver len idxHi idxLo <name…> F7` | 厂商自定义，携带素材名与素材索引 |

- **MTC**：`hh/mm/ss/ff` 为 **BCD**；`hh` 高 2 位为帧率类型（0=24、1=25、2=29.97、3=30）。
  示例 `F0 7F 7E 01 01 06 51 15 0F F7` → `06:51:15:15` @24fps = 第 `592215` 帧。
- **素材**：`ver` 版本、`len` 名称长度（与剩余字节不一致时以剩余字节为准）、`idx` 素材库顺序；名称按 **UTF-8** 解码（可含中文）。
  `material` / `materialIndex` 变化触发 `materialChanged(material, index)`。
- 仅含素材消息的数据报**不产生帧**，但会刷新 2 秒超时。

#### 6.12.4 第三方消息接口（进程内，C++ 信号 / C API）

第三方组件若已在进程内以 Qt 信号广播时间码，可直接连接到组件的 `ExternalTimecodeClock`，无需走 UDP。
信号/槽签名**完全一致（8 参数）**：

```cpp
void timecodeFrame(const QString &role, double frameRate, const QString &timecode,
                   const QString &material, int materialIndex,
                   qint64 ptsUs, qint64 wallMsEpoch, qint64 sequence);
```

接入方式：

```cpp
auto *clk = new ExternalTimecodeClock(this);
SyncClockConfig cfg;
cfg.clockType = SyncClockType::ExternalTimecode;
cfg.frameRate = 30;
clk->start(cfg);

// 直接消息-槽绑定 (第三方 emit timecodeFrame(...) 即驱动灯光)
connect(thirdParty, &ThirdPartyPlayer::timecodeFrame,
        clk, &ExternalTimecodeClock::submit);

// 或手动提交
clk->submit("host", 29.970, "00:06:51:15", "片头_showcase.mp4", 2,
            411729, QDateTime::currentMSecsSinceEpoch(), seq);
```

**解析与匹配规则**

- 时间来源优先级：`timecode`（按 `frameRate` 解析 SMPTE）> `ptsUs`；两者都无效则丢弃该消息；
- `material` / `materialIndex` 变化时发出 `materialChanged(material, index)`，并按 **6.15 关联表**匹配切换灯光文件
  （精确项 > 素材名 > 素材索引，已匹配不重复切换）；仅素材变化、无时间信息时不会产生帧；
- 完整帧再以 `timecodeFrame(TimecodeFrame)` 发出（字段原样透传，`ptsUs` 为归一化后的媒体时间），随后发出 `frameTick`；
  `sequence < 0` 时由组件自动递增补全；
- 支持队列连接（`TimecodeFrame` 已注册元类型），可跨线程投递；
- **C API 等价入口**：`ans_start_timecode_listener(sdk, ANS_TC_SOURCE_EXTERNAL, 0, fps)` +
  `ans_submit_timecode_frame(...)`（见 6.7），无需在宿主内直接使用 C++ 时钟类。

### 6.13 传输控制与播放器同步（1.2）

灯光文件播放提供与媒体播放器一致的四个传输操作。状态机：

```
        ans_play                ans_pause
STOPPED ────────► PLAYING ◄──────────────► PAUSED
   ▲                 │   ans_play (解除暂停)    ▲
   │   ans_stop      │                          │
   └─────────────────┴──────────────────────────┘
```

| 接口 | 语义 | 返回 |
|---|---|---|
| `ans_play(sdk)` | 播放：从当前位置继续；停止态从第 0 帧开始推进；到末帧自动转暂停 | `0` / `-1` |
| `ans_pause(sdk)` | 暂停：停止推进并保持当前帧 | `0` / `-1` |
| `ans_stop(sdk)` | 停止：停止推进并回到第 0 帧位置（不自动发帧） | `0` / `-1` |
| `ans_seek_frame(sdk, frame)` | 定位到 0 基帧号，**立即输出该帧**；播放中从新位置继续 | `0` / `-1` |
| `ans_seek_us(sdk, mediaUs)` | 按媒体时间（微秒，不含时间码偏移）定位 | `0` / `-1` |
| `ans_transport_state(sdk)` | `0` 停止 / `1` 播放 / `2` 暂停；`-1` 无效 | int |
| `ans_transport_position_us(sdk)` | 当前媒体位置（微秒，不含偏移） | long long |

**两种驱动方式**

- **内部时钟**（默认）：`ans_play` 启动内部计时，按文件帧率自动推进并发送；`ans_pause` 冻结，`ans_seek_*` 重定位后续播。
- **外部时间码**：当 `ans_start_timecode_listener` 运行中，`ans_play` 仅解除暂停，位置完全由时间码驱动；`ans_pause` 抑制发帧。

**与播放器同步**

宿主在播放器回调里调用 `ans_player_event`，即可把播放器行为映射到灯光回放：

| `event` | 对应操作 | `value` |
|---|---|---|
| `ANS_PLAYER_PLAY` | `ans_play` | 忽略 |
| `ANS_PLAYER_PAUSE` | `ans_pause` | 忽略 |
| `ANS_PLAYER_STOP` | `ans_stop` | 忽略 |
| `ANS_PLAYER_SEEK` | `ans_seek_us` | 播放器媒体时间（微秒） |

```c
// 播放器回调示例
void on_player_state_changed(int state, long long posUs) {
    switch (state) {
        case PLAYER_PLAYING: ans_player_event(sdk, ANS_PLAYER_PLAY, 0); break;
        case PLAYER_PAUSED:  ans_player_event(sdk, ANS_PLAYER_PAUSE, 0); break;
        case PLAYER_STOPPED: ans_player_event(sdk, ANS_PLAYER_STOP, 0); break;
    }
}
void on_player_seeked(long long posUs) {
    ans_player_event(sdk, ANS_PLAYER_SEEK, posUs);
}
```

注意：

- `ans_open_recording` / `ans_playlist_select` / `ans_playlist_clear` 会把传输状态复位为 `STOPPED`；
- `ANS_PLAYER_SEEK` 的 `value` 不含 `ans_set_timecode_offset` 设置的偏移，直接传播放器媒体时间即可；
- 内部时钟精度取决于宿主 Qt 事件循环；对帧率要求严格时建议改用外部时间码驱动。

### 6.14 外部输入与动态文件管理规范（1.2）

面向外部控台 / 媒体播放器 / 协议网关：既不依赖 SDK 内建时钟，也允许运行期增删灯光文件。

#### 接口一览

| 接口 | 用途 | 返回 |
|---|---|---|
| `ans_playlist_insert(sdk, index, path)` | 在指定位置插入节目（越界追加） | 新索引 / `-1` |
| `ans_playlist_insert_pair(sdk, index, lighting, material, materialIndex)` | 插入节目并记录素材关联（1.3） | 新索引 / `-1` |
| `ans_playlist_add_pair(sdk, lighting, material, materialIndex)` | 追加节目并记录素材关联（1.3） | 新索引 / `-1` |
| `ans_playlist_remove(sdk, index)` | 按索引删除节目 | `0` / `-1` |
| `ans_playlist_remove_name(sdk, name)` | 按文件名删除（UTF-8，规则同 `find`） | 被删索引 / `-1` |
| `ans_input_timecode(sdk, tsUs, fps)` | 直接推送媒体时间码（微秒） | `0` 已刷新 / `1` 帧未变 / `-1` |
| `ans_input_timecode_smpte(sdk, "HH:MM:SS:FF", fps)` | 推送 SMPTE 字符串时间码 | 同上 |
| `ans_input_file_index(sdk, index)` | 按索引选定当前节目 | `0` / `-1` |
| `ans_input_file_name(sdk, name)` | 按文件名选定当前节目 | `0` / `-1` |

#### 调用规范

1. **顺序**：先用 `ans_playlist_insert` / `ans_playlist_add` 准备节目 → 用 `ans_input_file_index` / `ans_input_file_name` 选定 → 每帧调用 `ans_input_timecode`（或 SMPTE 版）。
2. **时间码基准**：`tsUs` 为**媒体时间**，不含 `ans_set_timecode_offset` 设置的偏移；`fps <= 0` 时使用文件帧率。重复推送同一帧返回 `1`，可据此跳过无意义的发送。
3. **索引稳定性**：增删后索引会重排。需要长期持有时应使用**文件名**而非索引。
4. **删除语义**：
   - 删除当前节目 → 立即停止播放、`ans_playlist_current` 变为 `-1`、传输状态回 `STOPPED`；
   - 删除当前节目之前的项 → 当前索引自动前移，正在播放的文件不受影响；
   - 在当前位置或之前插入 → 当前索引自动后移，播放不中断。
5. **录制互斥**：录制中调用 `ans_playlist_remove` / `ans_playlist_remove_name` 会返回 `-1`。
6. **线程**：与 SDK 其他接口一致，必须在创建 SDK 的同一线程调用（非线程安全）。
7. **错误处理**：失败返回 `-1`，原因通过 `ans_last_error` 获取（UTF-8）。

#### 示例

```c
ArtNetSdk* sdk = ans_create();

// 准备节目（支持中文文件名，UTF-8）
ans_playlist_insert(sdk, 0, "D:/shows/开场灯光.artrec");
ans_playlist_insert(sdk, 1, "D:/shows/主节目.artrec");

// 外部播放器选中节目
if (ans_input_file_name(sdk, "开场灯光") != 0) {
    fprintf(stderr, "选择失败: %s\n", ans_last_error(sdk));
}

// 播放器每帧/每个时间码回调: 直接推送时间码
// posUs 为播放器当前媒体时间（微秒）
ans_input_timecode(sdk, posUs, 30);
// 或使用 SMPTE：ans_input_timecode_smpte(sdk, "00:01:23:12", 30);

// 运行期热替换: 删除旧节目、追加新节目
ans_playlist_remove_name(sdk, "开场灯光");
ans_playlist_insert(sdk, ans_playlist_count(sdk), "D:/shows/替换节目.artrec");
```

### 6.15 灯光文件 ↔ 素材文件关联表（1.3 新增）

时间码报文里的 `material` / `materialIndex` 指的是**素材**（视频/媒体文件），不是灯光文件。
必须有一张「灯光文件 - 素材文件」关联表，才能把素材定位到要播放的 `.artrec`。
能力名：`material-map`。

#### 关联表格式

UTF-8 JSON，同时保存**播放列表顺序**（未关联素材的节目也会保存）：

```json
{
  "format": "LAT-MATERIAL-MAP",
  "version": 1,
  "entries": [
    { "lighting": "D:/shows/开场灯光.artrec",
      "material": "片头_showcase.mp4", "materialIndex": 2 },
    { "lighting": "D:/shows/主节目.artrec",
      "material": "主节目.mp4", "materialIndex": 3 },
    { "lighting": "D:/shows/尾声.artrec" }
  ]
}
```

| 字段 | 类型 | 必需 | 说明 |
|---|---|---|---|
| `lighting` | string | 是 | 灯光文件路径（UTF-8，可含中文） |
| `material` | string | 否* | 素材名（UTF-8，可含中文） |
| `materialIndex` | int | 否* | 素材库顺序索引 |

\* `material` / `materialIndex` 至少提供一个（与时间码报文字段一一对应）。

#### 单字符串格式

除结构体式接口外，也可用一条字符串直接添加：

```
"灯光文件|素材名"              // 无素材索引
"灯光文件|素材名|素材索引"      // 索引 >= 0
"灯光文件||素材索引"            // 仅索引
```

- 分隔符为 `|`（Windows 路径非法字符，不会与盘符 `C:` 冲突）；
- 首尾空白自动去除；字段数必须为 2 或 3；
- 索引必须是非负整数；
- `ans_playlist_add_spec(sdk, spec)` 追加并记录关联，返回新索引；
- 解析失败返回 `-1`，原因通过 `ans_last_error` 获取。

#### 接口

| 接口 | 语义 | 返回 |
|---|---|---|
| `ans_playlist_add_pair(sdk, lighting, material, materialIndex)` | 追加节目并记录素材关联 | 新索引 / `-1` |
| `ans_playlist_add_spec(sdk, "lighting\|material\|index")` | 单字符串格式追加并记录关联 | 新索引 / `-1` |
| `ans_playlist_insert_pair(sdk, index, lighting, material, materialIndex)` | 在 `index` 处插入（越界追加）并记录关联 | 新索引 / `-1` |
| `ans_playlist_set_material(sdk, index, material, materialIndex)` | 修改/重建第 `index` 项的关联 | `0` / `-1` |
| `ans_playlist_material(sdk, index, &material, &materialIndex)` | 读取关联（参数可为 `NULL`） | `0` / `-1` |
| `ans_material_map_save(sdk, path)` | 保存关联表；成功后该路径成为自动维护目标 | `0` / `-1` |
| `ans_material_map_load(sdk, path)` | 载入关联表并重建播放列表；成功后同上 | `0` / `-1` |

- 普通 `ans_playlist_add` / `ans_playlist_insert` 仍然可用，只是不携带素材关联；
- 删除节目（`ans_playlist_remove` / `ans_playlist_remove_name`）会**同步删除其关联项**；
- 一旦设置了关联表路径（`save` / `load` 成功），此后任何播放列表增删改都会**自动保存**；
  自动保存失败只写入 `ans_last_error`，不改变原调用的返回值；
- `ans_material_map_load` **不校验灯光文件是否存在**（切换/打开时才报错），便于先部署表再拷文件；
- 匹配优先级：关联表精确项（索引+名称）> 关联表素材名 > 关联表素材索引 >
  旧行为（`materialIndex` 视为播放列表索引）> 素材名匹配灯光文件名（可省略扩展名）。

#### 示例

```c
ArtNetSdk* sdk = ans_create();

// 建立关联表: 素材 → 灯光文件
ans_playlist_add_pair(sdk, "D:/shows/开场灯光.artrec", "片头_showcase.mp4", 2);
ans_playlist_add_pair(sdk, "D:/shows/主节目.artrec",   "主节目.mp4",        3);
// 或单字符串格式（等价写法）
ans_playlist_add_spec(sdk, "D:/shows/尾声.artrec|尾声.mp4|4");
ans_material_map_save(sdk, "D:/shows/show.latmap.json");   // 之后增删自动保存

// 启动监听后, 报文中的 material/materialIndex 命中关联表即自动切换节目:
ans_start_timecode_listener(sdk, ANS_TC_SOURCE_UDP, 6461, 30);

// 下次启动直接恢复整张表（含播放列表顺序）
ArtNetSdk* sdk2 = ans_create();
ans_material_map_load(sdk2, "D:/shows/show.latmap.json");
```

### 6.16 C++ 组件调用示例（1.3）

适用：直接链接组件库（`src/`）使用 Qt 信号驱动，不经过 C ABI（C 接口见 6.1–6.15）。
所有时钟均为 `QObject`，需要宿主存在 Qt 事件循环；建议用 parent 托管生命周期。

可直接运行的示例（均在 `-DBUILD_EXAMPLES=ON` 时随主工程构建，链接 `artnet_component` 静态库）：

| 示例 | 内容 |
|---|---|
| `examples/component_demo` | 时间码源：UDP 接收、第三方 8 参数信号、手动推送、素材变化 |
| `examples/playback_demo` | 录制/回放引擎 + 播放列表 + 素材关联 + 时间码联动（完整骨架） |

```bash
cmake -S . -B build -DBUILD_EXAMPLES=ON
cmake --build build --target ComponentDemo PlaybackDemo
build/bin/ComponentDemo.exe 6461 5    # [udpPort] [seconds]
build/bin/PlaybackDemo.exe 5          # [seconds]
```

`component_demo` 也可独立构建（不依赖主工程）：

```bash
cmake -S examples/component_demo -B build/component_demo -G "MinGW Makefiles"
cmake --build build/component_demo
```

#### 6.16.1 通过工厂创建时间码源

```cpp
#include "sync/SyncClockFactory.h"
#include "sync/ISyncClock.h"
#include "sync/SyncTypes.h"

ISyncClock *createClock(SyncClockType type, QObject *parent) {
    return SyncClockFactory::instance().create(type, parent);   // 调用方无需 delete
}

// 支持的类型: InternalTimer / ArtNetTimeCode / MidiMTC / TimecodeFile /
//             UdpTimeCode / ExternalTimecode
// 字符串互转: syncClockTypeToString(t) / syncClockTypeFromString("udptc")
```

#### 6.16.2 UDP 时间码接收（JSON / LATCU / SysEx）

```cpp
// player: 宿主播放器; m_links: 宿主素材关联表 (见 6.16.5)
auto *clk = createClock(SyncClockType::UdpTimeCode, this);

SyncClockConfig cfg;
cfg.clockType       = SyncClockType::UdpTimeCode;
cfg.udpTimeCodePort = 6461;   // 0 → 6461
cfg.frameRate       = 30;

// 每帧驱动: frame 为帧号, tsUs 为归一化媒体时间
connect(clk, &ISyncClock::frameTick, this,
        [](qint64 frame, qint64 tsUs) {
            player->seekToUs(tsUs);
        });

// 完整上下文 (role / timecode / material / materialIndex / ptsUs / wallMs / seq)
connect(clk, &ISyncClock::timecodeFrame, this,
        [](const TimecodeFrame &f) {
            qInfo() << f.role << f.timecode << f.material << f.materialIndex;
        });

// 素材变化 → 宿主查找关联表切换灯光文件
connect(clk, &ISyncClock::materialChanged, this,
        [this](const QString &material, int materialIndex) {
            const int link = resolveMaterial(material, materialIndex);   // 见 6.16.5
            if (link >= 0) switchShowByFile(m_links.at(link).lightFile);
        });

connect(clk, &ISyncClock::errorOccurred, this,
        [](const QString &e) { qWarning() << "timecode:" << e; });

if (!clk->start(cfg)) {
    qWarning() << "UDP 时间码端口被占用";
}
```

#### 6.16.3 第三方 8 参数信号直连（进程内）

```cpp
// 第三方组件的信号签名必须与之一致
class ThirdPartyPlayer : public QObject {
    Q_OBJECT
signals:
    void timecodeFrame(const QString &role, double frameRate, const QString &timecode,
                       const QString &material, int materialIndex,
                       qint64 ptsUs, qint64 wallMsEpoch, qint64 sequence);
};

auto *ext = new ExternalTimecodeClock(this);
SyncClockConfig ecfg;
ecfg.clockType = SyncClockType::ExternalTimecode;
ecfg.frameRate = 30;
ext->start(ecfg);

// 同线程直连
connect(player, &ThirdPartyPlayer::timecodeFrame,
        ext, &ExternalTimecodeClock::submit);

// 跨线程: 队列连接 (TimecodeFrame 已注册元类型)
connect(player, &ThirdPartyPlayer::timecodeFrame,
        ext, &ExternalTimecodeClock::submit, Qt::QueuedConnection);
```

#### 6.16.4 手动推送

```cpp
ext->pushTimecodeUs(411500000);                              // 媒体时间 (微秒)
ext->pushTimecodeFrames(12345, 30);                          // 帧号 + fps
ext->pushTimecodeSmpte("00:06:51:15", 30);                   // SMPTE 文本
ext->pushMaterial("片头_showcase.mp4", 2);                   // 仅素材 (变化才发信号)

// 8 参数完整提交 (与第三方信号等价)
ext->submit("host", 29.970, "00:06:51:15", "片头_showcase.mp4", 2,
            411729, QDateTime::currentMSecsSinceEpoch(), -1);   // seq<0 → 自动递增
```

#### 6.16.5 素材 → 灯光文件（宿主侧关联）

```cpp
struct MaterialLink { QString material; int materialIndex = -1; QString lightFile; };

// 精确项(索引+名称) > 名称 > 索引
int resolveMaterial(const QString &material, int index) const {
    for (int i = 0; i < m_links.size(); ++i) {
        const MaterialLink &l = m_links.at(i);
        if (index >= 0 && l.materialIndex == index
            && l.material.compare(material, Qt::CaseInsensitive) == 0)
            return i;
    }
    for (int i = 0; i < m_links.size(); ++i)
        if (!material.isEmpty()
            && m_links.at(i).material.compare(material, Qt::CaseInsensitive) == 0)
            return i;
    if (index >= 0)
        for (int i = 0; i < m_links.size(); ++i)
            if (m_links.at(i).materialIndex == index) return i;
    return -1;
}
```

> 使用 C SDK（`artnet_sdk`）时无需自己维护这段逻辑：关联表与自动切换已内建（见 6.15）。

#### 6.16.6 生命周期

```cpp
clk->stop();          // 关闭端口/设备, currentTimestampUs() 变 -1
delete clk;           // 或交给 parent 析构
```

- `start()` 前请先 `stop()`（重复 start 会先自动 stop）；
- 时钟的创建、start、stop 与信号处理应处于同一线程；
- 队列连接时 `TimecodeFrame` 已注册元类型，可跨线程投递。

#### 6.16.7 录制与回放（RecorderEngine + ArtRecReader）

```cpp
#include "recorder/RecorderEngine.h"
#include "fileformat/ArtRecReader.h"

// ---- 录制 ----
RecorderEngine recorder;
RecorderEngine::Config cfg;
cfg.outputFilePath = "D:/shows/开场灯光.artrec";
cfg.syncSource     = RecorderEngine::SyncSource::InternalClock;  // 或 ArtNetTimeCode / MidiMTC
cfg.universes      = { 0 };
cfg.frameRate      = 30;
cfg.maxDurationUs  = 10 * 1000 * 1000;   // 10s, 0=不限
cfg.useExternalInput = true;             // DMX 由宿主注入 (false=内置 Art-Net 接收器)

QObject::connect(&recorder, &RecorderEngine::recordingFinished,
                 [](qint64 frames, qint64 durationUs) { /* ... */ });
QObject::connect(&recorder, &RecorderEngine::errorOccurred,
                 [](const QString &e) { /* ... */ });

if (recorder.start(cfg)) {
    // 30fps 持续注入: 512 字节 DMX
    recorder.injectExternalInputFrame(0, dmx512);
    recorder.stop();   // 一录到底; stop 后 emit recordingFinished
}

// ---- 回放 ----
ArtRecReader reader;
if (reader.open("D:/shows/开场灯光.artrec")) {
    const int fps        = reader.header().frameRate ? reader.header().frameRate : 30;
    const qint64 total   = qint64(reader.header().totalFrames);

    reader.seekToFrame(frameIndex % total);          // 0 基帧序号
    QMap<int, QByteArray> universes;
    qint64 frame = 0, tsUs = 0;
    if (reader.readNextFrame(frame, tsUs, universes)) {
        // universes[0] = 512 字节 DMX, 交给 ArtNetSender / OutputManager
    }
}
```

- `RecorderEngine` 只支持开始/停止（不支持暂停），停止后统一发 `recordingFinished(frames, durationUs)`；
- `useExternalInput=true` 时首个注入帧才会开录（首帧门控）；
- `seekToFrame` 使用文件内 0 基序号；定长帧文件 O(1) 定位，变长帧首次跳转建索引；
- 回放循环可将 `frameTick` 的帧号对 `totalFrames` 取模。

#### 6.16.8 完整应用骨架（PlaybackDemo）

`examples/playback_demo` 展示了从录制到时间码联动回放的完整链路：

1. `RecorderEngine` 录制两个 `.artrec` 节目（内部时钟 + 注入 DMX）；
2. 内存播放列表 `Show { file, material, materialIndex }` 建立「灯光文件 ↔ 素材」关联；
3. `ExternalTimecodeClock` 接收第三方 8 参数信号；
4. `materialChanged` → `resolveShow()`（精确 > 名称 > 索引）→ 重新打开对应节目；
5. 每帧 `ArtRecReader::seekToFrame()` + `readNextFrame()` 取出 DMX（示例打印通道 1，实际交给 `ArtNetSender` / `OutputManager`）。

```bash
cmake -S . -B build -DBUILD_EXAMPLES=ON
cmake --build build --target PlaybackDemo
build/bin/PlaybackDemo.exe 5
```

> C SDK（`artnet_sdk`）已把上述播放列表、关联表与切换逻辑封装为 6.10 / 6.15 的接口；
> PlaybackDemo 用于需要在宿主内直接掌控回放循环的场景。

#### 6.16.9 各时间码源配置对照

```cpp
// 1) 内部定时器 (无外部同步)
cfg.clockType = SyncClockType::InternalTimer;
cfg.frameRate = 30;

// 2) Art-Net TimeCode (UDP 6454, OpCode 0x0D)
cfg.clockType = SyncClockType::ArtNetTimeCode;
cfg.artNetPort = 6454;
cfg.artNetBindAddress = "0.0.0.0";

// 3) MIDI Time Code
cfg.clockType = SyncClockType::MidiMTC;
cfg.midiInputDeviceName = "";    // 空=自动选第一个输入设备
cfg.midiInputDeviceIndex = -1;
cfg.midiInputChannel = 0;
cfg.midiWaitSignal = true;       // 启动后等待首帧, >2s 无消息视为信号中断
cfg.midiThruOutput = false;      // true=收到的 MTC 原样转发到输出端口

// 4) 时间码文件 (.tc / .lts / .srt)
cfg.clockType = SyncClockType::TimecodeFile;
cfg.mediaFilePath = "D:/shows/show.tc";
cfg.loopOnEnd = true;
cfg.timecodeFileHasRateHeader = true;

// 统一启动/停止 + 信号
auto *clk = SyncClockFactory::instance().create(cfg.clockType, this);
connect(clk, &ISyncClock::frameTick, this, [](qint64 f, qint64 tsUs) { /* 驱动 */ });
connect(clk, &ISyncClock::clockFinished, this, []() { /* 文件/信号结束 */ });
connect(clk, &ISyncClock::clockLooped, this, [](int n) { /* loopOnEnd=true 时 */ });
clk->start(cfg);
// ...
clk->stop();
```

| 时间码源 | 必填配置 | 说明 |
|---|---|---|
| `InternalTimer` | `frameRate` | 本机定时器, 适合独立录制/预览 |
| `ArtNetTimeCode` | `artNetPort` | 监听 Art-Net 0x0D 包 |
| `MidiMTC` | `midiInputDeviceName/Index`、`midiInputChannel` | 支持 quarter/full frame 与信号驱动 |
| `TimecodeFile` | `mediaFilePath` | `loopOnEnd` 控制循环, 可读 FPS 头 |
| `UdpTimeCode` | `udpTimeCodePort` | JSON / SysEx / LATCU（见 6.16.2） |
| `ExternalTimecode` | 无 | 由 `submit` / 8 参数信号推送（见 6.16.3） |
| `VideoFile` / `AudioFile` | `mediaFilePath` | 需 `ARTNET_WITH_FFMPEG`（third_party 内置） |

#### 6.16.10 黑场（Blank）

```cpp
// 方式 1: 录制/转发场景, 通过 RecorderEngine
recorder.blackoutOutputs();

// 方式 2: 直接控制输出层 (Art-Net + NPU + DMX512 全部已启动目标)
outputManager.blackout();

// 方式 3: C API
ans_blackout(sdk);
```

- 黑场作用于**整个输出层**，各协议通过抽象层独立 `blackout()` 使用自己的数据格式：Art-Net/NPU 覆盖全部目标与已配置/已输出 Universe，DMX512 所有端口同时写 0（多端口同 tick 提交）；测试 UI 的 sACN Sink 也实现同一接口；
- 仅对已启用且已启动的目标生效（`OutputManager::isRunning()` 为 false 时为空操作）；
- 黑场是"立即发送一帧全 0"，不会锁定输出；后续正常帧会覆盖，需要持续黑场请按帧重复调用或停止输出。

### 6.17 Linux 环境调用示例（1.3）

#### 6.17.1 依赖安装（Ubuntu / Debian）

```bash
sudo apt-get update
sudo apt-get install -y build-essential cmake ninja-build \
    qtbase5-dev libqt5serialport5-dev libasound2-dev
```

FFmpeg 使用仓库内置 `third_party/ffmpeg-linux-*`，**不需要**系统安装 FFmpeg。

#### 6.17.2 构建

```bash
# 一键脚本: Release 构建 + ctest
./scripts/build-linux.sh

./scripts/build-linux.sh -t Debug          # Debug
./scripts/build-linux.sh --no-tests        # 跳过测试

# 或手动
cmake -S . -B build-linux -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build-linux --parallel
```

产物目录：`build-linux/bin/`（含 `artnet_recorder`、`artnet_sdk.so`、`dmx512_sdk.so`、
`ComponentDemo`、`PlaybackDemo`，以及复制过来的 FFmpeg `.so`）。

#### 6.17.3 运行（必须设置库路径）

```bash
cd build-linux
export LD_LIBRARY_PATH="$PWD/bin:$PWD/../third_party/ffmpeg-linux-latest/lib"

./bin/ComponentDemo 6461 5     # UDP 时间码 + 第三方推送示例
./bin/PlaybackDemo 5           # 录制/回放 + 素材联动示例
```

#### 6.17.4 C++ 组件调用

Linux 与 Windows 使用同一套 C++ 代码（6.16），构建时链接 `artnet_component`：

```cmake
add_subdirectory(examples/component_demo)   # 或在根工程 -DBUILD_EXAMPLES=ON
target_link_libraries(YourApp PRIVATE artnet_component)
```

运行时只需保证 Qt 与 FFmpeg 共享库可被找到（见 6.17.3）。

#### 6.17.5 C SDK（artnet_sdk.so）

```bash
# 方式 1: 链接 .so (Linux 文件名无 lib 前缀, 用 -l: 精确指定)
gcc demo.c -o demo -I sdk/include \
    -L build-linux/bin -Wl,-rpath,'$ORIGIN' -l:artnet_sdk.so

# 方式 2: 运行时 dlopen
```

```c
#include <dlfcn.h>
void *h = dlopen("artnet_sdk.so", RTLD_NOW);
```

```c
ArtNetSdk* sdk = ans_create();
ans_start_timecode_listener(sdk, ANS_TC_SOURCE_EXTERNAL, 0, 30);
ans_submit_timecode_frame(sdk, "host", 30.0, "00:00:01:00", NULL, -1, -1, 0, 1);
```

#### 6.17.6 设备与权限

| 项目 | Linux 配置 |
|---|---|
| DMX512 串口 | `sudo usermod -aG dialout $USER`（重新登录）；设备如 `/dev/ttyUSB0` |
| MIDI 输入 | 依赖 ALSA：`libasound2-dev`；`aconnect -l` 查看端口 |
| 无桌面环境 | `QT_QPA_PLATFORM=offscreen ./bin/artnet_recorder_ui`（功能测试 UI） |
| 端口占用 | UDP 6454（Art-Net）/ 6461（时间码）需可用，或改配置端口 |

#### 6.17.7 已验证环境

- Ubuntu 24.04（WSL2）、GCC 13.3、Qt 5.15.13、CMake 3.28；
- `ctest` **20/20 通过**（排除 `TestSyncClockIntegration`，该测试在 Windows 执行 50/50 通过）；
- `ComponentDemo`、`PlaybackDemo` 均实际运行通过。

---

### 6.18 统一错误回调（1.6 新增）

```c
enum {
    ANS_ERR_GENERIC = 0,      // 一般接口错误 (参数 / 状态等)
    ANS_ERR_OUTPUT = 1,       // 输出目标失败 (Art-Net / DMX512 / sACN / NPU)
    ANS_ERR_TIMECODE = 2,     // 时间码源错误 (绑定失败 / 信号中断等)
    ANS_ERR_DMX_DEGRADED = 3, // DMX 降级通知
    ANS_ERR_FILE = 4,         // 文件错误
    ANS_ERR_DMX_PORT = 5,     // DMX512 串口参数错误
    ANS_ERR_UNIVERSE = 6,     // Universe 越界 / 非法
    ANS_ERR_UDP_ADDRESS = 7,  // UDP IP / 端口非法
    ANS_ERR_PARAMETER = 8     // 其他参数边界错误
};
typedef void (*AnsErrorCallback)(int code, const char* message, void* user);
int ans_set_error_callback(ArtNetSdk* sdk, AnsErrorCallback cb, void* user);

/* 1.7 新增: ERROR + WARNING 统一消息回调 */
enum { ANS_SEV_WARNING = 0, ANS_SEV_ERROR = 1 };
typedef void (*AnsMessageCallback)(int level, int code, const char* message, void* user);
int ans_set_message_callback(ArtNetSdk* sdk, AnsMessageCallback cb, void* user);
```

注册旧错误回调后，**同步接口失败**（返回 `-1` 的 `ans_*` 调用）与**运行期异步错误**（串口打开失败、时间码异常、DMX 降级通知）都会通过同一回调上报，同时仍写入 `ans_last_error`。1.7 的消息回调额外接收边界回退产生的 WARNING。

| code | 含义 | 典型来源 |
|---|---|---|
| `ANS_ERR_GENERIC` | 一般参数 / 状态错误 | 未启动输出就发送、未知时间码源等 |
| `ANS_ERR_OUTPUT` | 输出目标失败，消息含目标 ID 与类型 | `OutputManager::errorOccurred`（串口打不开等） |
| `ANS_ERR_TIMECODE` | 时间码源错误 | UDP 绑定失败、MTC 信号中断等 |
| `ANS_ERR_DMX_DEGRADED` | 降级通知（非致命） | 无可用串口，已切换到 Art-Net 备用端口 |
| `ANS_ERR_FILE` | 文件路径、存在性、格式或解析错误 | 节目文件不存在、关联表 JSON 解析失败 |
| `ANS_ERR_DMX_PORT` | DMX512 串口参数错误 | 串口名为空 |
| `ANS_ERR_UNIVERSE` | Universe 越界 / 非法 | DMX 绑定域越界、回放过滤项越界 |
| `ANS_ERR_UDP_ADDRESS` | UDP IP / 端口非法 | 目标 IP 为空、端口大于 65535 |
| `ANS_ERR_PARAMETER` | 其他参数边界错误 | 无合理默认值的其他非法参数 |

旧错误回调示例：

```c
static void onError(int code, const char *msg, void *user) {
    (void)user;
    fprintf(stderr, "[SDK err %d] %s\n", code, msg);
}

ans_set_error_callback(sdk, onError, NULL);
ans_add_dmx512_target(sdk, "COM99", 250000);   // 不存在的串口
ans_start_outputs(sdk);
// 回调依次收到:
//   [SDK err 1] 输出目标 1 (类型 1): DMX512 串口打开失败: COM99
//   [SDK err 3] 无可用 DMX512 串口, 已切换到 Art-Net 备用端口 8000
```

消息回调示例（1.7）：

```c
static void onMessage(int level, int code, const char *msg, void *user) {
    (void)user;
    fprintf(stderr, "[SDK %s %d] %s\n",
            level == ANS_SEV_WARNING ? "warning" : "error", code, msg);
}

ans_set_message_callback(sdk, onMessage, NULL);
ans_add_artnet_target(sdk, "999.999.1.1", 70000);
// 返回有效目标 ID，并产生两条 WARNING:
//   非法 IP 回退 255.255.255.255
//   端口回退 6454
// 不写 ans_last_error，也不触发旧 AnsErrorCallback。
```

约定：
- `message` 为 UTF-8，**仅在回调执行期间有效**，需要保存请自行复制；
- 回调在 SDK 所在线程**同步执行**，应尽快返回，不要在回调内调用 `ans_destroy`；
- 两个回调均可传 `cb=NULL` 取消注册；`user` 原样透传；
- WARNING 仅写日志并触发 `AnsMessageCallback`，不写 `ans_last_error`，也不触发旧 `AnsErrorCallback`；
- ERROR 同时触发新旧回调（已注册时），保持旧宿主行为兼容；
- 能力查询：`ans_has_capability("error-callback") == 1`、`ans_has_capability("message-callback") == 1`。

---

### 6.19 边界与降级约定

本节汇总 **1.7** 对非法输入、越界参数和硬件不足的处理约定，便于调用方判断哪些情况会返回 `-1`，哪些会回退默认值继续运行。

#### 6.19.1 总原则

1. **无合理默认值 → 硬错误**：返回 `-1`，原因写入 `ans_last_error`，并按对应 `ANS_ERR_*` 分类上报 ERROR；
2. **有合理默认值 → 回退默认**：返回成功并按默认值继续执行；自动纠正非法输入时上报 WARNING；
3. **运行期硬件不足 → 降级**：DMX512 无可用串口时走 Art-Net 备用端口（见 6.2），并以 `ANS_ERR_DMX_DEGRADED` 通知；
4. **数据长度越界 → 截断/补零**：DMX 数据统一按 512 通道处理，不作为错误。

> 自动纠正（非法非空 IPv4、端口 `>65535`、回放过滤 Universe 越界）会写日志并触发 `AnsMessageCallback(ANS_SEV_WARNING, ...)`；不写 `ans_last_error`，也不触发旧 `AnsErrorCallback`。`port<=0` 等既有默认约定保持静默。

#### 6.19.2 默认值一览

| 参数 | 触发条件 | 默认值 / 行为 |
|---|---|---|
| Art-Net 目标端口 | `port<=0`；或 `port>65535` | `<=0` 静默使用 `6454`；`>65535` 回退 `6454` 并 WARNING |
| UDP 时间码监听端口 | `ans_start_timecode_listener(UDP)` 的 `param<=0` 或 `>65535` | 回退 `6461`；仅 `>65535` 产生 WARNING |
| DMX 备用端口 | `ans_set_dmx_backup_port` 的 `port<=0` 或 `>65535` | 恢复 `8000`；仅 `>65535` 产生 WARNING |
| DMX 降级地址 | `fallbackIp=NULL/空`；或非法非空 IPv4 | `255.255.255.255`；仅非法非空值产生 WARNING |
| DMX 降级端口 | `fallbackPort<=0` 或 `>65535` | 当前备用端口（默认 `8000`）；仅 `>65535` 产生 WARNING |
| DMX512 波特率 | `baudRate<=0` | `250000` |
| MIDI 输入设备 | `ans_start_timecode_listener(MTC)` 的 `param=-1` | 自动选择第一个可用设备 |
| UDP 绑定地址 | 组件配置为空 | `0.0.0.0` |
| 回放帧率 | `fps=0` | 文件帧率；文件帧率无效时 `30` |
| 外部提交帧率 | `ans_submit_timecode_frame` 的 `frameRate<=0` | 监听配置帧率 |

#### 6.19.3 分类边界行为

| 类别 | 硬错误（返回 `-1`） | 回退 / 容错行为 |
|---|---|---|
| 文件 | 路径为空、文件不存在、`.artrec` 打不开或格式不符；关联表 JSON 解析失败 | 播放列表**不跳过**坏文件，添加即失败；`add_pair/add_spec` 同样先检查文件存在性 |
| DMX512 串口 | 串口名为空 | 无可用串口且降级开启 → Art-Net 备用端口；部分串口可用 → 未映射域丢弃，可用 `ans_dmx_degraded_universes` 查询 |
| Universe | `ans_add_dmx512_target_ex` 的 `encodedUniverse < -1` 或 `>32767` | `ans_send_dmx` 按 `0x7FFF` 掩码取 15 位；回放过滤 `NULL/count<=0` 等于不过滤；过滤项越界则忽略并 WARNING |
| DMX 数据 | `data=NULL` | `length` 钳制到 `0–512`；写出时超长截断、不足补零 |
| UDP/IP | Art-Net 目标 IP 为空；监听绑定失败（端口占用/地址不可绑定） | 非法非空目标/降级 IPv4 回退广播并 WARNING；端口 `>65535` 回退默认并 WARNING；`<=0` 按默认值静默处理 |
| 时间码 | 负时间戳；SMPTE 段数/范围非法（`hh>23`、`mm/ss>59`、`ff>=fps`） | `fps=0` 用文件帧率；UDP 非法报文静默丢弃；UDP 2 秒无新包按信号中断处理 |

#### 6.19.4 调用方建议

- 关键参数（IP、Universe、文件路径）仍应在调用前自行校验，不要把自动回退当作正常配置流程；
- 启动类接口后检查 `ans_dmx_output_mode()` / `ans_dmx_port_status()`，确认是否发生降级或部分串口未开；
- 只需接收硬错误时注册 `ans_set_error_callback`；还需感知自动回退与忽略非法项时，同时注册 `ans_set_message_callback`；
- 播放列表/关联表加载失败时先读取 `ans_last_error`，不要假设坏项会被自动跳过。

---

### 6.20 直接读取文件帧（1.8 新增）

#### `ans_read_frames`

```c
int ans_read_frames(ArtNetSdk* sdk, long long startFrame, int count,
                    AnsFrameInfo* infos, int infoCapacity,
                    unsigned char* data, int dataCapacity,
                    int* outDataLength);
```

在已打开的录制文件上直接读取帧数据，**不触发任何输出**，`ans_frames_sent` 不变。

| 参数 | 说明 |
|---|---|
| `startFrame` | 起始帧号（0 基）；`-1` 表示末帧 |
| `count` | 请求帧数；`1` 即读一帧，`N` 即读 N 帧 |
| `infos` | 可为 `NULL`；非 `NULL` 时容量 `infoCapacity` 必须覆盖实际读取帧数 |
| `data` | 调用方缓冲区；按帧依次存放 `[AnsEndpointHeader × endpointCount + 数据]` |
| `outDataLength` | 成功时输出实际写入字节数；查询或容量不足时输出完整所需字节数 |

返回值：实际读取的有效帧数；`0` 表示越界/无数据；`-1` 表示失败（原因见 `ans_last_error`）。

行为约定（1.9 明确容量边界）：

- 读一帧返回一帧，读 N 帧返回 N 帧；文件尾不足 N 帧或存在损坏帧时返回实际有效帧数；
- `infos` 与 `data` 均按帧顺序排列，批量数据按 `infos[i].dataLength` 逐帧切分；
- `data == NULL` 或 `dataCapacity <= 0` 时为两阶段查询：回填可用的 `infos` 与 `outDataLength`（完整所需总字节数），用于分配缓冲区；
- `infos != NULL` 且 `infoCapacity` 不足时返回 `-1`，`outDataLength` 仍返回完整所需数据字节数；
- `dataCapacity` 不足时返回 `-1`，**不写部分帧**，`outDataLength` 返回完整所需容量；
- 所需总字节数超过 `INT_MAX` 时返回 `-1`，`outDataLength=0`，禁止截断；容量错误使用 `ANS_ERR_PARAMETER`；
- 未打开文件或格式不支持返回 `-1`，错误码 `ANS_ERR_FILE`。

两阶段示例：

```c
AnsFrameInfo info;
int need = 0;
int n = ans_read_frames(sdk, -1, 1, &info, 1, NULL, 0, &need);   /* 查询末帧所需字节 */
unsigned char *buf = (unsigned char*)malloc(need);
n = ans_read_frames(sdk, -1, 1, &info, 1, buf, need, &need);     /* 读取末帧 */
/* 从第 10 帧起读 5 帧 */
AnsFrameInfo infos[5];
int total = 0;
ans_read_frames(sdk, 10, 5, infos, 5, NULL, 0, &total);
```

---

## 7. 时间码换算规则

### 7.1 帧率取值

| 传入 `fps` | 实际帧率 | 名义帧数/秒 |
|---|---|---|
| `0` | 文件帧率（读文件头） | 同文件 |
| `24` | 24 | 24 |
| `25` | 25 | 25 |
| `2997` | 29.97 | 30 |
| `30` | 30 | 30 |
| `5994` | 59.94 | 60 |
| `60` | 60 | 60 |

### 7.2 帧号计算

```
frame = round((时间码 - 偏移) × 帧率 / 1,000,000)
```

例：偏移 `3600s`，时间码 `01:00:05:00 @25fps`，则
`rel = 5s`，`frame = 5 × 25 = 125`。

### 7.3 丢帧（Drop-Frame）

仅当字符串使用 `;` 且帧率为 29.97/59.94 时生效：

```
frameNumber = nominalFps × (3600×hh + 60×mm + ss) + ff
              - dropPerMin × (totalMinutes - totalMinutes / 10)
```

`nominalFps` 为 30（29.97）或 60（59.94），`dropPerMin` 为 2 或 4。
时间戳按 `frameNumber × 1001 / (nominalFps × 1000)` 秒换算。

### 7.4 边界与返回值

| 情况 | 返回 |
|---|---|
| 早于偏移起点（`rel < 0`） | `1`，不输出 |
| 与当前帧相同 | `1`，不输出 |
| 时间码超出文件末尾 | 钳制到最后一帧后输出，返回 `0`（若已是当前帧则 `1`） |
| 参数非法 / 未打开文件 / 定位失败 | `-1`，读取 `ans_last_error` |

---

## 8. 典型工作流

### 8.1 宿主推送时间码（跨语言、最常见）

```
ans_create
  → ans_add_artnet_target / ans_add_dmx512_target
  → ans_start_outputs
  → ans_open_recording
  → ans_set_timecode_offset
  → 循环: 收到外部时间码 → ans_set_timecode_string / ans_set_timecode_frame
  → ans_destroy
```

宿主可以是任何语言（C/C++/C#/Python 等），只要按 C ABI 调用；SDK 不要求事件循环。

### 8.2 DLL 自行监听（纯 Qt 宿主）

```
ans_create → 配置输出 → ans_start_outputs → ans_open_recording
  → ans_set_timecode_offset
  → ans_start_timecode_listener(ANS_TC_SOURCE_ARTNET, 6454, 0)
  → 宿主保持 Qt 事件循环
  → ans_destroy
```

### 8.3 录制素材

```
ans_create
  → ans_start_recording(path, fps, universes, n)
  → 循环: ans_record_frame(tsUs, universes, data, lens, n)
  → ans_stop_recording
  → ans_destroy
```

### 8.4 边录边转发

同一实例可同时录制与输出：录制接口只写文件，输出接口只走协议，互不阻塞。
若需要"输入 → 录制 + 输出"，宿主收到数据后分别调用 `ans_record_frame` 与 `ans_send_dmx`。

---

## 9. 性能与实时性

| 项目 | 参考值 / 说明 |
|---|---|
| Art-Net 发送 | 每 Universe 一个 UDP 数据报（530 字节），单播；单帧调用为微秒级 |
| 输出刷新率 | 常用 25/30/40 fps；回放按时间码驱动，无内部定时器 |
| DMX512 串口 | 250000 bps / 513 字节 ≈ 22.6 ms/帧；同一串口多 Universe 需串行排队 |
| 回放定位 | 每次时间码跳变执行一次文件 seek + 读取（毫秒级以内） |
| 时间码监听 | Art-Net TC / MTC 事件驱动；2 秒无包判定超时（仅记录错误文本） |

建议：

- 时间码按外部源的实际速率送入即可（LTC/MTC 通常每帧或每两帧一次），重复帧由 SDK 自动忽略；
- 多 Universe 输出到同一 DMX512 串口时，控制总帧率 ≤ 40 fps（每帧 1 Universe）以免排队；
- 高频调用时避免在同一线程做耗时操作，保证 UDP 发送及时。

---

## 10. .artrec 文件格式

SDK 录制/回放使用项目自有的二进制格式，结构如下（小端序，`#pragma pack(1)`）：

### 10.1 文件头（64 字节）

| 偏移 | 类型 | 字段 | 说明 |
|---|---|---|---|
| 0 | char[8] | magic | `"ARTREC\0\0"` |
| 8 | uint16 | version | 格式版本，当前 `0x0100` |
| 10 | uint16 | frameRate | 24 / 25 / 2997 / 30 / 60 |
| 12 | uint8 | timeCodeType | 时间码类型 |
| 13 | uint8 | timeCodeFormat | SMPTE 格式 |
| 14 | uint16 | universeCount | Universe 数量 |
| 16 | uint32 | totalFrames | 总帧数（收尾时回写） |
| 20 | uint64 | totalDurationUs | 总时长（微秒） |
| 28 | uint64 | createTimestamp | 创建时间（Unix 毫秒） |
| 36 | uint32 | mediaFileOffset | 关联媒体文件名偏移 |
| 40 | uint32 | mediaFileLen | 关联媒体文件名长度 |
| 44 | uint8[20] | reserved | 保留 |

### 10.2 Universe 映射表

每个条目 4 字节：`net`(u8) / `subNet`(u8) / `universe`(u8) / `channelCount`(u8)。
`channelCount = 0` 表示 512 通道。

### 10.3 帧记录

每帧：

```
FrameRecordHeader (15B)
  uint32 frameIndex
  uint64 timestampUs
  uint8  flags        (0x01 数据变化 / 0x02 含 RDM / 0x04 时间码丢失)
  uint16 blockCount
UniverseDataBlockHeader (4B) × blockCount
  uint8  universeIndex   (映射表下标)
  uint8  dataType        (0=DMX, 1=RDM, 2=ArtNet 原始包, 3=DMX 增量)
  uint16 dataLength
  uint8[dataLength] data
```

SDK 录制的帧均为 `dataType = 0`、每个 Universe 512 字节。

---

## 11. 错误排查

| 现象 | 可能原因 | 处理 |
|---|---|---|
| `LoadLibrary` 失败 | 缺少依赖 DLL | 检查 `artnet_sdk.dll` 同目录下 Qt/MinGW 运行库 |
| `ans_create` 返回 NULL | 内存不足 | 检查系统资源 |
| `ans_add_artnet_target` 返回 -1 | IP 为空 | 传有效 IPv4 字符串 |
| `ans_start_outputs` 返回 -1 | 串口被占用/不存在，且降级已关闭或 Art-Net 回退启动失败 | 确认端口名；开启 `ans_set_dmx_degrade` 或读取 `ans_last_error` |
| 运行中新增目标无输出 | 目标只在 start 时注册 | 先 `ans_stop_outputs`，再 `ans_start_outputs` |
| 调用 `ans_send_dmx` 无输出 | 未启动输出 | 先 `ans_start_outputs` |
| `ans_open_recording` 返回 -1 | 文件不存在/格式不符 | 确认是 `.artrec`，用 `ans_playback_info` 验证 |
| 时间码无反应（返回 1） | 早于偏移起点或重复帧 | 检查 `ans_set_timecode_offset`，或时间码未变化 |
| 时间码无反应（返回 -1） | 未打开文件 | 先 `ans_open_recording` |
| 帧号对不上 | 偏移缺省、fps 不符 | 设置偏移；确认使用 2997/5994 而非 29/59 |
| 监听启动 -1 | 无 Qt 事件循环 / 端口占用 / 输出未启动 | 检查三项前置条件 |
| 监听收不到 | TC 未发到对应端口 | 抓包确认 `udp.port == 监听端口` |
| 采集到异常包 | 网络中存在其它 Art-Net 源 | 用抓包过滤发送方 IP |
| 时间码到了但节目不切换 | 素材未建立关联表 | 用 `ans_playlist_add_pair` / `ans_material_map_load` 建立关联（6.15） |
| 打包后别的机器打不开 | 缺 Qt/MinGW 运行库 | 用 `windeployqt artnet_sdk.dll` 补齐 |

调试建议：

1. 先运行 `ans_selftest()`，`0` 表示 SDK 本身与网络栈正常；
2. 用 Wireshark 过滤 `udp.port == 6454` 验证 ArtDmx 包（长度 530，OpCode `0x5000`）；
3. 用 `ans_packets_sent` / `ans_frames_sent` / `ans_current_frame` 判断链路卡在哪一环。

---

## 12. 版本与兼容性

| 项目 | 说明 |
|---|---|
| SDK 版本 | 1.9.0 |
| 导出符号 | 94 个 `ans_*` 函数，C 调用约定 |
| 头文件 | `sdk/include/ArtNetSdk.h`（`extern "C"`，C/C++ 通用） |
| Qt 依赖 | 5.15.2；宿主若自带 Qt，需主版本一致 |
| 平台 | Windows x64 / Linux x86_64 |
| 文件格式 | 磁盘头版本继续为 `0x0201`，本轮实现修复不改变二进制布局 |
| 二进制兼容 | 在 1.x 内保持已有函数签名；新增函数只追加。1.9.0 明确修正 `ans_read_frames` 容量不足行为，不再返回部分帧 |

### 12.1 1.9.0 变更记录

| 类别 | 已完成修改 |
|---|---|
| P0 文件读取 | 修复包装读取器快速定位转发、时间码二分实际帧数、损坏帧跳过继续、SDK sACN 原始包解码及空指针/容量安全 |
| 兼容性与帧对齐 | v1 跨格式写出固定使用 v1 版本号；已配置但尚无数据的 Universe 在录制时写入 512 通道全零块，保持回放与索引对齐 |
| 独立黑场 | `IProtocolSink::blackout()` 下沉到各协议；覆盖 Art-Net、NPU、sACN Sink、单/多 DMX512 串口及对应目标/Universe |
| P1 索引与打开 | 索引条目数/字节数做 `int` 容量检查，偏移限定帧区；AFRM 改为最多 16 项等距抽样，顺序扫描增加容量保护 |
| P1 写入与收尾 | 校验端点、域表、媒体名、DMX 数据、原始包、块数、单帧负载与帧索引容量；空文件不写索引标志；文件头回填后执行磁盘同步 |
| P1 读取 | 校验文件头及逐帧 SMPTE、媒体偏移/长度、块数/总长、DMX 端点与长度；同帧重复端点保留最后一个 |
| SDK 容量语义 | `ans_read_frames` 容量不足不再返回部分帧；完整所需长度用 64 位累计，超过 `int` 上限明确失败 |
| 回归测试 | Windows CTest **21/21**、集成测试 **50/50**、SDK 自检 **50/50**、时间码监听 **5/5**；Linux CTest **20/20**（按既有规则排除集成测试） |

完整实现边界及 P2 遗留项见 `docs/文件格式抽象方案.md` 第 19 节。

自检与示例：

- 自检：`build\bin\artnet_sdk_test.exe`（动态加载 + `ans_selftest`）
- 时间码监听：`build\bin\artnet_sdk_tc_test.exe`
- 示例工程：`examples\sdk_demo`（源码与分发包）

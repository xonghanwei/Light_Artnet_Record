# ArtNetSdk 1.7.0 发布说明

**发布日期**：2026-11-28  
**适用平台**：Windows x64 / Linux x86_64  
**产物**：`artnet_sdk.dll` / `artnet_sdk.so`  
**接口形式**：C ABI，共 89 个 `ans_*` 导出函数

## 版本概述

ArtNetSdk 1.7.0 重点完善接口边界检查与错误上报能力。

本版本新增带严重级别的统一消息回调，在保持旧错误回调兼容的同时，允许宿主接收 WARNING 消息。对于存在合理默认值的非法输入，SDK 自动回退并发出警告；对于无法安全推断默认值的输入，返回 `-1` 并按错误分类上报。

## 新增功能

### 1. 统一消息回调

新增接口：

```c
enum { ANS_SEV_WARNING = 0, ANS_SEV_ERROR = 1 };

typedef void (*AnsMessageCallback)(
    int level, int code, const char* message, void* user);

int ans_set_message_callback(
    ArtNetSdk* sdk, AnsMessageCallback cb, void* user);
```

消息回调同时接收 ERROR 和 WARNING：

- **ERROR**：写入 `ans_last_error`，触发旧 `AnsErrorCallback`；注册新消息回调时也会收到。
- **WARNING**：写入运行日志并触发 `AnsMessageCallback`，不写 `ans_last_error`，不触发旧 `AnsErrorCallback`。
- `message` 使用 UTF-8 编码，仅在回调执行期间有效；需要保存时应由宿主复制。
- 回调在 SDK 所在线程同步执行，应尽快返回，不要在回调内调用 `ans_destroy`。
- 传入 `cb=NULL` 可取消注册。

新增能力查询：

```c
ans_has_capability("message-callback");  // 1.7.0 返回 1
```

### 2. 错误分类扩展

在原有 `ANS_ERR_GENERIC`、`ANS_ERR_OUTPUT`、`ANS_ERR_TIMECODE` 和 `ANS_ERR_DMX_DEGRADED` 基础上，新增：

| 错误码 | 值 | 说明 |
|---|---:|---|
| `ANS_ERR_FILE` | 4 | 文件路径为空、文件不存在、无法打开或解析失败 |
| `ANS_ERR_DMX_PORT` | 5 | DMX512 串口参数错误 |
| `ANS_ERR_UNIVERSE` | 6 | Universe 越界或非法 |
| `ANS_ERR_UDP_ADDRESS` | 7 | UDP IP 地址或端口非法 |
| `ANS_ERR_PARAMETER` | 8 | 其他参数边界错误 |

节目播放列表、录制文件和素材关联表相关文件错误现统一使用 `ANS_ERR_FILE`，便于宿主分类处理。

## 边界检查与自动回退

| 输入场景 | 1.7.0 行为 | 上报方式 |
|---|---|---|
| Art-Net 目标 IP 为空 | 返回 `-1` | `ANS_ERR_UDP_ADDRESS` ERROR |
| Art-Net 目标 IP 为非法非空 IPv4 | 回退 `255.255.255.255`，继续添加目标 | WARNING |
| DMX 降级地址为非法非空 IPv4 | 回退 `255.255.255.255` | WARNING |
| Art-Net 目标端口 `>65535` | 回退 `6454` | WARNING |
| Art-Net 时间码监听端口 `>65535` | 回退 `6454` | WARNING |
| UDP 时间码监听端口 `>65535` | 回退 `6461` | WARNING |
| DMX 备用端口 `>65535` | 回退 `8000` | WARNING |
| DMX 降级端口 `>65535` | 回退当前备用端口，默认 `8000` | WARNING |
| 上述端口 `<=0` | 按既有约定使用默认值 | 静默，不产生 WARNING |
| DMX512 串口名为空 | 返回 `-1` | `ANS_ERR_DMX_PORT` ERROR |
| DMX512 绑定 Universe `<-1` 或 `>32767` | 返回 `-1` | `ANS_ERR_UNIVERSE` ERROR |
| 回放过滤列表包含越界 Universe | 忽略非法项，保留合法项 | `ANS_ERR_UNIVERSE` WARNING |
| 文件路径为空、文件不存在或解析失败 | 返回 `-1` | `ANS_ERR_FILE` ERROR |

`ans_send_dmx` 热路径保持原有行为，不增加逐帧 WARNING，避免高频日志和回调影响输出实时性。

## 兼容性说明

- 已有函数签名保持不变，新接口以追加导出方式加入。
- 旧宿主无需修改即可继续使用 `ans_set_error_callback` 和 `ans_last_error`。
- 旧 `AnsErrorCallback` 不接收 WARNING；需要感知自动回退或非法项被忽略时，应注册 `ans_set_message_callback`。
- 未注册新消息回调时，WARNING 仅体现在运行日志中。
- `ANS_ERR_DMX_DEGRADED` 保持原有通知链路，不改变现有 DMX 降级处理逻辑。

## 升级建议

1. 更新 SDK 头文件和对应平台的动态库。
2. 现有宿主可不修改代码，直接保持原有错误处理方式。
3. 需要完整掌握边界回退情况时，注册消息回调：

```c
#include <stdio.h>
#include "ArtNetSdk.h"

static void on_message(int level, int code, const char* message, void* user)
{
    (void)user;
    fprintf(stderr, "[ArtNetSdk][level=%d][code=%d] %s\n",
            level, code, message);
}

/* sdk 创建完成后调用 */
ans_set_message_callback(sdk, on_message, NULL);
```

4. 不建议将自动回退作为正常配置流程。IP、端口、Universe 和文件路径仍应在宿主侧进行必要校验。

## 验证结果

- Windows 全量构建成功，CTest **18/18 通过**。
- Linux（Ubuntu 24.04 / WSL）全量构建成功，CTest **18/18 通过**。
- `TestTransport`：**15/15 通过**，覆盖 ERROR/WARNING 回调、文件分类、IP/端口回退、DMX 串口与 Universe 边界。
- SDK 动态加载与自检：**42/42 通过**。

双平台测试均按项目既有配置排除 `TestSyncClockIntegration`。

## 相关文档

- `sdk/include/ArtNetSdk.h`：接口、错误码和回调类型定义。
- `sdk/API使用文档.md`：完整 API 与边界行为说明，见 6.18、6.19。
- `sdk/API使用文档.html`：可通过浏览器阅读的 API 文档。

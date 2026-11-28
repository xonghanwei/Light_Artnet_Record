# ArtNet/DMX512 录制器开发文档

> **版本**: v1.2  
> **更新**: 2026-11-12  
> **变更**: v1.1 新增边录边转发 (ArtNet/DMX512 输出)  
>          v1.2 新增协议抽象层 (IProtocolSource/IProtocolSink), 支持 NPU/DMX512 输入,  
>               统一 LightFrame 数据结构, ProtocolFactory 统一工厂

---

## 1. 项目概述

### 1.1 项目目标
开发一个命令行灯光录制工具:
- 基于**时间码同步**录制 DMX 数据帧
- 支持**多种输入协议**: ArtNet / MA NPU (Ma-Net2) / DMX512 串口
- 支持**边录边转发**: 录制同时把 DMX 数据输出到 ArtNet / DMX512 / NPU 设备
- 录制格式自定义 (.artrec), 类 MP4 容器结构

### 1.2 应用场景
- 灯光秀录制与回放
- 现场演出备份 (录制同时继续驱动灯光)
- 多协议桥接 (ArtNet ↔ NPU ↔ DMX512)
- 灯光节目预编

### 1.3 技术栈

| 组件 | 版本 | 说明 |
|------|------|------|
| C++ | 17 | 语言标准 |
| Qt | 5.15+ | Core + Network + SerialPort |
| FFmpeg | 7.x/8.x | 视频解码提取时间戳 |
| CMake | 3.16+ | 构建系统 |

### 1.4 目录结构

```
Light_Artnet_Record/
├── CMakeLists.txt
├── README.md
├── docs/
│   └── ArtNet录制器开发文档.md
├── src/
│   ├── CMakeLists.txt
│   ├── main.cpp
│   ├── core/                    # 通用
│   │   ├── Common.h             # ArtNet/DMX常量, 帧结构, 时间码
│   │   └── Logger.h/.cpp        # 日志系统
│   ├── protocol/                # ★ 协议抽象层 (v1.2)
│   │   ├── ProtocolTypes.h      # LightFrame, ProtocolType, ConnectionParams, NPU协议定义
│   │   ├── IProtocolSource.h    # ★ 接收抽象接口 (纯虚)
│   │   ├── IProtocolSink.h      # ★ 输出抽象接口 (纯虚)
│   │   ├── ProtocolFactory.h/.cpp # ★ 统一工厂
│   │   ├── sources/
│   │   │   ├── ArtNetSource.h/.cpp  # 包装 ArtNetReceiver
│   │   │   ├── NpuSource.h/.cpp     # MA NPU (Ma-Net2) 协议接收
│   │   │   └── Dmx512Source.h/.cpp  # DMX512 串口被动接收
│   │   └── sinks/
│   │       ├── ArtNetSink.h/.cpp    # 包装 ArtNetSender
│   │       ├── NpuSink.h/.cpp       # MA NPU 协议输出
│   │       └── Dmx512Sink.h/.cpp    # 包装 Dmx512Sender
│   ├── network/                  # 底层 ArtNet 组件
│   │   └── ArtNetReceiver.h/.cpp
│   ├── output/                   # 底层输出组件 (v1.1)
│   │   ├── ArtNetSender.h/.cpp
│   │   ├── Dmx512Sender.h/.cpp
│   │   └── OutputManager.h/.cpp  # 便捷的 fan-out 包装
│   ├── media/
│   │   └── FFmpegDecoder.h/.cpp
│   ├── recorder/
│   │   └── RecorderEngine.h/.cpp
│   └── fileformat/
│       ├── ArtRecTypes.h
│       ├── ArtRecWriter.h/.cpp
│       └── ArtRecReader.h/.cpp
└── third_party/
    ├── ffmpeg/                   # 用户提供
    └── cmake/FindFFmpeg.cmake
```

---

## 2. 协议抽象层设计 (v1.2 核心)

### 2.1 设计动机

不同灯光协议 (ArtNet / NPU / DMX512 / sACN) 最终携带的都是"512 字节 DMX 通道数据 + Universe 编号 + 时间戳"。
以前每个协议写一套独立的接收/发送代码 → **重复、难扩展**。

**核心决策**: 把协议处理分成两层:

```
┌────────────────────────────────────────────────┐
│           应用层 (RecorderEngine, Player)       │
│   只操作 LightFrame, 不知道底层是什么协议        │
└─────────────────┬──────────────────────────────┘
                  │ LightFrame (协议无关)
┌─────────────────▼──────────────────────────────┐
│       协议抽象层 (IProtocolSource / Sink)       │
│   统一接口, 屏蔽各协议的帧头/端口/CRC 差异      │
└──────┬──────────┬──────────┬──────────┬───────┘
       │          │          │          │
   ArtNetSource NpuSource  Dmx512Source   ...
   ArtNetSink   NpuSink   Dmx512Sink      ...
```

### 2.2 LightFrame — 协议无关数据帧

任何协议 Source 解析后输出 LightFrame, Sink 接收 LightFrame 后组装成协议包。

```cpp
struct LightFrame {
    ProtocolType sourceProtocol;  // 来自哪个协议
    quint16 universe;             // 编码后的 Universe (ArtNet 兼容)
    quint8  universeRaw;          // 协议原始 Universe 号 (NPU 0-255)
    QByteArray dmxData;           // DMX 通道数据, 最多 512 字节
    qint64  timestampUs;          // 接收时间戳 (微秒)
    quint32 sequence;             // 协议原始序列号
    bool    hasRdm;               // 是否含 RDM 数据
    QByteArray rdmPayload;
};
```

### 2.3 IProtocolSource — 接收接口

```cpp
class IProtocolSource : public QObject {
    Q_OBJECT
public:
    virtual ProtocolType protocolType() const = 0;
    virtual bool start(const ConnectionParams &params) = 0;
    virtual void stop() = 0;
    virtual bool isRunning() const = 0;
    virtual void setFilterUniverses(const QList<quint16> &u) = 0;
    virtual quint64 framesReceived() const = 0;
    
signals:
    void frameReceived(const LightFrame &frame);  // ★ 唯一数据出口
    void statusChanged(const QString &status);
    void errorOccurred(const QString &error);
};
```

**职责边界**: Source 负责解析协议帧头/长度/校验, 输出填充好的 LightFrame。
**上层 (RecorderEngine) 不接触任何协议细节**。

### 2.4 IProtocolSink — 输出接口

```cpp
class IProtocolSink {  // 纯接口, 不继承 QObject
public:
    virtual ProtocolType protocolType() const = 0;
    virtual bool start(const ConnectionParams &params) = 0;
    virtual void stop() = 0;
    virtual bool isRunning() const = 0;
    virtual bool sendFrame(const LightFrame &frame) = 0;
    virtual quint64 framesSent() const = 0;
};
```

**Sink 内部**负责组装协议帧头、填充 DMX 数据、发包。上层统一调 `sendFrame(LightFrame)`。

### 2.5 ProtocolFactory — 统一工厂

```cpp
// 按枚举创建
auto *source = ProtocolFactory::createSource(ProtocolType::ArtNet);
auto *sink   = ProtocolFactory::createSink(ProtocolType::Npu);

// 按名称创建 (支持 "artnet", "npu", "dmx512")
auto *source = ProtocolFactory::createSource("npu");
```

### 2.6 Source / Sink 实现清单

| 协议 | Source 类 | Sink 类 | 底层组件 | 传输 |
|------|-----------|---------|---------|------|
| ArtNet | ArtNetSource | ArtNetSink | ArtNetReceiver / ArtNetSender | UDP 6454 |
| MA-Net2 (真实) | MaNet2Source | NpuSink | QUdpSocket (组播 236.4.0.x) | UDP 组播 29998/29999 |
| NPU (简化, 兼容) | NpuSource | NpuSink | QUdpSocket (自实现) | UDP 9999 |
| DMX512 | Dmx512Source | Dmx512Sink | QSerialPort / Dmx512Sender | RS-485 / COM |

### 2.7 ConnectionParams — 统一连接参数

```cpp
struct ConnectionParams {
    ProtocolType protocol;
    
    // 网络协议 (ArtNet/NPU/sACN)
    QString localBindAddress = "0.0.0.0";
    quint16 localPort = 0;       // Source: 接收端口; Sink: 本地绑定
    QString remoteAddress;       // Sink: 目标 IP
    quint16 remotePort = 0;      // Sink: 目标端口
    
    // 串口协议 (DMX512)
    QString serialPortName;      // "COM3" / "/dev/ttyUSB0"
    qint32  serialBaudRate = 250000;
    
    // Universe 过滤 (空=全部)
    QList<quint16> filterUniverses;
};
```

---

## 3. 各协议规范

### 3.1 ArtNet (UDP 6454)

见原开发文档 §2.1。保持不变。

### 3.2 MA-Net2 (grandMA2 网络协议, UDP 组播 29998/29999)

> v1.3 重写, v1.4 校准: 本节基于两份真实抓包 (grandMA2 onPC 192.168.1.25 + NPU2 192.168.1.98):
> **cap.pcapng** (60s, 黑场, 含配对/建会话阶段报文) 与 **cap2.pcapng** (稳态运行, universe 0/1 有推子动作)。
> 旧版描述的"单播 9999 + 0x7000 magic + 32B 头"社区假设格式**已作废**——
> 实测控台对该格式宣告 0 回应。`NpuSource` (UDP 9999 简化格式) 仅保留给旧数据兼容,
> `ProtocolFactory::createSource(ProtocolType::Npu)` 现返回 `MaNet2Source` (真实协议)。

**传输**: 全部为 UDP **组播**, 控台与 NPU 都只发不收单播:

| 通道 | 组播组 | 端口 | 内容 |
|------|--------|------|------|
| 会话/设备管理 | 236.4.0.0 | 29998 | Presence/SessionInfo (稳态) + Join/SessionAdd/Patch (建会话阶段) |
| 同步/压缩 | 236.4.0.2 | 29999 | 0x0090/0x0091 纯头同步 + 0xC097/0x4098 zlib 压缩大块 (body 起 `78 01`, 本实现不解析) |
| 组状态 | 236.4.0.3 | 29999 | 0x00D2 纯头包 |
| **DMX 数据** | **236.4.0.4 ~ 236.4.0.7** | 29999 | 0x0092 数据块 (仅这 4 组承载) |

**统一 48 字节包头** (数值字段小端、IP 字段网络序, `MaNet2::parseHeader`):

```
偏移  长度  字段
0     4     senderIp   发送者 IPv4 (网络字节序, c0 a8 01 62 = 192.168.1.98; 其余数值字段小端)
4     1     role       0x01=控台 0x02=NPU
6     2     flags      控台 0x8008 / NPU 0x8000
8     2     seq        序号 (0x0092 包中观测 = body 长度, 即整包长 - 48)
10    2     group      0x0204=控台会话 0x0102=NPU会话 0x0101=NPU广播
12    2     msgType    报文类型 (下表)
14    2     subType    0x2400/0x2410/0x2411
16    4     timestamp  发送者时基 (µs 截断)
28    4     consoleIp  所属控台 IP (广播变体 = 255.255.255.255)
36    4     flag36     0xC1=控台 0xA1=NPU
```

**会话通道报文类型**:

| msgType | 长度 | 方向 | 含义 |
|---------|------|------|------|
| 0x0080 Presence | 224 | 双方 | 设备登记: 偏移 0x44/0x45 = u8 名称长(0x1f) + 31B 设备名; 0x64 = 6B MAC + 4B selfIp |
| 0x0082 JoinDevice | 60 | 双方 | 加入会话: NPU 发 cmd 0x0f (头28=控台IP) / 控台回 ACK cmd 0x02 (seq 回显); 偏移 48=目标IP, 52=u32 cmd |
| 0x0085/0x0086 | 120 | 控台→组 | 设备加入/移出 Session: 52 = u16 长 + show 名, 尾部 8B = 目标设备 IP(4)+角色(4) |
| 0x008B PatchTable | 561/1457 | 控台→组 | Universe 补丁表 |
| 0x008C SessionInfo | 104 | 控台→组 | 会话心跳 (~0.5s): 48 = 控台 IP, 52 = u16 **大端** 名称长 + show 名 |
| 0x3F80/0x3F82/0x3F88 | 224/60/48 | NPU→广播 | Presence/Join/Ping 的发现广播变体 (consoleIp=255.255.255.255) |

> 稳态抓包 (cap2) 中 29998 仅出现 0x0080/0x008C; 0x0082/0x0085/0x0086/0x008B 与广播变体
> 出现于配对/建会话阶段的 cap 抓包 (均为真实 MA-Net2 报文, 头字段完全自洽)。

**数据通道 0x0092** (v1.4 校准定论): 载荷 = `u16 bodyLen` + 10B 前导 + N × **TLV 块**
`[u16 L][u8 type=0x01][u8 sub][数据 L-2B]`, 块总长 `2+L`, 控台包精确闭合。
此前误认为"块 id"的 138/143/144/145/160/404 实为 **TLV 长度前缀 L**
(旧解析"搜索下一个 01 ff 定界"会把 DMX 数据误切成假块)。

- **前导 byte[7] (包偏移 55) = universe 序号 0~7**, 每包单 universe:
  `.0.4→uni0/1, .0.5→uni2/3, .0.6→uni4/5, .0.7→uni6/7` (每组交替承载 2 个 universe)。
  实现: `universe = universeBase + byte[7]` (不再按组播组序号推算)。
- sub 观测值: 黑场 universe 恒 `0xFF` (块 L=138, 数据 136B = 8×17B 条目 `[0xff][16B 全0]`);
  活跃 universe (cap2 的 uni0/1/7) 出现 `E0/F0/F8/0F/07/80` 等, 块长 141~586 变长,
  数据含 `ffffff00` 等 4 字节周期模式 —— **块内通道值布局尚未完全解码**,
  当前实现顺序拼接 type=01 块数据截 512B 输出 (临时)。
- NPU(.98) 也向 `.0.4/.0.7` 发 0x0092, 但其流编码不同且 TLV 不闭合:
  `MaNet2Source` 仅接受 **role=控台 (0x01)** 的 DMX 包。
- 124B 小包 (body=76, 前 64B=0x55, 无 TLV 块, ~35 包/s/组) 为状态/同步类, 忽略。

**NPU 登记** (`MaNet2Source::sendAnnounce`, 1s 周期): 构造 224B Presence 发到
236.4.0.0:29998 (广播变体 0x3F80 + 会话变体 0x0080)。构造方式为**真实 NPU (.98) 抓包模板 +
身份字段补丁** (senderIp/consoleIp/selfIp 网络序、seq、ts、名称 68=0x1f 定长字段、MAC@100、
EUI-64@128), 能力/版本块 (40/44、0xb4~0xcb) 与真实 NPU 逐字节一致——早期手工拼装因
IP 小端写入 + 广播变体名称错位 + 能力块全 0 导致控台忽略模拟 NPU。
`TestMaNet2::test_buildPresence_matchesRealNpu` 断言同身份字段构造包与抓包样本**全 224B 一致**。

**NPU 加入会话握手** (`MaNet2::buildJoin` + `buildPing`, 发现控台后随 Presence **每轮持续发送**, 入会话即停):
真实 NPU 配对阶段除 Presence 外还发 60B Join 两种变体 (rec#138/#190):
广播 0x3F82 (头28=ffffffff) + 会话 0x0082 (头28=控台IP), 偏移 48=目标控台IP,
52=u32 **递增命令计数器** (配对期观测 .98 每命令 +1: 0x16→0x1e, 非固定值);
40/44 为伴随计数器 (每命令 +2~3)。`test_buildJoin_matchesRealCapture` /
`test_buildPing_matchesRealCapture` 断言与抓包全字节一致。

**配对流程全貌** (live6.bin 时间线重建, 控台侧发起, 10ms 级响应):

```
用户点应用 → 控台 0x0086 移除 .98
          → .98 立即广播 0x3F80 Presence + 0x3F88 Ping + 0x3F82 Join (cmd++)
          → 控台 0x0085 加入 .98 → 控台 0x0082 目标=.98 (cmd 0x04/05/...)
          → .98 逐条回 0x0082 (cmd++) → 控台 0x008B PatchTable ×3 → 配对完成
```

`handleSessionPacket` 已按此实现: 收到发给本机的 0x0082 命令 → 回 0x0082 (cmd++);
收到 0x0086 移除本机 → 立即广播 Presence+Ping+Join 重新登记。

**设备侧发起配对全时序** (111111.pcapng, .25 抓包, 拔 .98 网线重连后 .98 自主重新配对, 1ms 级响应):

```
.98 0x3F80 Presence(bc) → .98 0x3F83 KeyEx ×2 (间隔1s)
   → 控台 0x0083 KeyEx 应答 ×2 (136B: 偏移72=回显.98 MAC, 80=float20.1159+"A1", 88起48B控台随机挑战; 此前实现遗漏)
.98 0x3F82 Join(bc) → 控台 0x0082 JOINACK (偏移48=.98, 52=控台cmd 0x1a)
.98 0x3F89 REG(bc, 偏移109 cmd=1a 回显 JOINACK cmd) → .98 0x0082 Join(sess) ×4 (cmd 3e~41)
.98 0x0089 REG(sess) → 控台 0x008A/0x008B PatchTable ×3 → 入会话稳态
```

控台配对期还广播 0x0085/0x0086 (120B, show名+版本 03 04 03 03+MD5密钥)、数据通道
0x0093/0x0095/0x0096/0x0099/0x009C (236.4.0.2 同步流), 设备无需应答。REG 尾部偏移 244
伴随计数实测 0x33cd→0x33e6 (每事件 +2, 全局递增, 非 regCount 线性)。
`MaNet2::KeyExchangeAck (0x0083)` 已加入枚举并在 `handleSessionPacket` 识别记录。

> **111111.pcapng 关键实证**: 全程 14602 包中**无任何 192.168.1.23 报文** (仅 .25 12045 / .98 2557),
> 而控台对 .98 的 0x3F83/0x3F82 均在 1ms 内应答——协议路径本身畅通。
> .23 不进 Add Present 弹窗的直接原因是其宣告报文**从未到达控台** (宣告窗口未覆盖抓包期,
> 或 .23 组播出口网卡/Windows 防火墙拦截), 与协议报文内容无关。

**控台侧发起的配对挑战** (222222222.pcapng, 宣告运行期间抓包, 决定性证据):

- 本轮 .23 报文大量到达 .25 (会话通道 298 包: 0x3F80×73 / 0x3F82+0x0082 每秒 / 0x3F83×3 / 0x3F89+0x0089×3),
  防火墙与出口网卡经实测排除 (本机 dumpcap 可见全部 TX; 三 profile 防火墙均关闭)。
- t=133.025/133.026: 用户打开 Add Present 时, **会话主 .98 与控台 .25 各发一条会话通道 0x0083 挑战**,
  偏移 56=目标设备 MAC (填 .23 的 74d4dd3c2895), 64=发送方 MAC (控台为 float+A1 标记),
  40/44=配对会话令牌 `eb600200` (双方相同), 72 起 64B 随机。
  → **控台已认识 .23**, 卡点是设备端此前对 0x0083 挑战不作答, 握手停摆。
- 已实现: `buildKeyExchangeSession` (136B 0x0083 应答模板, 与 frame 72228 逐字节一致, 测试 11b);
  `handleSessionPacket` 收到偏移 56=本机 MAC 的 0x0083 → 回发自己的 0x0083 (目标=挑战方 MAC,
  回显令牌) + 重置 `m_pairRounds` 重发配对爆发; 控台 MAC 从其 Presence 偏移 100 学习。
- 另一字节偏差修正: 头部偏移 8 真实设备恒为该类型体长 (Presence=0xb0/KeyEx=0x58/Join=0xc/Reg=0xf0),
  此前 TX 误写递增 seq, 已全部改为常量。

> **活体实证 (2026-11-18, .23→onPC .25, 三轮)**:
> ① Presence+Join 双变体逐字节正确上线, 控台回应**零**;
> ② 载荷 MAC + 整机网卡帧源 MAC 均伪装为 MA Lighting a0:ad:9f, 控台回应仍**零**;
> ③ 用户在 onPC Setup→MA-Net2 手动添加 NPU 条目 192.168.1.23 并应用:
>    控台配置表报文 **0x008E** (248B, 偏移 132=设备IP+136=role) 确认 .23 已登记,
>    但控台配对爆发 (0x0086→0x0085→0x0082→0x008B) 目标**仍只有 .98**, 未对 .23 发起。
> ④ 全克隆实验: 删除 .23 条目后, 以 .98 的**真实完整 MAC (a0:ad:9f:5d:c2:ac) +
>    名称 HH_NPU(6)** 广播 Presence/Join, 帧源 MAC 亦为 MA OUI——
>    控台 **Add Present 发现弹窗仍不列出本机** (弹窗格式: MAC | IP | Name)。
>    内容层过滤假设 (名称/MAC/能力字段/握手报文) 全部排除。
>    另: 「DHCP ETHERCON」列经用户澄清为 MA 的 ETHERCON 工具 (修改 NPU IP),
>    红/绿仅表示 IP 分配方式, 非握手状态。
> 结论: onPC 的设备发现/登记发生在 **UDP 之下** (疑似 EtherCAT 原始以太网帧,
> EtherType 0x88A4; 候选 UDP 端口 17589/34980/34981/48970 实测零流量) 或 onPC
> 对 PC 类设备的硬编码分类——纯 UDP 软件模拟无法进入其发现列表, 需链路层
> 抓包 (npcap/Wireshark) 才能进一步证实。模拟 NPU 的登记/应答报文保留,
> 录制功能不受影响 (控台 0x0092 DMX 流照常接收)。

**重大修正 (2026-11-19, 用户实机 onPC 操作 + 555555555555/66666666.pcapng)**:

上述 "纯 UDP 无法进入发现列表" 的旧结论**已被推翻**。伪装载荷 MAC 为 MA Lighting
OUI (`a0ad9f112233`) + 修正头部偏移 8 体长常量 + **未入会话时每轮持续发 KeyEx/Reg 爆发**
(不再只发前 3 轮) 后, .23 已被控台接受进 MA Network Configuration → NPU 表,
显示 `Hostname=Virtual NPU` / `Session Member=Yes` / `Version=3.3.4.3` / `XLR A~H=Out 1~8`,
与真实 .98 同栏 (666 实证: 控台 .25 已对 .23 的 0x3F83 回 `0x0083` 应答, tgtMAC=a0ad9f112233)。

**NPU 红/灰/绿三态状态机 (用户实机 onPC 权威澄清, 2026-11-19)**:
NPU 表里设备行有**三种颜色 = 握手进度的三个阶段**, 正常添加时序为
`添加IP → 灰 → (点 yes) → 绿`; **红是更前面一次握手未确认的失败态, 红色设备走不到 yes**。

| 颜色 | 含义 | 对应握手 |
|---|---|---|
| **红 (Red)** | 前置握手 A **未被控台确认**的失败/挂起态; 该行不会出现可点的 yes | 握手 A 未闭环 |
| **灰 (Gray)** | 添加 IP 后的正常初始态 = **握手 A 已被控台确认**, 等待操作员点 yes | 握手 A 已确认 |
| **绿 (Green)** | 点 "yes/session" 后会话成员化握手完成 + 稳态运行 | 握手 B 完成 |

**身份令牌层级 (2026-11-19, repair14-16 抓包 + 控台版本页实证)**:
MA-Net2 报文里真正的身份令牌只有两个——**MAC** (Presence o100 / 挑战 o56/o64,
控台配对档案查找键; 同 MAC 双实例会被判为同一设备) 与**会话密钥** (0x008a 分发,
成员凭证; 数据通道 0x0091/92/93 明文传输, 不逐包校验)。Presence o64-67 的
`03 04 03 03` 经控台版本页确认为**固件版本号 3.3.4.3** (小端 u32 → 03.03.04.03),
属所有 NPU 共享字段而非序列号; o136-139 设备编号尾字节=IP 尾号。
"两台 NPU 只能一台在线" 的表象与身份复制无关: 后完成配对者触发密钥轮换,
先配对者需等 0x008a 重新分发才恢复绿, 属轮换时序问题。**多 NPU 双绿共存尚未证实**
(2026-11-19 用户复核: 此前"双绿"报告均为误报/瞬态, 实测不变量 = 任意时刻至多一台绿;
0x008a 重新分发在 repair16 全程未观测到, 恢复机制待定位)。数据通道计数器 (o40/44)
模板起始值克隆自 .98 抓包, 现改为启动时随机化以彻底排除重放歧义。

**Presence o120 字段补记 (2026-11-20, 用户确认)**: `240e03b60c8400d0` 为 **IPv6 地址**
(240e:3b6:0c84:d0... 运营商前缀, 随网络变化, 非配对令牌); NPU 另有地址 **2.0.0.8**。

**会话命令计数器 = 真正的"身份令牌" (2026-11-20, baseline.pcapng 干净环境实证)**:
控台清空重装 (IP 改 .68) + .98 首次上电的完整流程显示: 0085 SESS_ADD o108 从 **01**
起、008a o108 续增 (03/05/06/08)、008b o108 同空间; .98 入会应答 cmd=02 并**每命令
+1** (02→08)。即令牌 = 入会时刻从 0x02 起步的**会话命令计数器** (与 MAC/IP 无关),
绿态 .98 的 0081 轮询=0 正是因为其应答 cmd 始终与控台计数器同步。污染环境 (反复
Add/Remove) 下 .98 槽位涨到 0x1a04 (数千命令累积), 我方旧实现 m_cmd=0x16 写死 +
应答回显错字段 → 控台判无效。竞争机制实锤: .29 完成配对即触发密钥轮换与计数器
重排, .98 核验循环永不完成 → 灰。

**NPU 内嵌调试屏照片关键信息 (2026-11-20, 用户实拍 .98 屏幕日志)**:
- 会话身份: `Session ID: 4401A8C0` = c0a80144 = **控台 IP 网络序** (与 008a o108 一致);
  `Session: None->0 Slot: None->8` → **NPU 槽位号 = 8** (控台分配);
  `Slot changed New slot 8 new group 0 reason = On Received`;
  `UDP SOCKET MANET DATA: Added membership for 236.4.0.2~7` + `Added Membership for session 0`。
- **转绿完整序列**: `starting show download` → `SHOW DATUM IS 6B0024A3` → `SM SHOW VALID` →
  `Download status changed to 'Loaded'` → `ending show download` →
  `Output is now stable, enabling dmx output` → 绿。
  失败态: `SM SHOW INVALID` + `Download status changed to 'No Show' (DB_ROOT::Clear)`。
- **SHOW DATUM = 6B0024A3**: show 数据校验哈希, 在全部抓包明文与 0094/0099/009c 解压流中
  均未命中 → 由 NPU 对下载数据**自行计算**比对 (疑 CRC32/自定义哈希), 非线上字段。
  **转绿前提 = 完成 0094 show 下载 + DATUM 校验通过**。
- 会话事件确认: `Response to Session Started/Slots/Stopped is 1 responses` +
  `MA_NET: Sending MANET_ACKNOWLEDGE with 1 responses`。
- 版本: 3.3.4.3, HH_NPU(6), MA Net2, Session Number 1。

- 截图 .23 = **红**: 说明它卡在最前面的**握手 A** (尚未被控台确认), 连"灰→yes→绿"的资格都没拿到;
  并非"已 Yes 待成员化"。结合 666 证据: .23 发了 Presence/KeyEx/Join/Reg, 控台回了 0x0083 (KeyEx 应答),
  但**全程无 60B 0x0082 JOINACK** → 握手 A 的"确认"环节 (极可能是控台对设备 Join/Reg 的 JOINACK) 未完成, 故停在红。
- .98 = **绿**: 握手 A (含 JOINACK) + 握手 B (点 yes 成员化) 均已完成 + 数据通道稳态发布。
- **红→绿关键缺口 (按优先级)**:
  ① **握手 A 的设备侧应答未被控台确认** (首要; 表现为收不到 JOINACK, 设备进不了灰态) ——
     明天须抓"添加 IP 后控台对本应灰态设备下发的确认/命令"与 .98 当初红→灰那一刻的报文差异;
  ② 灰态点 yes 后的**会话成员化握手 B** 设备侧应答;
  ③ 成员化后 NPU 应有的**数据通道 (236.4.0.x:29999) 发布** (.98 绿态每秒 ~106 包发
     0x0092 DMX→.0.4/.0.7、0x0091 纯头 + 0xc097/0x4098→.0.2)。
     **已实现 (2026-11-19)**: `buildDataHeartbeat`(0x0091 48B 纯头, 666 f=270 模板) +
     `buildDmxData`(0x0092 = 48B 头 + 12B 前导[包55=uni] + 单 TLV 块, 与 extractDmx 互逆);
     `publishDataChannel` 在每轮 sendAnnounce 检测控台后发 1×0x0091→236.4.0.2 +
     2×0x0092(512ch 静态)→236.4.0.4。活体 dumpcap 实证 .23 已出包 (12×0x0091 + 24×0x0092/12s)。
     未做: 0xc097/0x4098 (zlib 压缩载荷, 无法凭空构造有效内容)。

**0x0083 挑战结构修正 (chal/chal2.pcapng 逐字节, 此前偏移差 8 字节误读)**:
40/44=配对会话ID (每轮新生成), 52=尝试计数 (1→2→3, 61s 超时重试), 56=被挑战设备 MAC,
64=挑战方 MAC (.98) 或控台标记 (bceca0414131), 72=48B 挑战随机数。
.98/.25 每 61s 向 .23 发挑战, .23 此前从不应答。已实现按 pairId 去重的 0x0083 应答
(buildKeyExchangeSession, 每周期一次, 无风暴)——**该应答是否被控台接受尚无实证**
(777/10000 抓包期间弹窗未开, 无挑战发生), 待下次"弹窗打开"抓包验证。

**0x0083 挑战应答最终实证 (sim_join/bcform/npu29 三轮抓包, 2026-11-19 晚)**:
控台挑战分两种发起方 (控台 .23: grp=0402/ts=时基/o32=1e000001; 成员 NPU .98: grp=0101/ts=0/o32=ff000001),
此前自造应答头 (会话形态 group=0201/头28=控台IP/ts=时基/bytes32=08000001, 或广播形态 group=0101/头28=ffffffff/ts=0)
**均被判红** (tx_log36/npu29 实证: 控台 0x0081 每秒轮询不止、永不发 SESS_ADD, 死锁)。

**正确做法 (bcform 实证, .29 最终转绿)**:
`buildKeyExchangeSession(selfIp, mac6, challenge)` = **完整回显挑战包**, 仅替换身份字段:
- 0~3 = 自身 IP (网络序)
- 36 = 0xa1 (NPU 角色标志, 覆盖挑战方的 0xfc/0xa1)
- 64~71 = 自身 MAC (覆盖挑战方 MAC)
其余 (seq/grp/msgType/ts/头28/o32/pairId 40·44/o56 目标/72 起 64B nonce) 原样回显。

**实机验证 (onPC 模拟器 .23 + 真实 .98 同场)**:
- .29 SIM_NPU2 (本机 harness, MAC=02a1b2c3d4e5) 用回显应答 → **转绿**
- .30 SIM_NPU3 (第二实例, MAC=02a1b2c3d4e6) 在 .29 绿时加入 → **也转绿, .29 保持绿**
  (tx_log47/50 实证, 2026-11-19 晚) → **多 NPU 共存成立, 无硬性单槽**
- .98 掉灰/红的原因不是"被顶槽", 而是**每次新设备完成配对时会话密钥轮换**,
  .98 的 show 配对档案 (旧密钥) 失效后无法通过新一轮核验 (状态栏 "Invalid Pairing Info")
- 13/13 ctest 通过 (含新回显语义测试)

**关键认知修正**:
- 此前以为 sim_join t=31.226 .98 的 0x0083 是"挑战应答" (o56=02a1b2c3d4e5) → 误判为广播形态应答模板。
  实际是 **.98 自己发起的成员核验挑战** (o64=a0ad9f5dc2ac=.98 自身 MAC, 不是回显)。
  我们从未抓到过 .98 的"挑战应答"样本——因为 .98 预配对 (show 文件存了 MAC+密钥), 根本不需要应答挑战。
- 0x0081 每秒轮询是**配对未完成时的正常行为** (控台在等正确的挑战应答), 不是独立卡点。
- 0x008a PairingInfo 的 key MD5 = d41d8cd9... = MD5("") (show 无配对密码), 与 REG 的 key 字段一致, 不是卡点。
- 0x0093 数据通道心跳 (77B, p30 实证 .98 绿后发) 是**绿态后的稳态发布**, 不是握手前置条件。

**成员标志修复 (tx_log41/42 实证, 2026-11-19 晚)**:
harness 与模拟器控台**同 IP (.23) 时控台永不挑战自己** → 模拟 NPU 必须用独立 IP (.29)。
删除 .29 后设备从列表**永久消失**: 根因是状态机把"收到组播数据 (0x0092/0x008b)"
误判为成员 (Receiving→inSess) → 停发 Presence_BC → 控台再也发现不了。
修复: 新增 `m_memberConfirmed` 标志, **仅收到针对本机的 SESS_ADD(0x0085) 置位、
0x0086 移出清位**; 广播 Presence / 数据通道发布 / 0x0093 心跳全部改由该标志门控。
修复后完整绿链路实证 (tx_log42): BC Presence → 0x0083 挑战回显 → SESS_ADD target=.29
→ JOIN_BC+REG_BC → 0x008a → JOIN_ACK → **控台状态"已入 Session", 模拟器 .29 = 绿**。
(注: 入会后控台仍短暂刷 0x008b PATCH 表 ~50/s, 不影响绿态判定。)

**当前状态 (2026-11-19 深夜)**:
红→灰→绿全链路 + **多 NPU 共存** (.29+.30 双绿) 已在模拟器上打通。
注: 环境中 .25 与 .23 均为 onPC 模拟器 (无真实控台), 唯一真实硬件是 .98 NPU;
模拟器行为即最终验证, 无额外控台回归场景。
剩余待办:
① 绿态稳态完善: 0x0093 数据通道心跳 (77B, 每 ~100ms, golden98 模板) **已实现**
   (`buildDataHeartbeat93`, m_memberConfirmed 门控); 0xc097/0x4098 zlib 压缩载荷仍无法构造;
② 集成进主程序: MaNet2Source 的 setMacAddress/挑战回显应答等逻辑已在 harness 实证,
   需将绿态配置 (MAC 覆盖 + 独立辅助 IP + 设备名) 接入正式 NPU 源启动参数。

**配对机制模型 (最终版)**:
- 设备广播 Presence → 控台按 show 配对档案 (MAC+密钥) 鉴定: 匹配且密钥有效 → 自动 SESS_ADD 转绿
  (预配对的 .98 从未被挑战即绿); 否则列表显示红, 需人工 Add
- 人工 Add → 控台每 ~61s 发 0x0083 挑战 (pairId 递增) + 绿成员各自发核验挑战;
  设备完整回显应答 (role=02) → 约 5 分钟后控台下 SESS_ADD → 转绿
- **每次新设备完成配对, 会话密钥轮换** → 所有旧档案设备需重新核验, 失败即灰/红
  (这就是"点 yes 后另一台掉线"的真相)
- 绿成员仍持续收 0x0081 轮询 (~1/s, 需 REG_REPLY) 与 0x0083 周期核验 (需回显) — 保绿条件

> 注: 666 中 .23→192.168.1.25:15556 的 3199 个 `0x3cc4` 包, 载荷头 `6f726179`="oray"
> (花生壳远程软件), 属抓包噪声, 与 MA-Net2 配对无关。

**正式程序 (artnet_recorder_ui) 集成死锁复盘 (repair22~30, 2026-11-20 凌晨)**:
harness 双绿后, 正式 MaNet2Source 在真实控台 .23 + 真实 .98 环境始终 .29 红 / .98 灰。
逐轮抓包定位并修复 5 个独立卡点:

| 轮次 | 卡点 (抓包实证) | 修复 |
|---|---|---|
| 测试3 | .29 对控台 0082 命令每条都回 ACK, 控台陷入轮询死循环 | 命令静默 (镜像 .98) |
| 测试4 | 008b PATCH 风暴: .29 沉默 → 补丁永不完成 | PATCH ACK: 每 561B 包回 0x0082, cmd=回显 o108 |
| 测试5 | .29 Presence/REG 暴露 3 个不同实例 ID (模板残留) | 启动随机生成一次, 全链路统一 |
| 测试6 | 会话 Presence o10=02 冒充已配对成员 → 控台判可疑 | o10 恒 01 (灰态实证), **.29 红→灰** |
| 测试7 | **挑战应答头形态错**: 旧代码对任何挑战统一改写 grp=0201/ts=自身/o32=08000001 → 控台判拒, 每 80s 重挑战, PATCH=0, 600s 0 次 SESS_ADD (repair29 实证) | bcform 绿态逐字节 diff: 应答头统一 **NPU 广播身份形态** (o4=02, grp=0101, ts=0, o28=ffffffff, o32=ff000001, o36=a1, o64=自身MAC), 其余全回显 (见下) |

**bcform 绿态挑战应答真实字节 (修正上文"完整回显"表述)**:
对控台 .23 挑战 (grp=0402/ts=fc060000/o28=c0a80117/o32=1e000001/o36=fc) 的 .29 应答实测为
`o4-7=02000080, o10-11=0101, o16-19=0, o28-31=ffffffff, o32-35=ff000001, o36-39=a1000000`
— 即应答头不是原样回显, 而是**固定 NPU 广播身份形态** (对 .98 挑战时这些字段恰好与 .98
挑战头相同, 故旧表述"完整回显"在 .98 样本上不露馅)。seq/msgType/o20-27/pairId 40·44/
o56 目标/72 起 nonce 仍逐字节回显。已同步单元测试 11b。

**真实 .98 灰态稳态画像 (repair29, 供对照)**: 0081->.98=0 (从不受询); .98 自发 0082
cmd 恒定 (PATCH ACK, ~2.4/s) + 0089 REG ~0.8/s (未被询也周期发) + 0080 Presence;
控台对其 0085 重加循环 = 密钥轮换后核验失败, 与 .29 配对流程独立。

**关键参数**:

| 项 | 值 |
|---|---|
| 会话/数据端口 | 29998 / 29999 (`MaNet2::SESSION_PORT/DATA_PORT`, 协议固定, `localPort` 忽略) |
| 组播组 | 236.4.0.0 + 236.4.0.4~7 (`MaNet2::DATA_GROUP_BASE/COUNT`) |
| 样本数据 | `tests/data/manet2_capture.bin` (205 包, 160KB, 由 pcapng_extract.py 生成) |
| 离线测试 | `TestMaNet2` (头解析/Presence名/show名/TLV块提取/universe序号/登记包构造) |

**双绿收官 (repair52, 2026-11-20 午后, 真实控台 .23 + 真实 .98 + 模拟 .29)**:

1. **.98 golden 固化**: .98 网线改插本机 USB 网卡 (本机 .68, 与 LAN 物理隔离),
   `tools/manet_relay_98.py` 中继 .68↔.30↔控台.23 后配对转绿。golden 全时序归档于
   `docs/protocol_golden98/` (sequence.md 精简时序 / timeline.log 逐包+hex / relay.pcapng 原始帧)。
   **关键结论: 控台只认载荷身份 (sender IP/MAC), 不看 UDP 源 IP** — 中继源 .30、载荷 .98 照样绿。
2. **.29 被拒根因 (抓包实证)**: 未入会的 .29 也在应答会话级 0x008a PairingInfo (与 .98 同 cmd
   双回声) → 控台状态机 26s 一圈 SESS_ADD 重加 .98 无法收敛, .98 被拖灰、.29 判红。
   修复: 0x008a JOIN_ACK 应答增加 `m_state == InSession` 门控 (自身收到 SESS_ADD 才是成员)。
3. **UI 配套**: NPU→DMX 页新增"目标控台 IP" (`MaNet2Source::setConsoleHintIp`, 启动即用不等首包
   学习, 学到真实控台自动切换); np2d 页全字段持久化进 ui_config.json (监听 IP/控台 IP/设备名/
   MAC/端口/串口行等, 重启免重输)。
4. **活体终验 (14:06)**: .29 启动模拟 → 控台 Add .29→yes → 首轮 .98 短暂灰/.29 红 (旧会话残留),
   Remove 后重新 Add .29 → **双绿**。模拟器作为成员正确应答 SESS_ADD/0x008a/0x008b, 与 .98 共存。

### 3.2b MA NPU 简化格式 (UDP 9999, 历史兼容)

旧版 `NpuSource/NpuSink` 的私有简化格式, 仅用于与第三方"假 NPU"设备互通, 真实 grandMA2 不使用:

**DMX 数据包格式** (整包 516 字节, `NpuProtocol::DMX_PACKET_SIZE = 2 + 1 + 1 + 512`):
```
偏移  长度  字段
0     2     length (小端, = 514, 即 cmd+universe+512B 数据的负载字节数, 不含本 2 字节头)
2     1     cmd (0x01 = DMX 数据)
3     1     universe (0-255, 原始编号)
4     512   DMX 通道数据
```
> 校验口径: 接收端 `NpuSource` 仅校验整包长度 ≥ 516，**不校验** length 字段值；发送端 `NpuSink` 在 length 字段写 514。

**OpCode 表** (`src/protocol/ProtocolTypes.h` — `NpuProtocol` 命名空间):

| cmd | 常量 | 含义 |
|-----|------|------|
| 0x01 | `OP_DMX` | DMX 数据包 |
| 0x02 | `OP_UNIVERSE_INFO` | Universe 信息 / 请求 |
| 0x03 | `OP_TIMECODE` | 时间码 |
| 0x10 | `OP_MA_COMMAND` | MA 专用命令 |

非 0x01 的包接收端静默忽略。

### 3.3 DMX512 / RS-485 (串口)

**协议帧**: BREAK(≥92μs) + MAB(≥8μs) + Start Code(0x00) + 512 channels (整帧 513 字节)  
**串口参数**: 250000 baud, 8 data bits, 2 stop bits, No parity (8N2)  
**电气**: RS-485 差分半双工; 本项目只做发送器 (TX) 与只读接收器 (RX), 无 DE/RE 方向控制, 不支持 RDM 反向应答

#### 3.3.1 发送实现 (`src/output/Dmx512Sender.cpp`)

**串口参数校验** (`open()`): 必须先 `open(QIODevice::WriteOnly)` 再下发 250000 8N2 —— 端口未打开时 `setBaudRate` 只缓存参数且恒返回 true, 驱动是否支持要到真正下发时才暴露; 五项设置逐一检查返回值并回读 `baudRate()` 比对, 任一失败即关闭端口、发 `portError` 信号并返回 false。250000 为非标准波特率, 部分 CH340/PL2303 驱动不支持, 若不校验会静默按错误波特率发帧 (现象为灯具乱闪/无响应)。

```cpp
// Dmx512Sender::open() — 先 open 再下发参数, 回读校验 (L79-L96)
if (!m_serial->open(QIODevice::WriteOnly)) { /* 报错 + portError, 返回 false */ }

const bool paramsOk = m_serial->setBaudRate(baudRate)
    && m_serial->setDataBits(QSerialPort::Data8)
    && m_serial->setParity(QSerialPort::NoParity)
    && m_serial->setStopBits(QSerialPort::TwoStop)
    && m_serial->setFlowControl(QSerialPort::NoFlowControl);
if (!paramsOk || m_serial->baudRate() != baudRate) {
    closeLocked();                       // 驱动不支持 250000/8N2 → 拒绝启动
    emit portError(...);                 // 锁释放后再 emit, 防槽重入死锁
    return false;
}
```

**微秒级延时** (`preciseDelayUs()`): Windows `Sleep`/`usleep` 受系统定时器精度 (~15.6ms) 限制, 无法满足 BREAK 100μs 时序, 必须用高分辨率单调时钟忙等 —— Windows `QueryPerformanceCounter`, POSIX `clock_gettime(CLOCK_MONOTONIC)`。

```cpp
// Dmx512Sender.cpp L18-L38
static inline void preciseDelayUs(int us)
{
#ifdef Q_OS_WIN
    static LARGE_INTEGER freq = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return f; }();
    LARGE_INTEGER start, now;
    QueryPerformanceCounter(&start);
    const LONGLONG target = static_cast<LONGLONG>(freq.QuadPart * (static_cast<double>(us) / 1000000.0));
    do { QueryPerformanceCounter(&now); } while (now.QuadPart - start.QuadPart < target);
#else
    struct timespec start{}, now{};
    clock_gettime(CLOCK_MONOTONIC, &start);
    const long ns = static_cast<long>(us) * 1000L;
    do { clock_gettime(CLOCK_MONOTONIC, &now); }
    while ((now.tv_sec - start.tv_sec) * 1000000000L + (now.tv_nsec - start.tv_nsec) < ns);
#endif
}
```

**平台延时计算原理**:

本质是同一公式: `目标计数 = 时钟频率 × 延迟时长`, 循环直到 `当前计数 - 起始计数 ≥ 目标计数`。两平台差异在时钟源:

| 平台 | 时钟源 | 频率 | 换算 | 注意事项 |
|---|---|---|---|---|
| Windows | `QueryPerformanceCounter` | **不固定** (现代机典型 10MHz=100ns/tick, 少数为 CPU 主频) | `target = freq × us / 1e6`, 必须先 `QueryPerformanceFrequency` 动态获取, 不能假设 1 tick=100ns | 频率 static 缓存一次 |
| Linux/macOS | `clock_gettime` | 固定纳秒分辨率 (1e9 Hz) | `ns = us × 1000`, 无需查频率 | 必须用 `CLOCK_MONOTONIC`: `CLOCK_REALTIME` 遇 NTP 校时/手动回拨时差值变负, 循环挂死或提前退出; 32 位 `long` 下 `(秒差)×1e9` 要求秒差 ≤2.1s, 对 μs 级延时足够 |

为什么必须忙等而不是 `Sleep`/`usleep`:

| 机制 | 最小粒度 | 请求 100μs 实际耗时 |
|---|---|---|
| `Sleep(1)` / `usleep(100)` | 系统定时器 ~15.6ms (未调 `timeBeginPeriod` 时) | 1~16ms, BREAK 波形失真 10~160 倍 |
| 高精度时钟忙等 | tick 级 (~0.1μs / ns) | ≈100μs |

sleep 语义是"至少 X 后唤醒", 唤醒还要过调度器, 抖动毫秒级; DMX BREAK 规范下限 92μs, 只有忙等能保证。代价: 每帧自旋 115μs (BREAK 100 + MAB 15), 44Hz 满帧 CPU 占用 ≈0.5%, 可接受。

**三种 BREAK 发送方式** (按优先级自动选择):

| # | 方式 | 平台 | 实现 | 时序 |
|---|------|------|------|------|
| 1 | 硬件 BREAK | Windows | `EscapeCommFunction(handle, SETBREAK)` → 拉低 TX | SETBREAK → 100μs → CLRBREAK → 15μs MAB |
| 2 | 硬件 BREAK | Linux/macOS | `ioctl(fd, TIOCSBRK)` / `TIOCCBRK` | 同上 |
| 3 | 软件模拟 (回退) | 全平台 | 写 2 字节 `0x00` + `flush()` + 100μs | 非连续低电平, 见局限 |

- 方式 1/2 检查 API 返回值; 失败 (部分驱动不实现 break 控制, 如旧版 ch341) 则置 `m_hwBreakFailed` 记住状态并**永久降级**到方式 3, 避免每帧重复探测; `open()` 成功时重置该状态 (换设备后重新探测)。
- 方式 2 不用 `tcsendbreak(fd, 0)`: POSIX 规定 duration=0 时 BREAK 固定约 0.25s, 超规范 ~2700 倍, 每帧卡死 250ms。
- 方式 3 的局限: 8N2 下每个 0x00 字节含停止位间隙, 线路是"低-高-低"而非连续 ≥92μs 低电平, 且接收端会把这两个 0x00 解析成 Start Code + 通道 1 数据而非 BREAK。仅部分接收器可容忍, 只在拿不到原生句柄/驱动不支持时兜底。
- 探测顺序: 每帧先试硬件方式, `hwBreakSent == false` 才走软件回退, 随后统一发送 `buildDmxFrame()` 产物 (Start Code 0x00 + 512 通道, 不足补 0)。

**方式 1 — Windows 硬件 BREAK** (`sendFrame()` L178-L192):

```cpp
HANDLE handle = m_serial->handle();            // QSerialPort 原生句柄
if (handle != INVALID_HANDLE_VALUE) {
    const BOOL setOk  = EscapeCommFunction(handle, SETBREAK);  // TX 强制拉低
    preciseDelayUs(100);                                       // BREAK ≥92μs
    const BOOL clrOk = EscapeCommFunction(handle, CLRBREAK);   // 释放回空闲高电平
    preciseDelayUs(15);                                        // MAB ≥8μs
    hwBreakSent = setOk && clrOk;
    if (!hwBreakSent && !m_hwBreakFailed) {    // 无论 SETBREAK 结果都尝试了 CLRBREAK,
        m_hwBreakFailed = true;                // 防线路卡死在 break 态; 记住失败, 后续帧不再探测
    }
}
```

**方式 2 — Linux/macOS 硬件 BREAK** (`sendFrame()` L194-L208):

```cpp
const int fd = static_cast<int>(m_serial->handle());
const int setOk = ioctl(fd, TIOCSBRK);         // TX 强制拉低 (驱动实现, 非 tcsendbreak!)
preciseDelayUs(100);
const int clrOk = ioctl(fd, TIOCCBRK);         // 释放
preciseDelayUs(15);
hwBreakSent = (setOk == 0 && clrOk == 0);
if (!hwBreakSent && !m_hwBreakFailed) { m_hwBreakFailed = true; }
```

> 弃用 `tcsendbreak(fd, 0)` 的原因: POSIX 规定 duration=0 时 BREAK 固定约 0.25s (超规范 ~2700 倍), 每帧卡 250ms。

**方式 3 — 软件模拟回退** (`sendFrame()` L211-L221, 仅当硬件方式不可用):

```cpp
if (!hwBreakSent) {
    // 2 字节 0x00 @250k ≈ 88μs 低电平; 8N2 下含停止位间隙, 非连续低, 部分接收器可容忍
    const qint64 brk = m_serial->write("\x00\x00", 2);
    const bool brkFlushed = m_serial->flush();
    preciseDelayUs(100);                       // 近似 BREAK
    preciseDelayUs(15);                        // 近似 MAB
    if (brk != 2 || !brkFlushed) { /* portError, 返回 false */ }
}
```

**帧体发送** (三种方式共用, `sendFrame()` L232-L241):

```cpp
const QByteArray frame = buildDmxFrame(data);  // 0x00 + 512 通道 (不足补 0)
const qint64 written = m_serial->write(frame);
if (written != frame.size() || !m_serial->flush()) {
    // 适配器运行中被拔出等: 不静默计入 m_framesSent
    emit portError(m_serial->errorString());   // 锁释放后 emit
    return false;
}
m_framesSent++;
```

**发送流程** (`sendFrame()`): 全程持 `m_mutex` (open/close 同锁, 防并发 delete); `write` 校验整帧写入量, `flush` 校验返回值 (适配器被拔出时不静默计入 `m_framesSent`)。`open/close` 的信号统一在**释放锁后** emit, 防槽函数回调造成非递归锁死锁。

**时序约束**: 513 字节 @250000 (11 bit/字节) 线上时间 ≈ 22.6ms, 帧率上限 ~44Hz (符合 DMX 标准); 上层调用间隔小于 22.6ms 时, 下一帧的 SETBREAK 会截断上一帧尾部 —— DMX 接收器以 BREAK 复位可容忍。

#### 3.3.2 接收实现 (`src/protocol/sources/Dmx512Source.cpp`)

- 以 `QIODevice::ReadOnly` 打开, 参数校验与发送侧同一规则 (先 open 后下发 + 回读比对)。
- 异步接收: `readyRead` 信号 → `readAll()` 追加进 `m_readBuffer`, 串口层可能把一帧拆成多次读, 需缓冲区对齐。
- 帧提取: 循环取 ≥513 字节 —— 在前 10 字节内搜索 Start Code `0x00` 作对齐标记 (找不到丢弃缓冲); 命中后 `mid(startIdx)` 去头, `left(513)` 取一帧, 跳过 Start Code 取 512 通道数据。

```cpp
// Dmx512Source::processSerialData() L97-L137 — 缓冲区对齐 + Start Code 搜索
QByteArray incoming = m_serial->readAll();
m_readBuffer.append(incoming);

while (m_readBuffer.size() >= 513) {
    int startIdx = -1;                          // 前 10 字节内找 Start Code 0x00
    for (int i = 0; i < m_readBuffer.size() && i < 10; ++i) {
        if (quint8(m_readBuffer[i]) == 0x00) { startIdx = i; break; }
    }
    if (startIdx < 0) { m_readBuffer.clear(); break; }   // 无帧头, 丢弃重同步
    if (startIdx > 0) m_readBuffer = m_readBuffer.mid(startIdx);
    if (m_readBuffer.size() < 513) break;                // 半帧, 等下一次 readyRead

    QByteArray frame = m_readBuffer.left(513);           // Start Code + 512 通道
    m_readBuffer = m_readBuffer.mid(513);

    LightFrame lf;
    lf.sourceProtocol = ProtocolType::Dmx512;
    lf.universe = 0;  lf.universeRaw = 0;                // DMX512 无 Universe 概念
    lf.dmxData = frame.mid(1, 512);                      // 跳过 Start Code
    lf.timestampUs = QDateTime::currentMSecsSinceEpoch() * 1000;
    lf.sequence = quint32(m_framesReceived);
    m_framesReceived++;
    emit frameReceived(lf);
}
```
- 输出 `LightFrame`: `universe = universeRaw = 0` (DMX512 无 Universe 概念), 打时间戳与递增序号, emit `frameReceived`。
- 注意: 本类依赖 BREAK 做帧边界不可靠 (串口层已抹掉 BREAK 电平信息), 实际以 Start Code 搜索对齐; 连续两帧间若有噪声字节, 靠搜索窗口重新同步。

**接收硬件要求**: DMX512 线路通常单向 (控台→灯具), 接收需硬件支持 RX 方向 (Enttec Pro Mk3 等带光耦双向适配器)。

---

## 4. 文件格式 (.artrec)

保持 v1.0 设计不变。见原开发文档 §3。

**快速参考**:
```
ArtRecHeader (固定 64 字节)
  Magic: "ARTREC\0\0", Version: 0x0100
  FrameRate, TimeCodeType, TimeCodeFormat
  UniverseCount, TotalFrames, TotalDurationUs
  CreateTimestamp, MediaFileOffset/Len, Reserved

Universe 映射表 (N × 4 字节)
  Net | SubNet | Universe | ChannelCount

Frame Data 区
  ┌─────────────────────────────┐
  │ FrameRecordHeader (15 字节)  │ frameIndex + timestampUs + flags + blockCount
  │ UniverseDataBlock × N        │
  │   ┌───────────────────────┐ │
  │   │ BlockHeader (4 字节)   │ │ universeIndex + dataType + dataLength
  │   │ DMX Data (512 字节)    │ │
  │   └───────────────────────┘ │
  └─────────────────────────────┘

文件尾 (可选)
  关联媒体文件名
```

---

## 5. 整体架构 (v1.2)

```
┌─────────────────────────────────────────────────────────┐
│                    main.cpp (CLI)                        │
└──────────────────────┬──────────────────────────────────┘
                       │
┌──────────────────────▼──────────────────────────────────┐
│                  RecorderEngine                          │
│                                                          │
│  Config: outputFile, syncSource, fps, universes          │
│          + outputTargets (多协议转发配置)                 │
│                                                          │
│  帧对齐 / 时间码同步 / DMX 变化检测 / 写文件              │
│                                                          │
│  内部只操作 LightFrame, 不知道用的什么协议                │
└──┬─────────────┬─────────────┬──────────────────────────┘
   │             │             │
   ▼             ▼             ▼
┌──────┐    ┌─────────┐   ┌──────────────┐
│Source│    │  Writer │   │  Sink 列表    │
│工厂  │    │         │   │ (fan-out)    │
└──┬───┘    └─────────┘   └──┬─────┬─────┘
   │                         │     │
   ▼                         ▼     ▼
 ArtNetSource            ArtNetSink NpuSink Dmx512Sink
 NpuSource                 │           │       │
 Dmx512Source               ▼           ▼       ▼
                         UDP 6454   UDP 9999   COM3
                      (解码器)  (MA NPU)  (灯具)

┌─────────────────────────────────────────────────────────┐
│  时间码同步子系统                                         │
│  ┌────────────────┐  ┌──────────────┐                   │
│  │ FFmpegDecoder  │  │ 内部时钟     │                   │
│  │ (视频帧时间戳)  │  │ (QElapsed)   │                   │
│  └────────────────┘  └──────────────┘                   │
└─────────────────────────────────────────────────────────┘
```

---

## 6. 边录边转发 (v1.1)

### 6.1 架构

RecorderEngine 每一帧写完文件后, **同步**发送到所有配置的 Sink:

```
帧周期触发
  │
  ▼
RecorderEngine.onPreviewTick()
  │
  ├─▶ ArtRecWriter.writeFrame()          ← 写文件
  │
  └─▶ OutputManager.sendMultipleUniverses()   ← 转发 (可选)
        │
        ├─▶ ArtNetSender.sendMultipleUniverses()  ──▶ UDP 6454 → 解码器
        ├─▶ NpuSink.sendFrame()                    ──▶ UDP 9999 → MA NPU
        └─▶ Dmx512Sender.sendFrame()               ──▶ COM3 → DMX King → 灯具
```

### 6.2 转发目标配置

每个目标独立配置:

| 字段 | 说明 |
|------|------|
| type | ArtNet / DMX512 / NPU |
| artNetIp:port | ArtNet 目标 (可多目标 fan-out) |
| dmxPortName | DMX512 串口名 (COM3, /dev/ttyUSB0) |
| filterUniverses | 空=全部, 否则只转发指定 Universe |
| enabled | 可动态启停 |

### 6.3 命令行示例

```bash
# 录同时转发给另一台 ArtNet 解码器
artnet_recorder -o show.artrec -u "0,1,2,3" --artnet-forward 192.168.1.100

# 多目标 + Universe 过滤
artnet_recorder -o show.artrec -u "0,1,2,3" \
    --artnet-forward 192.168.1.100 \
    --artnet-forward 192.168.1.101:6455 \
    --artnet-forward-univ "0,1"

# DMX512 串口驱动
artnet_recorder -o show.artrec -u "0,1,2" --dmx-port COM3

# 全部一起
artnet_recorder -o show.artrec -s video -m show.mp4 -u "0,1,2,3" \
    --artnet-forward 192.168.1.200 \
    --dmx-port COM3
```

---

## 7. 时间码同步

### 7.1 三种同步模式

| 模式 | 说明 | 来源 |
|------|------|------|
| InternalClock | 内部系统时钟 | QElapsedTimer |
| VideoFile | 视频文件帧时间戳 | FFmpeg `frame->pts * time_base` |
| AudioFile | 音频文件 LTC | 预留 |

### 7.2 SMPTE 时间码格式

24fps / 25fps / 29.97fps (drop-frame) / 30fps

---

## 8. 录制主循环 (简化)

```
onPreviewTick()  (每帧周期触发)
  │
  ├─ calculateTargetFrameIndex()
  │     ├─ Video 模式: m_decoder->decodeNextFrame() → pts → targetFrame
  │     └─ Internal 模式: (now - start) / interval → targetFrame
  │
  ├─ while (lastFrame < targetFrame):
  │     ├─ 从 m_universeCache 取最新 DMX 数据
  │     ├─ 检测变化 (与 m_prevUniverseSnapshot 比较)
  │     ├─ m_writer->writeFrame(...)
  │     └─ 如有转发 → m_sink.sendFrame(...)
  │
  └─ 周期状态输出
```

---

## 9. 关键设计决策

### 9.1 协议抽象层 (v1.2)
- **IProtocolSource 继承 QObject**, 因为需要 Qt 信号槽 (`frameReceived`)
- **IProtocolSink 不继承 QObject**, 纯虚接口, 上层直接调 `sendFrame()`
- **谁解析帧头**: Source 内部负责, LightFrame 已经是协议无关的数据
- **为什么包装现有 ArtNetReceiver**: 不重写底层, 只是加一层适配器

### 9.2 DMX512 BREAK 发送 (v1.1, v1.3 修订)
- **Windows**: `EscapeCommFunction(h, SETBREAK/CLRBREAK)` 硬件 BREAK
- **Linux/macOS**: `ioctl(fd, TIOCSBRK/TIOCCBRK)` 硬件 BREAK —— 弃用早期方案 `tcsendbreak(fd, 0)`: POSIX 规定 duration=0 时 BREAK 固定约 0.25s, 超 DMX 规范 ~2700 倍
- **回退**: 写 2 字节 0x00 + 延时模拟 (非连续低电平, 仅兜底); 硬件 API 失败自动降级并记住状态, 换串口后重新探测
- **延时**: 一律 QPC/CLOCK_MONOTONIC 忙等 (`preciseDelayUs`), 不用 Sleep/usleep (定时器精度 ~15.6ms 会破坏 100μs 时序)
- 详见 §3.3.1; 不同 USB-DMX 设备对 BREAK 支持程度不同, 真机建议示波器验证波形

### 9.3 Universe 编码
- ArtNet: NetSubUni (7+4+4 bit)
- NPU: 0-255 原始编号
- LightFrame: **两种都存** (`universe` ArtNet编码 + `universeRaw` 原始号)

---

## 10. 命令行参数总览

### 基础录制
| 参数 | 说明 | 默认 |
|------|------|------|
| `-o --output` | 输出 .artrec 文件 | 必需 |
| `-m --mode` | record / verify | record |
| `-s --sync` | internal / video / audio | internal |
| `--media` | 媒体文件路径 | - |
| `-u --universe` | Universe 列表, 逗号分隔 | 0,1,2,3 |
| `-f --fps` | 帧率 (24/25/29.97/30/60) | 30 |
| `-d --duration` | 最大秒数, 0=不限 | 0 |
| `-p --port` | ArtNet 监听端口 | 6454 |

### 协议 (v1.2)
| 参数 | 说明 | 默认 |
|------|------|------|
| `--input-protocol` | 输入协议: artnet / npu / dmx512 | artnet |
| `--input-port` | 输入端口 (NPU 用 9999) | artnet端口 |
| `--input-serial` | DMX512 输入串口 | - |

### 转发 (v1.1)
| 参数 | 说明 | 默认 |
|------|------|------|
| `--artnet-forward IP[:PORT]` | ArtNet 转发目标 (可多次) | - |
| `--artnet-forward-univ` | 转发过滤 Universe | 全部 |
| `--dmx-port` | DMX512 输出串口 | - |
| `--dmx-baud` | DMX512 波特率 | 250000 |
| `--dmx-universe` | DMX512 输出 Universe | 第一个 |

---

## 11. 后续扩展

| 方向 | 状态 | 说明 |
|------|------|------|
| sACN (E1.31) | 预留 | Source/Sink 接口已就绪, 实现直接继承 |
| RDM 完整支持 | 部分 | ArtNetReceiver 已嗅探 RDM, 录制器只标记 hasRdm |
| MIDI 时间码 (MTC) | 待实现 | FFmpeg + 或独立 midi 库 |
| LTC 音频时间码 | 待实现 | 从音频文件解析 LTC 时间码 |
| 多 Sink 并发优化 | 可扩展 | 目前同步 fan-out, 高频下可改异步队列 |
| 多 Universe DMX512 | 可扩展 | 多串口或单串口多路 (需要硬件) |
| QML/Qt Widgets GUI | 待实现 | 基于 CLI 功能之上层 GUI |

---

## 12. 参考标准

| 标准 | 说明 |
|------|------|
| Art-Net v1.4/4 | UDP/IP 灯光控制网络协议 |
| DMX512 ANSI E1.11 | 512 通道串行数字传输 |
| RDM ANSI E1.20 | 远程设备管理 |
| MA NPU / Ma-Net2 | MA Lighting 专有网络协议 (UDP 9999) |
| SMPTE ST 12M | 时间码标准 |

// MaNet2Source.h - grandMA2 MA-Net2 (真实协议, 组播) DMX 接收源
//
// 协议实证 (cap.pcapng 60s 黑场 + cap2.pcapng 含推子动作, grandMA2 onPC .25 + 真实 NPU .98):
//   - 会话通道: UDP 组播 236.4.0.0:29998 (Session/设备管理)
//   - 数据通道: UDP 组播 236.4.0.4~236.4.0.7:29999 (0x0092 DMX 数据, 仅这 4 组)
//   - 236.4.0.2: 0x0090/0x0091 纯头同步 + 0xC097/0x4098 zlib 压缩大块 (body 起 78 01), 不解析
//   - 236.4.0.3: 0x00D2 组状态纯头包
//   - 统一 48 字节包头 (见 Header): 数值字段小端, IP 字段网络字节序 (线上 c0 a8 01 62 = 192.168.1.98)
//   - 设备登记: NPU 周期发送 Presence(0x0080, 224B, 含设备名/MAC/IP) 到会话组,
//     并以 PresenceBroadcast(0x3f80) 广播供发现; 控台以 0x0085/0x0086 增删 Session 设备
//     (0x0082/0x0085/0x0086/0x008B 仅出现于配对/建会话阶段抓包, 稳态抓包只有 0x0080/0x008C)
//   - DMX: 0x0092 body = [u16 bodyLen][10B 前导] + N 个 TLV 块
//     [u16 L][u8 type=0x01][u8 sub][数据 L-2 字节], 块总长 2+L, 精确闭合
//     前导 byte[7] (即包偏移 55) = universe 序号 0~7:
//       .0.4→uni0/1, .0.5→uni2/3, .0.6→uni4/5, .0.7→uni6/7 (每包单 universe)
//     sub 观测值: 黑场恒 0xFF; 活跃 universe 出现 E0/F0/F8/0F/07/80 等
//     (块内通道值布局尚未完全解码, 本类拼接 type=01 块数据作为 Universe 输出)
//   - NPU(.98) 也向 .0.4/.0.7 发 0x0092, 但其流编码不同且 TLV 不闭合:
//     本类仅接受控台 (role=0x01) 的 DMX 包
#ifndef MANET2_SOURCE_H
#define MANET2_SOURCE_H

#include "../protocol/IProtocolSource.h"
#include <QUdpSocket>
#include <QHostAddress>
#include <QElapsedTimer>
#include <QTimer>
#include <QSet>

namespace MaNet2 {

constexpr quint16 SESSION_PORT = 29998;   // 会话/设备管理通道
constexpr quint16 DATA_PORT    = 29999;   // DMX 数据通道
constexpr int     HEADER_SIZE  = 48;      // 统一包头长度
constexpr quint8  ROLE_CONSOLE = 0x01;    // 包头偏移4: 角色 (控台)
constexpr quint8  ROLE_NPU     = 0x02;    // 包头偏移4: 角色 (NPU 设备)

// 会话组播组与数据组播组基址
constexpr const char *SESSION_GROUP = "236.4.0.0";
constexpr const char *DATA_GROUP_BASE = "236.4.0.4";   // ~236.4.0.7 (仅 4 组承载 0x0092)
constexpr int DATA_GROUP_COUNT = 4;

// 报文类型 (包头偏移12, 小端 u16)
enum MsgType : quint16 {
    Presence            = 0x0080,   // 设备在场/登记 (224B: 名称/MAC/IP; 控台与 NPU 均周期发)
    DeviceQuery         = 0x0081,   // 控台对可疑设备的每秒轮询 (56B: o48=目标IP, o52=02000080; p60→.23/live91→.28 实证, .98 健康态从不受询 → 设备须回登记信息否则判红)
    JoinDevice          = 0x0082,   // 加入会话 (60B: NPU cmd 0x0f 请求 / 控台 cmd 0x02 回 ACK, 偏移48=目标IP)
    KeyExchangeAck      = 0x0083,   // 配对挑战/应答 136B (40/44=配对会话ID(会话计数器空间), 52=尝试计数, 56=被挑战设备MAC(应答方回显), 64=发送方自身MAC, 72=64B随机; 15.pcapng 实证: 点Add后控台主动挑战, 设备须应答完整64B随机)
    SessionAddDevice    = 0x0085,   // 控台将设备加入 Session (120B; 仅建会话阶段观测)
    SessionRemoveDevice = 0x0086,   // 控台将设备移出 Session (120B; 仅建会话阶段观测)
    PairingInfo         = 0x008A,   // 控台配对信息分发 (116B: show名+版本+密钥MD5+计数器40/44; p60 黄金: 成员须以 JOIN 0x0082 回显 40/44 应答, 否则风暴不止)
    PatchTable          = 0x008B,   // Universe 补丁表 (561/1457B; 仅建会话阶段观测)
    SessionInfo         = 0x008C,   // 控台 Session 心跳 (~0.5s, 含 show 名)
    DataSync            = 0x0090,   // 数据通道同步 (236.4.0.2, 48B 纯头)
    DataSync2           = 0x0091,   // 数据通道同步 (NPU 发, 236.4.0.2, 48B 纯头)
    DmxData             = 0x0092,   // DMX 数据 (236.4.0.4~7: 12B 前导 + TLV 块)
    DataHeartbeat93     = 0x0093,   // 数据通道心跳 (236.4.0.2, 77B; golden98 实证 .98 绿后每 100ms 一条)
    GroupStatus         = 0x00D2,   // 组状态 (236.4.0.3, 48B 纯头)
    CompressedDataA     = 0x4098,   // zlib 压缩大块 (236.4.0.2, body 起 78 01; 未解析)
    CompressedDataB     = 0xC097,   // zlib 压缩大块 (236.4.0.2, body 起 78 01; 未解析)
    PresenceBroadcast   = 0x3F80,   // NPU 发现广播 (224B, console 字段=255.255.255.255)
    JoinBroadcast       = 0x3F82,   // 加入会话广播 (60B: NPU cmd 0x0d, 头28=ffffffff)
    KeyExchange         = 0x3F83,   // 密钥交换/挑战 (136B: MAC+84B 随机数; NPU 启动配对阶段发)
    PingBroadcast       = 0x3F88,   // NPU 发现 ping (48B 纯头)
    Registration        = 0x3F89,   // 完整登记 (288B: 控台IP+show名+版本+MD5配对密钥+身份块; 会话变体 mt=0x0089)
};

/**
 * @brief 48 字节包头解析结果 (数值字段小端; IP 字段网络字节序, 解析后同 toIPv4Address())
 *
 * 偏移: 0 u32 发送者IP | 4 u8 角色 | 6 u16 flags(控台0x8008/NPU 0x8000)
 *       8 u16 seq     | 10 u16 group(0x0204控台/0x0102会话/0x0101广播)
 *       12 u16 msgType| 14 u16 subType(0x2400等) | 16 u32 timestamp
 *       28 u32 控台IP | 36 u32 标志(0xc1控台/0xa1NPU)
 */
struct Header {
    quint32 senderIp  = 0;
    quint8  role      = 0;
    quint16 flags     = 0;
    quint16 seq       = 0;
    quint16 group     = 0;
    quint16 msgType   = 0;
    quint16 subType   = 0;
    quint32 timestamp = 0;
    quint32 consoleIp = 0;
    quint32 flag36    = 0;
};

// ---- 静态解析/构造函数 (离线可测, 不依赖 socket) ----
// 解析 48B 包头; 长度不足返回 false
bool parseHeader(const QByteArray &pkt, Header &out);
// 从 Presence/PresenceBroadcast 报文提取设备名 (偏移 0x45: u8 名称长 + 名称); 失败返回 false
bool parsePresenceName(const QByteArray &pkt, QString &name);
// 从 SessionInfo(0x008C) 提取 show 名 (偏移 52: u16 大端字段长 + UTF8, NUL 截断); 失败返回 false
bool parseSessionInfo(const QByteArray &pkt, QString &showName);
// 解析 0x0092 数据报文: payload=包[48:] = [u16 bodyLen][10B 前导] + TLV 块
// [u16 L][u8 type=0x01][u8 sub][数据 L-2B]; sub=0xFF 数据按 17B 组剥离状态字节
// ([状态][16 值], 控台线上实证) 后拼接; sub!=0xFF 观测块原样拼接;
// TLV 越界即停止 (NPU 流不闭合, 调用方应先用 role=控台 过滤);
// blockCount/firstLen 可选输出块数与首块 L (校准用)
QByteArray extractDmx(const QByteArray &payload, int *blockCount = nullptr, quint16 *firstLen = nullptr);
// 从 0x0092 payload 提取 universe 序号 (前导 byte[7], 0~7); payload 过短返回 0xFF
quint8 extractUniverse(const QByteArray &payload);
// 构造 Presence(登记)/PresenceBroadcast(发现) 报文: 以真实 NPU (.98) 224B 抓包模板打身份补丁
// (selfIp/consoleIp 为 toIPv4Address() 主机序数值; 其余能力/版本字段与真实 NPU 逐字节一致)
QByteArray buildPresence(quint32 selfIp, const QString &deviceName, const QByteArray &mac6,
                         quint16 seq, quint32 timestamp, bool broadcast, quint32 consoleIp,
                         quint32 ctr40 = 0, bool paired = false,
                         quint32 instanceId = 0, quint32 uptimeSec = 0);
// 构造 Join 加入会话请求 (60B): broadcast=true → 0x3F82; false → 0x0082 会话变体。
// cmd 为递增命令计数器 (真实 .98 观测 0x16 起每命令 +1), 仅打 selfIp/seq/consoleIp/cmd 补丁;
// ctr40 = 控台会话计数器 (30/s, 30.pcapng 实证 .98 所有会话包 40/44 均回此空间计数)
QByteArray buildJoin(quint32 selfIp, quint32 consoleIp, quint16 seq, quint32 cmd, bool broadcast,
                     quint32 ctr40 = 0, bool ackVariant = false);
// 构造 PingBroadcast (48B 纯头 0x3F88, 头28=ffffffff): 被移出会话后随 Presence 广播重发
QByteArray buildPing(quint32 selfIp, quint16 seq, quint32 cmd40);
// 构造 KeyExchange (136B 0x3F83): 偏移 68 起 68B 随机挑战数 (每次发送重新生成)
QByteArray buildKeyExchange(quint32 selfIp, const QByteArray &mac6, quint16 seq, quint32 ts,
                            const QByteArray &rand68);
// 0x0083/0x3F83 挑战应答 (136B, bcform.pcapng 绿态逐字节实证): 回显挑战包, 应答头统一为
// NPU 广播身份形态: 0=自身IP、4=role 02、10-11=grp 01 01、16=时基0、28=ffffffff、
// 32=ff 00 00 01、36=a1、64=自身MAC; 其余全回显 (repair29 实证旧自造头致 SESS_ADD 死锁)
QByteArray buildKeyExchangeSession(quint32 selfIp, const QByteArray &mac6,
                                   const QByteArray &challenge);
// 构造 Registration (288B): broadcast=true → 0x3F89(头28=ffffffff); false → 0x0089 会话变体。
// 含控台IP(48)/show名(54, 52=u16大端长度)/版本(72, 固定 3.3.4.3)/配对密钥 MD5(password)(76, 16B)/
// 登记计数(104)/设备名(124)/MAC(160)/selfIp(168)/EUI-64(184)
QByteArray buildRegistration(quint32 selfIp, quint32 consoleIp, const QString &deviceName,
                             const QString &showName, const QByteArray &mac6,
                             quint16 seq, quint32 ts, quint32 regCount, const QByteArray &key16,
                             bool broadcast, quint32 instanceId = 0, quint32 uptimeSec = 0,
                             quint8 slot = 0x01);
// 构造数据通道心跳 (48B 纯头 0x0091 → 236.4.0.2; 666.pcapng .98 稳态逐字节模板, 每 ~0.4s 一条)
QByteArray buildDataHeartbeat(quint32 selfIp, quint32 consoleIp, quint32 ts, quint32 ctr);
// 构造数据通道同步 (48B 纯头 0x0090 → 236.4.0.2; 30.pcapng .98 入会后黄金样本, 44=伴随计数)
QByteArray buildDataSync(quint32 selfIp, quint32 consoleIp, quint32 ctr);
// 构造数据通道心跳 0x0093 (77B → 236.4.0.2; golden98 .98 绿态每 100ms 逐字节模板):
// 动态字段仅 24~27 计数(每包+2) 与 40/44 会话计数(每包+3), seq 恒 0x1d, ts 恒 1
QByteArray buildDataHeartbeat93(quint32 selfIp, quint32 consoleIp, quint32 ctr24, quint32 ctr40);
// 构造 0x4098 密钥同步包 (309~314B → 236.4.0.2:29999; golden98 .98 绿态 1/s 三模板轮换重放):
// 48B 头补丁 o0=自身IP/o16=+1s 计数/o24=+2s 计数/o28=控台IP/o40·44=+30s 计数;
// body 密文语义未知 (控台与 .98 前缀相同 `7801 6366616666636060 e006`, 疑 XOR keystream) → 重放原始抓包
QByteArray buildKeySync4098(quint32 selfIp, quint32 consoleIp, quint32 ctr16, quint32 ctr24,
                             quint32 ctr40, int variant);
// 构造 DMX 数据 (0x0092 → 236.4.0.(4+uni/2)): 48B 头 + [u16 bodyLen][10B 前导 b7=uni] +
// 单 TLV 块 [u16 L=组数据+2][01][FF][每 16 通道一组 0xFF 状态+值] (与 extractDmx 解析互逆)
QByteArray buildDmxData(quint32 selfIp, quint32 consoleIp, quint32 ts, quint32 ctr,
                        quint8 universe, const QByteArray &channels);
}

/**
 * @brief grandMA2 MA-Net2 组播接收源
 *
 * 职责: 加入 236.4.0.0:29998 + 236.4.0.4~7:29999 组播组, 解析 48B 头,
 *       从控台 0x0092 报文提取 DMX 帧 (universe = 基址 + 前导 byte[7]);
 *       可选周期发送 Presence, 模拟 NPU 登记进控台 Session (便于控台侧可见)。
 */
class MaNet2Source : public IProtocolSource {
    Q_OBJECT
public:
    explicit MaNet2Source(QObject *parent = nullptr);
    ~MaNet2Source() override;

    ProtocolType protocolType() const override { return ProtocolType::Npu; }
    QString protocolName() const override { return "MA MA-Net2 (组播 29998/29999)"; }

    // params.localBindAddress: 绑定/组播出口网卡 IP (建议显式指定, 空=系统默认)
    // params.localPort: 忽略 (MA-Net2 端口为协议固定值 29998/29999)
    bool start(const ConnectionParams &params) override;
    void stop() override;
    bool isRunning() const override;
    void setFilterUniverses(const QList<quint16> &universes) override;
    quint64 framesReceived() const override;

    // 主动登记: 每 1s 向会话组发 Presence + 广播 PresenceBroadcast,
    // 使控台 Setup→MA-Net2 设备列表出现本机 (可被拉入 Session)
    void setAnnounceEnabled(bool on);
    bool announceEnabled() const { return m_announceOn; }
    void setDeviceName(const QString &name) { m_deviceName = name; }
    QString deviceName() const { return m_deviceName; }
    // 覆盖 Presence/Join 载荷中的 MAC (6B): 控台可能校验 MA Lighting OUI (a0:ad:9f),
    // 默认取本机网卡 MAC; 须在 start() 前调用
    void setMacAddress(const QByteArray &mac6) { m_mac6 = mac6; m_macOverride = true; }
    // 配对密码: Registration/REG_REPLY 密钥字段 = MD5(密码) 16B。
    // 控台未设配对密码时留空即可 (默认 MD5("")), 须与控台 Setup 里的配对密码一致; 在 start() 前调用
    void setPairingPassword(const QString &password);
    // 目标控台 IP: 设定后 Presence/Join 会话变体的控台字段与单播目的从启动即用该值,
    // 不必等首个控台报文到达才学到; 留空 = 纯自学。实际学到不同控台时自动切换为真实控台。
    // 须在 start() 前调用
    void setConsoleHintIp(const QString &ip) { m_consoleHintIp = QHostAddress(ip).toIPv4Address(); }
    void setUniverseBase(quint16 base) { m_universeBase = base; }   // universe 序号 0 对应的 universe 号
    quint16 universeBase() const { return m_universeBase; }

    enum class State { Idle, ConsoleSeen, InSession, Receiving };
    State state() const { return m_state; }
    QString stateName() const;

    quint64 sessionPackets() const { return m_sessionPackets; }
    quint64 dataPackets() const { return m_dataPackets; }
    quint64 heartbeats() const { return m_heartbeats; }
    QList<quint16> subscribedUniverses() const;
    QString consoleAddress() const { return m_consoleAddr.toString(); }
    QString showName() const { return m_showName; }

signals:
    // 校准用: 每个入包一行摘要 ("RX 0x0092 len=1460 src=192.168.1.25 group=236.4.0.5 ...")
    void packetLogged(const QString &line);

private:
    void onSessionReadyRead();
    void onDataReadyRead();
    void handleSessionPacket(const QByteArray &pkt, const QHostAddress &peer, quint16 peerPort);
    void handleDataPacket(const QByteArray &pkt, const QHostAddress &dstGroup);
    void sendAnnounce();
    void publishDataChannel(quint32 ts);   // 数据通道周期发布 (0x0091 心跳 + 0x0092 静态 DMX)
    void sendDataHeartbeat93();            // 0x0093 数据通道心跳 (100ms, 仅入会后)
    void sendKeySync4098();                // 0x4098 密钥同步 (1s, 仅配对后; golden98 .98 绿态节奏)
    void joinGroups(QUdpSocket *sock, const QStringList &groups);

    QUdpSocket *m_sessionSock = nullptr;
    QUdpSocket *m_dataSock = nullptr;
    bool m_running = false;
    bool m_announceOn = false;
    QTimer *m_announceTimer = nullptr;
    QTimer *m_hb93Timer = nullptr;
    QTimer *m_ks4098Timer = nullptr;
    State m_state = State::Idle;

    QString m_deviceName = QStringLiteral("Virtual NPU");
    QByteArray m_pairKey16;   // MD5(配对密码), 构造时初始化为 MD5("")
    quint16 m_universeBase = 0;
    quint16 m_seq = 1;
    quint32 m_cmd = 0x16;           // Join 命令计数器 (真实 .98 观测: 每命令 +1, 起始值任意)
    quint32 m_lastSessAddCmd = 0;   // 最近一次 SESS_ADD o108 (重发期间每条都应答)
    quint32 m_lastJoinCmd = 0xFFFFFFFFu; // 最近已应答的控台 0x0082 join cmd (同值去重)
    qint64 m_lastPatchAckMs = -1000; // PATCH 应答节流时刻 (bcform: 每 50ms burst 只答 1 条)
    quint32 m_cmd40 = 0x0005794c;   // Join 偏移40/44 伴随计数器 (同样每命令 +1)
    quint32 m_regCount = 1;         // Registration 偏移104 登记计数 (每次 +1)
    bool m_pairPending = false;     // 已应答 0x0083 挑战、待首个 SESS_ADD 用广播变体应答
    bool m_memberConfirmed = false; // 收到针对本机的 SESS_ADD=成员; 仅凭收到组播数据不算 (tx_log41: 误判致停广播, 设备从列表消失)
    bool m_pairInfoSeen = false;    // 收到过 0x008a 会话密钥分发 = 真正配对完成; Presence 状态位 o10-11 依此切换 (.98 灰态实证 01 01, 绿态 02 01)
    bool m_patchReceived = false;   // 入会窗口内尚未收到 PATCH 时, 008a 应答用普通 0101 模板 (golden98: d9→0101, PATCH 后 db→0201)
    quint8 m_npuSlot = 0x01;        // 控台在 SESS_ADD o96 分配的 NPU 槽位; REG o96 必须回显
                                    // (golden98: SESS_ADD o96=01→.98 REG o96=01; repair48: .68 发 00→.98 答 00,
                                    //  .29 写死 01 与分配 00 不符 → REG 被拒、0081 轮询不止判红)
    qint64 m_lastReregMs = -10000;  // REREGISTER 风暴节流 (5s)
    quint32 m_consoleCtr = 0;       // 控台会话计数器 (包 40/44, ~30/s; 30.pcapng 实证)
    quint32 nextCtr() { return ++m_consoleCtr; }
    // 设备实例 ID (Presence o200 / REG o264): 真实 .98 每次开机随机、全链路恒定 (repair24:
    // 同次开机 bb01791a; 30.pcapng 6402cf19)。我方三个模板曾各带不同值 → 控台判可疑设备,
    // 0081 轮询不止、永不 SESS_ADD。启动时随机一次, 所有包共用。
    quint32 m_instanceId = 0;
    quint32 uptimeSec() const { return quint32(m_clock.isValid() ? m_clock.elapsed() / 1000 : 0) + 1; }
    quint32 m_dataCtr = 0x00034cee; // 数据通道偏移40/44 帧计数 (666 .98 观测 ~+5/s, 起始值任意)
    quint32 m_hb93Ctr24 = 0x4c1;    // 0x0093 偏移24 计数 (golden98 实证每包 +2)
    quint32 m_hb93Ctr40 = 0x7986;   // 0x0093 偏移40/44 计数 (golden98 实证每包 +3)
    quint32 m_ksCtr16 = 4;          // 0x4098 偏移16 计数 (golden .98 实证 +1/s)
    quint32 m_ksCtr24 = 0x20f;      // 0x4098 偏移24 计数 (golden .98 实证 +2/s)
    quint32 m_ksCtr40 = 0x2b5b;     // 0x4098 偏移40/44 计数 (golden .98 实证 +30/s, 起始值取 .98 观测值)
    int m_ksVariant = 0;            // 0x4098 密文模板轮换下标 (mod 3)
    int m_pairRounds = 0;           // 已发送的配对爆发轮数 (KeyExchange/Registration)
    quint32 m_localIp = 0;
    quint32 m_consoleIp = 0;
    quint32 m_consoleHintIp = 0;    // UI 指定的目标控台 IP (start 时作为 m_consoleIp 初值)
    QHostAddress m_consoleAddr;
    QString m_showName;
    QByteArray m_mac6;
    QByteArray m_consoleMac6;       // 从控台 Presence 偏移100 学到的控台 MAC (0x0083 应答目标用)
    quint32 m_lastPairId = 0;       // 最近已应答的 0x0083 配对会话ID (去重, 每周期只答一次)
    bool m_macOverride = false;

    QList<quint16> m_filterUniverses;
    bool m_filterEnabled = false;
    QSet<quint16> m_universesSeen;

    quint64 m_sessionPackets = 0;
    quint64 m_dataPackets = 0;
    quint64 m_heartbeats = 0;
    quint64 m_frames = 0;
    QElapsedTimer m_clock;
};

#endif // MANET2_SOURCE_H

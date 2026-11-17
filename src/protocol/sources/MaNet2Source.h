// MaNet2Source.h - grandMA2 Ma-Net2 NPU 设备模拟 (真控台握手+DMX接收)
//
// 设计: 本机扮演一个"假 NPU" (grandMA2 的网络 DMX 设备), 监听标准端口 8837。
//       真实 MA2 控制台发现/连接/订阅本设备后, 会主动推送 Stream (0x0400)
//       数据包, 本类解析出 DMX 并 emit frameReceived, 供上层录制。
//       与 NpuSource (简化版被动接收) 的区别: 本类实现完整握手应答状态机。
#ifndef MANET2_SOURCE_H
#define MANET2_SOURCE_H

#include "../protocol/IProtocolSource.h"
#include <QUdpSocket>
#include <QHostAddress>
#include <QElapsedTimer>
#include <QTimer>
#include <QSet>
#include <QHash>

namespace MaNet2 {
constexpr quint16 DEFAULT_PORT = 8837;          // Ma-Net2 标准 UDP 端口
constexpr quint16 HEADER_MAGIC = 0x7000;        // 包头前 2 字节常量 (小端: 00 70)
constexpr int     HEADER_SIZE  = 32;
// 包头偏移 (全部小端):
//  0  u16 magic 0x7000       2  u16 整包字节数(含头)
//  4  u16 opcode             6  u16 flags (透传/置0)
//  8  u32 sequence          12  u32 source IPv4
// 16  u32 target IPv4       20  u32 replyTo (应答时=被应答包的 sequence)
// 24  u64 timestamp µs
enum PacketType : quint16 {
    Discover_Request  = 0x0100, Discover_Response = 0x0101,
    Connect_Request   = 0x0102, Connect_Response  = 0x0103,
    Subscribe_Request = 0x0104, Subscribe_Response= 0x0105,
    Unsubscribe_Request = 0x0106, Unsubscribe_Response = 0x0107,
    Heartbeat_Request = 0x0108, Heartbeat_Response= 0x0109,
    Device_Request    = 0x010A, Device_Response   = 0x010B,
    DeviceWrite_Request = 0x010C, DeviceWrite_Response = 0x010D,
    Stream_Request    = 0x010E, Stream_Response   = 0x010F,
    Timecode_Request  = 0x0110, Timecode_Response = 0x0111,
    Stream            = 0x0400,   // 控制台推送的 DMX 数据
};
}

/**
 * @brief grandMA2 Ma-Net2 NPU 设备模拟源
 *
 * 握手流程: Discover → Connect → Subscribe → 控制台持续推送 Stream(0x0400)。
 * 每个入包/出包通过 packetLogged 输出 hex 摘要行, 供与真机校准协议细节。
 */
class MaNet2Source : public IProtocolSource {
    Q_OBJECT
public:
    explicit MaNet2Source(QObject *parent = nullptr);
    ~MaNet2Source() override;

    ProtocolType protocolType() const override { return ProtocolType::Npu; }
    QString protocolName() const override { return "MA Ma-Net2 (NPU 模拟)"; }

    bool start(const ConnectionParams &params) override;  // bind localPort?:8837
    void stop() override;
    bool isRunning() const override;
    void setFilterUniverses(const QList<quint16> &universes) override;
    quint64 framesReceived() const override;              // DMX 帧计数

    // 主动宣告: 每 1s 向 255.255.255.255:port 广播 Discover_Request,
    // 模拟真实 NPU2 设备上线行为, 使控台 Setup→Network→NPU 能发现本机。
    // (广播地址/包格式为校准点, 未与真实 grandMA2 验证)
    void setAnnounceEnabled(bool on);
    bool announceEnabled() const { return m_announceOn; }

    enum class State { Idle, Discovered, Connected, Subscribed };
    State state() const;
    QString stateName() const;                            // 中文: 未连接/已发现/已连接/已订阅
    quint64 requestsReceived() const;
    quint64 responsesSent() const;
    quint64 heartbeats() const;
    QList<quint16> subscribedUniverses() const;

signals:
    // 校准用: 每个入包/出包一行 hex 摘要 ("RX 0x0100 len=42 seq=7 src=192.168.x.x:8837 0070...前64字节")
    void packetLogged(const QString &line);

private:
    void onReadyRead();
    void handlePacket(const QByteArray &pkt, const QHostAddress &peer, quint16 peerPort);
    // 构造应答包: 复制请求头布局, opcode=应答码, replyTo=请求 sequence, 新 sequence
    QByteArray buildResponse(quint16 opcode, quint16 replyTo, const QHostAddress &target,
                             quint32 targetIpHost, const QByteArray &payload) const;
    static QByteArray deviceInfoPayload();   // 设备信息块 (见 .cpp "payload 约定")
    bool parseStream(const QByteArray &pkt, LightFrame &out);

    void sendAnnounce();

    QUdpSocket *m_socket = nullptr;
    bool m_running = false;
    bool m_announceOn = false;
    QTimer *m_announceTimer = nullptr;
    quint16 m_listenPort = MaNet2::DEFAULT_PORT;
    State m_state = State::Idle;
    quint32 m_seq = 1;                        // 本机发包 sequence
    quint32 m_consoleIp = 0;                  // 已连接控制台 IPv4 (host order)
    quint32 m_localIp = 0;                    // 本机 IPv4 (host order), 写入包头 source 字段; 0.0.0.0 绑定时为 0
    QHostAddress m_consoleAddr;               // 应答目标 (单播回控制台)
    quint16 m_consolePort = 0;
    QList<quint16> m_filterUniverses; bool m_filterEnabled = false;
    QSet<quint16> m_subscribed;
    quint64 m_requests = 0, m_responses = 0, m_heartbeats = 0, m_frames = 0;
    QElapsedTimer m_clock;

    // 实现需要 (规格头未列): per-universe 512B 装配缓存 + 被过滤帧统计
    QHash<quint16, QByteArray> m_assembly;
    quint64 m_filteredFrames = 0;
};

#endif // MANET2_SOURCE_H

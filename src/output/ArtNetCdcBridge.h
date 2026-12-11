// ArtNetCdcBridge.h - Art-Net ArtDmx → COM(CDC) 原始包转发
#ifndef ARTNET_CDC_BRIDGE_H
#define ARTNET_CDC_BRIDGE_H

#include "../core/Common.h"
#include <QHostAddress>
#include <QObject>
#include <QByteArray>
#include <QList>
#include <QString>

class QUdpSocket;
class QSerialPort;

/**
 * @brief Art-Net → COM(CDC) 原始包转发
 *
 * 监听 UDP 端口, 收到 ArtDmx 数据报后把**完整原始包**
 * (18 字节固定头 + Length 字节 DMX 数据, 整包 20..530 字节, 无起始码)
 * 直接写入 CDC 串口.
 *
 * 与 Art-Net→DMX512 桥接的区别:
 *   - 不生成 BREAK/MAB, 串口按普通字节流 8N1 配置 (默认 115200);
 *   - 不重组/裁剪 DMX 帧, 原样转发 UDP 载荷, 由 CDC 接收端自行解析 ArtDmx.
 *
 * 抗积压: 串口待发字节超过 64KB 时丢弃新包, 避免内存无限增长.
 */
class ArtNetCdcBridge : public QObject {
    Q_OBJECT
public:
    struct Config {
        QString comPort;                 // 可留空 = 不写串口 (仅 UDP 转发/监视/落盘)
        qint32  baudRate = 115200;
        quint16 listenPort = ArtNet::DEFAULT_PORT;
        QString listenAddress = QStringLiteral("0.0.0.0");
        QList<quint16> universeFilter;   // 空 = 全部
        QString udpForwardAddress;       // 空 = 不转发; 单播 IP / 广播 / 组播组
        quint16 udpForwardPort = 0;      // 转发目标 UDP 端口 (地址非空时必填)
        bool replyPoll = true;           // 收到 ArtPoll 时按标准回复 ArtPollReply
    };

    explicit ArtNetCdcBridge(QObject *parent = nullptr);
    ~ArtNetCdcBridge() override;

    /** @brief 开始监听 (串口可选); 失败时返回 false 并经 errorOccurred 给出原因 */
    bool start(const Config &cfg);
    void stop();
    bool isRunning() const;

    quint64 packetsReceived() const { return m_rx; }
    quint64 packetsForwarded() const { return m_tx; }
    quint64 packetsDropped() const { return m_drop; }
    quint64 bytesForwarded() const { return m_bytes; }
    quint64 udpForwarded() const { return m_udpTx; }
    quint64 pollReplies() const { return m_pollTx; }

    /**
     * @brief 构造标准 ArtPollReply (239 字节, Art-Net 4 布局)
     * @param localIp   本机 IP (填入 IPAddr 与 BindIP 字段)
     * @param boundPort 监听端口 (填入 Port 与 BindPort 字段)
     * @return 应答包; Port1 声明为 output (0x40) 且正在接收数据 (0x80)
     * @note 布局依据 Art-Net 4 规范 / OLA 实现: ShortName@26, LongName@44,
     *       NodeReport@108, NumPorts@172, PortTypes@174, GoodOutput@182,
     *       Style@200, MAC@201, BindIP@207, BindIndex@211, Status2@212
     */
    static QByteArray buildArtPollReply(const QHostAddress &localIp, quint16 boundPort);

    /**
     * @brief 纯逻辑: 校验 ArtDmx 数据报并解析 Universe/Length
     * @param universe 输出 Universe (线性值, 可为 nullptr)
     * @param length   输出 DMX 数据字节数 (偶数 2..512, 可为 nullptr)
     * @return 合法 ArtDmx 返回 true
     * @note 协议依据: 18 字节固定头 + Length 字节数据, 整包 = 18 + Length (20..530),
     *       Length 必须为偶数 (2..512); 含起始码的旧 19+N 口径 (531B) 不再接受
     */
    static bool parseArtDmx(const QByteArray &packet, quint16 *universe = nullptr,
                            int *length = nullptr);

    /**
     * @brief 纯逻辑: 对未通过 parseArtDmx 的数据报给出具体失败原因
     *
     * 指明是哪一项检查失败 (包长/ID 头/OpCode/Length), 并附 OpCode 名称、
     * 声明长度、截断详情等, 便于定位非 ArtDmx 流量或畸形发送端.
     */
    static QString diagnosePacket(const QByteArray &packet);

signals:
    /// 收到合法 ArtDmx (已通过 Universe 过滤); dmx 为第 19 字节起的通道数据,
    /// rawPacket 为完整原始数据报 (供 ArtRec 逐包保存; 未指定串口时也可用)
    void packetReceived(quint16 universe, int length, const QByteArray &dmx,
                        const QByteArray &rawPacket);
    /// 原始包已成功写入 CDC 串口 (供实时输出监视)
    void packetForwarded(quint16 universe, int length, const QByteArray &dmx);
    void packetDropped(const QString &reason);
    void errorOccurred(const QString &message);
    void statusChanged(const QString &status);

private slots:
    void onReadyRead();

private:
    void release();   // 关闭并释放 socket/串口 (不改变统计)
    void sendPollReply(const QHostAddress &senderAddr);

    QUdpSocket *m_socket = nullptr;
    QSerialPort *m_serial = nullptr;
    Config m_cfg;
    QHostAddress m_fwdAddr;          // UDP 转发目标 (m_forwardEnabled 时有效)
    bool m_forwardEnabled = false;
    QHostAddress m_localIp;          // 本机 IP (ArtPollReply 携带)
    quint64 m_rx = 0;
    quint64 m_tx = 0;
    quint64 m_drop = 0;
    quint64 m_udpTx = 0;
    quint64 m_pollTx = 0;
    quint64 m_bytes = 0;
    qint64 m_udpFwdErrMs = 0;        // UDP 转发失败日志限流窗口
    qint64 m_pollErrMs = 0;          // ArtPollReply 失败日志限流窗口
};

#endif // ARTNET_CDC_BRIDGE_H

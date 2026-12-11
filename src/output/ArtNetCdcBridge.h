// ArtNetCdcBridge.h - Art-Net ArtDmx → COM(CDC) 原始包转发
#ifndef ARTNET_CDC_BRIDGE_H
#define ARTNET_CDC_BRIDGE_H

#include "../core/Common.h"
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
 * (Art-Net 头 + Length + 起始码 + N 通道, 共 19+N 字节) 直接写入 CDC 串口.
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
        QString comPort;                 // "COM5" / "/dev/ttyACM0"
        qint32  baudRate = 115200;
        quint16 listenPort = ArtNet::DEFAULT_PORT;
        QString listenAddress = QStringLiteral("0.0.0.0");
        QList<quint16> universeFilter;   // 空 = 全部
    };

    explicit ArtNetCdcBridge(QObject *parent = nullptr);
    ~ArtNetCdcBridge() override;

    /** @brief 打开串口并开始监听; 失败时返回 false 并经 errorOccurred 给出原因 */
    bool start(const Config &cfg);
    void stop();
    bool isRunning() const;

    quint64 packetsReceived() const { return m_rx; }
    quint64 packetsForwarded() const { return m_tx; }
    quint64 packetsDropped() const { return m_drop; }
    quint64 bytesForwarded() const { return m_bytes; }

    /**
     * @brief 纯逻辑: 校验 ArtDmx 数据报并解析 Universe/Length
     * @param universe 输出 Universe (线性值, 可为 nullptr)
     * @param length   输出 DMX 通道数 (1..512, 可为 nullptr)
     * @return 合法 ArtDmx 返回 true
     */
    static bool parseArtDmx(const QByteArray &packet, quint16 *universe = nullptr,
                            int *length = nullptr);

signals:
    /// 收到合法 ArtDmx (已通过 Universe 过滤); dmx 为第 19 字节起的通道数据,
    /// rawPacket 为完整原始数据报 (供 ArtRec 逐包保存)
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

    QUdpSocket *m_socket = nullptr;
    QSerialPort *m_serial = nullptr;
    Config m_cfg;
    quint64 m_rx = 0;
    quint64 m_tx = 0;
    quint64 m_drop = 0;
    quint64 m_bytes = 0;
};

#endif // ARTNET_CDC_BRIDGE_H

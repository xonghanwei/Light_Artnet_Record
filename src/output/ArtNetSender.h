// ArtNetSender.h - ArtNet ArtDMX 网络发送器 (用于转发到其他 ArtNet 节点)
#ifndef ARTNET_SENDER_H
#define ARTNET_SENDER_H

#include "../core/Common.h"
#include <QObject>
#include <QUdpSocket>
#include <QHostAddress>
#include <QList>
#include <QSet>
#include <cstdint>

#pragma pack(push, 1)
// ArtNet ArtDMX 包结构 (用于发包)
struct ArtNetDmxTxPacket {
    char     id[8] = {'A','r','t','-','N','e','t','\0'};
    uint16_t opCode = 0x5000;           // ArtDMX (小端, 规范如此)
    uint8_t  protVerHi = 0x00;          // 协议版本 (大端 0x000E = V1.4)
    uint8_t  protVerLo = 0x0E;
    uint8_t  sequence = 0;
    uint8_t  physical = 0;
    uint8_t  subUni = 0;                // d[14]: Universe 低 4 bit
    uint8_t  netSubNet = 0;             // d[15]: Net<<4 | SubNet
    uint8_t  lengthHi = 0x02;           // DMX 长度 (大端, 默认 512)
    uint8_t  lengthLo = 0x00;
    uint8_t  startCode = 0x00;          // d[18]: DMX 起始码 (0x00=DMX512, 规范要求)
    uint8_t  dmxData[512] = {0};        // d[19..]: 通道数据

    void setUniverse(uint16_t u) {
        // Art-Net V1.4 打包: d[14]=SubUni, d[15]=Net<<4|SubNet
        const uint8_t sub  = uint8_t(u & 0x0F);
        const uint8_t snet = uint8_t((u >> 4) & 0x0F);
        const uint8_t net  = uint8_t((u >> 8) & 0x7F);
        subUni    = sub;
        netSubNet = uint8_t((net << 4) | snet);
    }

    void setDmx(const uint8_t *data, int len = ArtNet::DMX_CHANNEL_COUNT) {
        if (len > ArtNet::DMX_CHANNEL_COUNT) len = ArtNet::DMX_CHANNEL_COUNT;
        lengthHi = uint8_t((len >> 8) & 0xFF);
        lengthLo = uint8_t(len & 0xFF);
        std::memcpy(dmxData, data, len);
    }
};
#pragma pack(pop)

class ArtNetSender : public QObject {
    Q_OBJECT
public:
    explicit ArtNetSender(QObject *parent = nullptr);
    ~ArtNetSender();
    
    /**
     * @brief 启动
     * @param localPort 本地绑定端口 (0=随机)
     * @return 成功返回true
     */
    bool start(quint16 localPort = 0);
    
    void stop();
    bool isRunning() const { return m_running; }
    
    /**
     * @brief 添加一个转发目标
     * @param ip 目标 IP ("255.255.255.255" 为广播)
     * @param port 目标 ArtNet 端口 (默认 6454)
     * @param universes 要转发的 Universe 编码列表 (空=全部)
     * @return 目标 ID (用于后续移除)
     */
    int addTarget(const QString &ip, quint16 port = ArtNet::DEFAULT_PORT,
                  const QList<quint16> &universes = {});
    
    bool removeTarget(int targetId);
    void clearTargets();
    int targetCount() const { return m_targets.size(); }
    
    /**
     * @brief 发送单个 Universe 的 DMX 数据到所有匹配目标
     * @param universe 编码后的 Universe
     * @param dmxData 512 字节 DMX 数据
     */
    void sendDmxFrame(quint16 universe, const QByteArray &dmxData);
    
    /**
     * @brief 发送多个 Universe 到所有目标 (fan-out)
     * @param universeData key=encoded universe
     */
    void sendMultipleUniverses(const QMap<quint16, QByteArray> &universeData);

    /** @brief 全部目标黑场: 覆盖配置的 Universe 与本次运行已输出过的 Universe */
    void blackout();
    
signals:
    void targetAdded(int id, const QString &ip, quint16 port);
    void targetRemoved(int id);
    void statusChanged(const QString &status);
    
private:
    struct Target {
        int id;
        QHostAddress address;
        quint16 port;
        QList<quint16> filterUniverses; // 空=全部
        quint64 packetsSent = 0;
    };
    
    bool universeMatches(const Target &t, quint16 universe) const;
    
    QUdpSocket *m_socket = nullptr;
    QList<Target> m_targets;
    bool m_running = false;
    int m_nextTargetId = 1;
    uint8_t m_sequenceCounter = 0;
    QSet<quint16> m_knownUniverses;
};

#endif // ARTNET_SENDER_H

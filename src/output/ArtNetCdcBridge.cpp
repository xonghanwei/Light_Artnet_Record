// ArtNetCdcBridge.cpp - Art-Net ArtDmx → COM(CDC) 原始包转发
#include "ArtNetCdcBridge.h"

#include <QUdpSocket>
#include <QSerialPort>
#include <QDateTime>
#include <QNetworkDatagram>
#include <QNetworkInterface>
#include <cstring>

namespace {
// 串口待发字节上限: 超过即丢弃新包, 防止 CDC 端读取慢时内存无限增长
constexpr qint64 kMaxSerialQueueBytes = 64 * 1024;

// 常见 Art-Net OpCode 名称, 用于诊断日志
QString opCodeName(quint16 op) {
    switch (op) {
    case 0x2000: return QStringLiteral("ArtPoll");
    case 0x2100: return QStringLiteral("ArtPollReply");
    case 0x2200: return QStringLiteral("ArtCommand");
    case 0x2A00: return QStringLiteral("ArtInput");
    case 0x3300: return QStringLiteral("ArtTimeCode");
    case 0x3B00: return QStringLiteral("ArtTodRequest");
    case 0x5000: return QStringLiteral("ArtDmx");
    case 0x5100: return QStringLiteral("ArtRdm");
    case 0x5200: return QStringLiteral("ArtSync");
    default:     return QStringLiteral("未知");
    }
}
} // namespace

ArtNetCdcBridge::ArtNetCdcBridge(QObject *parent) : QObject(parent) {}

ArtNetCdcBridge::~ArtNetCdcBridge() {
    release();
}

bool ArtNetCdcBridge::start(const Config &cfg) {
    stop();

    // 串口可选: 留空 = 不写串口 (仅 UDP 转发 / 实时监视 / ArtRec 落盘模式)
    const QString port = cfg.comPort.trimmed();

    // ---- 可选 UDP 转发目标: 校验地址/端口 ----
    m_forwardEnabled = false;
    m_fwdAddr.clear();
    if (!cfg.udpForwardAddress.trimmed().isEmpty()) {
        const QHostAddress fwd(cfg.udpForwardAddress.trimmed());
        if (fwd.isNull() || cfg.udpForwardPort == 0) {
            const QString err = tr("UDP 转发目标无效: %1:%2")
                                    .arg(cfg.udpForwardAddress.trimmed())
                                    .arg(cfg.udpForwardPort);
            emit errorOccurred(err);
            emit statusChanged(err);
            return false;
        }
        m_fwdAddr = fwd;
        m_forwardEnabled = true;
    }

    // ---- 打开 CDC 串口 (普通字节流 8N1, 无 BREAK 处理); 未指定则跳过 ----
    if (!port.isEmpty()) {
        auto *serial = new QSerialPort(this);
        serial->setPortName(port);
        serial->setBaudRate(cfg.baudRate);
        serial->setDataBits(QSerialPort::Data8);
        serial->setParity(QSerialPort::NoParity);
        serial->setStopBits(QSerialPort::OneStop);
        serial->setFlowControl(QSerialPort::NoFlowControl);
        if (!serial->open(QIODevice::WriteOnly)) {
            const QString err = tr("打开串口 %1 失败: %2").arg(port, serial->errorString());
            delete serial;
            release();
            emit errorOccurred(err);
            emit statusChanged(err);
            return false;
        }
        m_serial = serial;
    }

    // ---- UDP 监听 (与 Art-Net→DMX 桥接页一致的绑定/组播策略) ----
    QHostAddress bindAddr = QHostAddress::AnyIPv4;
    QHostAddress joinGroup;   // 非空 = 监听地址填的是组播组
    const QString ip = cfg.listenAddress.trimmed();
    if (!ip.isEmpty() && ip != QLatin1String("0.0.0.0")) {
        const QHostAddress specific(ip);
        if (specific.isNull()) {
            const QString err = tr("监听地址无效: %1").arg(ip);
            release();
            emit errorOccurred(err);
            emit statusChanged(err);
            return false;
        }
        const quint8 firstOctet = quint8(specific.toIPv4Address() >> 24);
        if (firstOctet >= 224 && firstOctet <= 239)
            joinGroup = specific;   // 组播组: 绑 Any + 加组
        else
            bindAddr = specific;
    }

    auto *socket = new QUdpSocket(this);
    if (!socket->bind(bindAddr, cfg.listenPort,
                      QUdpSocket::ShareAddress | QUdpSocket::ReuseAddressHint)) {
        const QString err = tr("绑定 UDP %1:%2 失败: %3")
                                .arg(bindAddr.toString())
                                .arg(cfg.listenPort)
                                .arg(socket->errorString());
        delete socket;
        release();
        emit errorOccurred(err);
        emit statusChanged(err);
        return false;
    }
    m_socket = socket;
    connect(socket, &QUdpSocket::readyRead, this, &ArtNetCdcBridge::onReadyRead);

    // Art-Net 标准组播 239.255.0.0: 未指定组播组时默认加入, 否则收不到控台组播包
    const QHostAddress group = joinGroup.isNull()
        ? QHostAddress(QStringLiteral("239.255.0.0")) : joinGroup;
    bool joined = false;
    if (bindAddr == QHostAddress::AnyIPv4) {
        joined = socket->joinMulticastGroup(group);
    } else {
        QNetworkInterface iface;   // 指定网卡 IP: 在该接口上加组
        for (const QNetworkInterface &ni : QNetworkInterface::allInterfaces()) {
            const auto entries = ni.addressEntries();
            for (const QNetworkAddressEntry &e : entries) {
                if (e.ip() == bindAddr) { iface = ni; break; }
            }
            if (iface.isValid()) break;
        }
        joined = iface.isValid() ? socket->joinMulticastGroup(group, iface)
                                 : socket->joinMulticastGroup(group);
    }

    m_cfg = cfg;
    m_cfg.comPort = port;
    m_rx = m_tx = m_drop = m_udpTx = m_bytes = 0;
    m_pollTx = 0;
    m_udpFwdErrMs = 0;
    m_pollErrMs = 0;

    // ArtPollReply 携带的本机 IP: 监听地址非 Any 时直接用, 否则取首个非环回 IPv4
    m_localIp = QHostAddress(m_cfg.listenAddress);
    if (m_localIp == QHostAddress::AnyIPv4) {
        for (const QHostAddress &a : QNetworkInterface::allAddresses()) {
            if (a.protocol() == QAbstractSocket::IPv4Protocol && !a.isLoopback()) {
                m_localIp = a;
                break;
            }
        }
    }
    QString statusMsg;
    if (m_serial) {
        statusMsg = tr("已监听 UDP %1:%2 → %3 @ %4 8N1 (%5)")
                        .arg(bindAddr.toString())
                        .arg(cfg.listenPort)
                        .arg(port)
                        .arg(cfg.baudRate)
                        .arg(joined ? tr("组播组 %1").arg(group.toString())
                                    : tr("组播组 %1 加入失败, 仅收单播/广播").arg(group.toString()));
    } else {
        statusMsg = tr("已监听 UDP %1:%2 → 未启用串口 (仅监视/转发/保存) (%3)")
                        .arg(bindAddr.toString())
                        .arg(cfg.listenPort)
                        .arg(joined ? tr("组播组 %1").arg(group.toString())
                                    : tr("组播组 %1 加入失败, 仅收单播/广播").arg(group.toString()));
    }
    if (m_forwardEnabled)
        statusMsg += tr("; UDP 转发 → %1:%2")
                         .arg(m_fwdAddr.toString()).arg(cfg.udpForwardPort);
    emit statusChanged(statusMsg);
    return true;
}

void ArtNetCdcBridge::stop() {
    const bool wasRunning = isRunning();
    release();
    if (wasRunning)
        emit statusChanged(tr("已停止"));
}

bool ArtNetCdcBridge::isRunning() const {
    return m_socket != nullptr;   // 串口可选, 以 UDP 监听为准
}

void ArtNetCdcBridge::release() {
    if (m_socket) {
        m_socket->disconnect(this);
        m_socket->close();
        m_socket->deleteLater();
        m_socket = nullptr;
    }
    if (m_serial) {
        m_serial->close();
        m_serial->deleteLater();
        m_serial = nullptr;
    }
}

bool ArtNetCdcBridge::parseArtDmx(const QByteArray &packet, quint16 *universe, int *length) {
    // ArtDmx 口径 (本项目协议依据): 18 字节固定头 + Length 字节 DMX 数据.
    // 头: 8(id) + 2(op) + 2(ver) + 1(seq) + 1(phys) + 1(subUni) + 1(net) + 2(length)
    // Length 为大端且必须为偶数 (2..512), 整包 = 18 + Length (20..530 字节), 无起始码.
    if (packet.size() < 18) return false;

    const auto *d = reinterpret_cast<const quint8 *>(packet.constData());
    if (std::memcmp(d, ArtNet::ID_STRING, 8) != 0) return false;
    if (quint16(d[8] | (d[9] << 8)) != ArtNet::OP_DMX) return false;

    const int len = int((d[16] << 8) | d[17]);   // Length 为大端, 仅计 DMX 数据字节数
    if (len < 2 || len > ArtNet::DMX_CHANNEL_COUNT || (len & 1) != 0) return false;
    if (packet.size() != 18 + len) return false; // 整包必须恰好 18 + Length

    if (universe) *universe = ArtNet::decodeUniverse(d);
    if (length)   *length = len;
    return true;
}

QString ArtNetCdcBridge::diagnosePacket(const QByteArray &packet) {
    const auto *d = reinterpret_cast<const quint8 *>(packet.constData());
    const int size = packet.size();

    // 诊断尽可能多读头部字段 (不完整包也可读出 ID/OpCode 的一部分)
    const bool idOk = size >= 8 && std::memcmp(d, ArtNet::ID_STRING, 8) == 0;
    const quint16 op = size >= 10 ? quint16(d[8] | (d[9] << 8)) : 0;

    if (size < 18) {
        if (idOk && size >= 10)
            return tr("包长 %1 < 18, ID 正确, OpCode=0x%2 (%3) — 疑似 Art-Net 控制包 (如 ArtPoll/ArtSync), 属正常活动")
                .arg(size).arg(op, 4, 16, QChar('0')).arg(opCodeName(op));
        if (idOk)
            return tr("包长 %1 < 18, ID 正确但包过短, 非 ArtDmx").arg(size);
        return tr("包长 %1 < 18, 非 ArtDmx").arg(size);
    }
    if (!idOk) {
        QString hex;
        for (int i = 0; i < 8; ++i)
            hex += QStringLiteral("%1 ").arg(d[i], 2, 16, QChar('0'));
        return tr("ID 头非 \"Art-Net\", 前 8 字节: %1").arg(hex.trimmed());
    }
    if (op != ArtNet::OP_DMX)
        return tr("OpCode=0x%1 (%2), 非 ArtDmx (0x5000)")
            .arg(op, 4, 16, QChar('0')).arg(opCodeName(op));

    const int len = int((d[16] << 8) | d[17]);
    if (len < 2 || (len & 1) != 0 || len > int(ArtNet::DMX_CHANNEL_COUNT))
        return tr("声明 Length=%1 无效 (须偶数, 2..512)").arg(len);
    if (size < 18 + len)
        return tr("载荷截断: 声明 Length=%1, 实际包长 %2 (整包需 %3)")
            .arg(len).arg(size).arg(18 + len);
    if (size == 19 + len)
        return tr("包长不匹配: 实际 %1 字节 (含起始码的旧口径 19+%2), 本工具按 18+%2 解析")
            .arg(size).arg(len);
    if (size > 18 + len)
        return tr("包长不匹配: 声明 Length=%1 → 整包应 %2, 实际 %3")
            .arg(len).arg(18 + len).arg(size);

    return tr("解析失败 (未识别原因)");   // 理论不可达
}

QByteArray ArtNetCdcBridge::buildArtPollReply(const QHostAddress &localIp, quint16 boundPort) {
    // 布局依据 Art-Net 4 规范 / OLA 实现 (artnet_reply_s, 从包头 10 字节头之后起):
    //   IP(4)@10 Port(2)@14 Vers(2)@16 Net(1)@18 Sub(1)@19 Oem(2)@20 UBEA(1)@22
    //   Status1(1)@23 EstaMan(2)@24 ShortName(18)@26 LongName(64)@44
    //   NodeReport(64)@108 NumPorts(2)@172 PortTypes(4)@174 GoodInput(4)@178
    //   GoodOutput(4)@182 SwIn(4)@186 SwOut(4)@190 SwVideo/Macro/Remote/Spare(4)@194
    //   Style(1)@200 MAC(6)@201 BindIP(4)@207 BindIndex(1)@211 Status2(1)@212
    //   filler(26)@213 → 总长 239 字节
    QByteArray r(239, '\0');
    auto *d = reinterpret_cast<quint8 *>(r.data());
    std::memcpy(d, ArtNet::ID_STRING, 8);
    d[8]  = 0x00; d[9] = 0x21;                        // OpCode 0x2100 (小端)
    const quint32 ip = localIp.protocol() == QAbstractSocket::IPv4Protocol
        ? localIp.toIPv4Address() : 0u;
    d[10] = quint8(ip >> 24); d[11] = quint8(ip >> 16);
    d[12] = quint8(ip >> 8);  d[13] = quint8(ip);
    d[14] = quint8(boundPort & 0xFF);                 // Port 小端 (6454 = 0x1936)
    d[15] = quint8(boundPort >> 8);
    d[16] = 0x01; d[17] = 0x00;                       // VersInfo 1.0
    d[18] = 0x7F;                                     // NetSwitch: 未绑定 (default)
    d[19] = 0x7F;                                     // SubSwitch: 未绑定 (default)
    d[20] = 0x00; d[21] = 0x00;                       // Oem 占位
    d[22] = 0x00;                                     // UBEA
    d[23] = 0x00;                                     // Status1
    d[24] = 0x41; d[25] = 0x4E;                       // EstaMan 'AN' 占位
    const QByteArray shortName = "LightRec-CDC";      // ≤18 字节
    std::memcpy(d + 26, shortName.constData(), qMin(shortName.size(), 17));
    const QByteArray longName = "LightRecorder Art-Net to CDC Bridge";   // ≤64 字节
    std::memcpy(d + 44, longName.constData(), qMin(longName.size(), 63));
    const QByteArray report = "#0001 [0000] LightRec CDC running";
    std::memcpy(d + 108, report.constData(), qMin(report.size(), 63));
    d[172] = 0x00; d[173] = 0x01;                     // NumPorts: hi, lo = 1
    d[174] = 0x40;                                    // Port1: output (bit6), DMX512
    // 178-181 GoodInput = 0 (无输入端口)
    d[182] = 0x80;                                    // Port1: 正在接收数据 (bit7)
    // 186-193 SwIn/SwOut = 0
    d[200] = 0x00;                                    // Style: StNode
    // 201-206 MAC 占位 0
    d[207] = d[10]; d[208] = d[11]; d[209] = d[12]; d[210] = d[13];   // BindIP
    d[211] = 0x01;                                    // BindIndex
    d[212] = 0x00;                                    // Status2
    return r;
}

void ArtNetCdcBridge::sendPollReply(const QHostAddress &senderAddr) {
    if (!m_socket) return;
    const QByteArray reply = buildArtPollReply(m_localIp, quint16(m_socket->localPort()));
    // 标准要求广播到 255.255.255.255:6454; 同时向查询者单播一份 (跨网段/广播被滤时可达)
    bool ok = false;
    if (m_socket->writeDatagram(reply, QHostAddress::Broadcast,
                                quint16(ArtNet::DEFAULT_PORT)) == reply.size())
        ok = true;
    if (!senderAddr.isNull()
        && m_socket->writeDatagram(reply, senderAddr,
                                   quint16(ArtNet::DEFAULT_PORT)) == reply.size())
        ok = true;
    if (ok) {
        ++m_pollTx;
        return;
    }
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (now - m_pollErrMs >= 1000) {
        m_pollErrMs = now;
        emit errorOccurred(tr("发送 ArtPollReply 失败: %1").arg(m_socket->errorString()));
    }
}

void ArtNetCdcBridge::onReadyRead() {
    if (!m_socket) return;

    while (m_socket->hasPendingDatagrams()) {
        const QNetworkDatagram datagram = m_socket->receiveDatagram();
        const QByteArray data = datagram.data();

        // ArtPoll 查询: 按标准回复 ArtPollReply, 不进入 ArtDmx 通道 (不计收包/丢弃)
        if (data.size() >= 10 && std::memcmp(data.constData(), ArtNet::ID_STRING, 8) == 0
            && quint16(quint8(data[8]) | (quint8(data[9]) << 8)) == ArtNet::OP_POLL) {
            if (m_cfg.replyPoll)
                sendPollReply(datagram.senderAddress());
            else {
                ++m_drop;
                emit packetDropped(tr("ArtPoll (应答未启用): %1").arg(diagnosePacket(data)));
            }
            continue;
        }

        ++m_rx;

        quint16 uni = 0;
        int len = 0;
        if (!parseArtDmx(data, &uni, &len)) {
            ++m_drop;
            const QString src = datagram.senderAddress().isNull()
                ? QStringLiteral("未知来源")
                : datagram.senderAddress().toString();
            emit packetDropped(tr("非 ArtDmx: %1, %2")
                                   .arg(src, diagnosePacket(data)));
            continue;
        }

        if (!m_cfg.universeFilter.isEmpty() && !m_cfg.universeFilter.contains(uni)) {
            ++m_drop;
            emit packetDropped(tr("Universe %1 不在过滤列表").arg(uni));
            continue;
        }

        // 已通过解析与过滤: 先通知接收侧 (实时输入与串口是否可用无关)
        // 通道数据自第 18 字节起 (18 字节固定头后直接跟随, 无起始码)
        const QByteArray dmx = data.mid(18, len);
        emit packetReceived(uni, len, dmx, data);

        // 可选 UDP 镜像转发: 独立于串口状态, 转发完整原始包
        if (m_forwardEnabled && m_socket) {
            if (m_socket->writeDatagram(data, m_fwdAddr, m_cfg.udpForwardPort) == data.size()) {
                ++m_udpTx;
            } else {
                // 失败按 1 行/秒限流, 避免网络断开时刷屏
                const qint64 now = QDateTime::currentMSecsSinceEpoch();
                if (now - m_udpFwdErrMs >= 1000) {
                    m_udpFwdErrMs = now;
                    emit errorOccurred(tr("UDP 转发 %1:%2 失败: %3")
                                           .arg(m_fwdAddr.toString())
                                           .arg(m_cfg.udpForwardPort)
                                           .arg(m_socket->errorString()));
                }
            }
        }

        // 串口可选: 未指定串口时不写串口, 也不计丢弃 (仅监视/转发/保存模式)
        if (m_cfg.comPort.isEmpty())
            continue;

        if (!m_serial || !m_serial->isOpen()) {
            ++m_drop;
            emit packetDropped(tr("串口未打开"));
            continue;
        }

        if (m_serial->bytesToWrite() > kMaxSerialQueueBytes) {
            ++m_drop;
            emit packetDropped(tr("串口发送缓冲积压超过 %1 字节").arg(kMaxSerialQueueBytes));
            continue;
        }

        const qint64 written = m_serial->write(data);
        if (written != data.size()) {
            ++m_drop;
            emit errorOccurred(tr("写入串口 %1 失败: %2")
                                   .arg(m_cfg.comPort, m_serial->errorString()));
            continue;
        }

        ++m_tx;
        m_bytes += quint64(written);
        emit packetForwarded(uni, len, dmx);
    }
}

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

    const QString port = cfg.comPort.trimmed();
    if (port.isEmpty()) {
        const QString err = tr("未指定目标 CDC 串口");
        emit errorOccurred(err);
        emit statusChanged(err);
        return false;
    }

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

    // ---- 打开 CDC 串口 (普通字节流 8N1, 无 BREAK 处理) ----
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
        emit errorOccurred(err);
        emit statusChanged(err);
        return false;
    }
    m_serial = serial;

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
    m_udpFwdErrMs = 0;
    QString statusMsg = tr("已监听 UDP %1:%2 → %3 @ %4 8N1 (%5)")
                            .arg(bindAddr.toString())
                            .arg(cfg.listenPort)
                            .arg(port)
                            .arg(cfg.baudRate)
                            .arg(joined ? tr("组播组 %1").arg(group.toString())
                                        : tr("组播组 %1 加入失败, 仅收单播/广播").arg(group.toString()));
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
    return m_socket && m_serial && m_serial->isOpen();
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

void ArtNetCdcBridge::onReadyRead() {
    if (!m_socket) return;

    while (m_socket->hasPendingDatagrams()) {
        const QNetworkDatagram datagram = m_socket->receiveDatagram();
        const QByteArray data = datagram.data();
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

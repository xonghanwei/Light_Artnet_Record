// ArtNetCdcBridge.cpp - Art-Net ArtDmx → COM(CDC) 原始包转发
#include "ArtNetCdcBridge.h"

#include <QUdpSocket>
#include <QSerialPort>
#include <QNetworkDatagram>
#include <QNetworkInterface>
#include <cstring>

namespace {
// 串口待发字节上限: 超过即丢弃新包, 防止 CDC 端读取慢时内存无限增长
constexpr qint64 kMaxSerialQueueBytes = 64 * 1024;
}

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
    m_rx = m_tx = m_drop = m_bytes = 0;
    emit statusChanged(tr("已监听 UDP %1:%2 → %3 @ %4 8N1 (%5)")
                           .arg(bindAddr.toString())
                           .arg(cfg.listenPort)
                           .arg(port)
                           .arg(cfg.baudRate)
                           .arg(joined ? tr("组播组 %1").arg(group.toString())
                                       : tr("组播组 %1 加入失败, 仅收单播/广播").arg(group.toString())));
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
    // 最短合法 ArtDmx: 8(id) + 2(op) + 2(ver) + 1(seq) + 1(phys) + 2(universe)
    //   + 2(length) + 1(start code) = 19 字节
    if (packet.size() < 19) return false;

    const auto *d = reinterpret_cast<const quint8 *>(packet.constData());
    if (std::memcmp(d, ArtNet::ID_STRING, 8) != 0) return false;
    if (quint16(d[8] | (d[9] << 8)) != ArtNet::OP_DMX) return false;

    const int len = int((d[16] << 8) | d[17]);   // Length 为大端, 仅计通道数
    if (len <= 0 || len > ArtNet::DMX_CHANNEL_COUNT) return false;
    if (packet.size() < 19 + len) return false;  // 截断包(声明的通道数超出实际载荷)

    if (universe) *universe = ArtNet::decodeUniverse(d);
    if (length)   *length = len;
    return true;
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
            emit packetDropped(tr("非 ArtDmx 或长度异常 (%1 字节)").arg(data.size()));
            continue;
        }

        if (!m_cfg.universeFilter.isEmpty() && !m_cfg.universeFilter.contains(uni)) {
            ++m_drop;
            emit packetDropped(tr("Universe %1 不在过滤列表").arg(uni));
            continue;
        }

        // 已通过解析与过滤: 先通知接收侧 (实时输入与串口是否可用无关)
        const QByteArray dmx = data.mid(19, len);
        emit packetReceived(uni, len, dmx, data);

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

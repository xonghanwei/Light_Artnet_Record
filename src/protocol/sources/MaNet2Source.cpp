// MaNet2Source.cpp - grandMA2 Ma-Net2 NPU 设备模拟 (真控台握手+DMX接收)
#include "MaNet2Source.h"
#include "../../core/Logger.h"
#include <QNetworkDatagram>
#include <QDateTime>
#include <algorithm>
#include <cstring>

namespace {

// ---- 小端读写辅助 ----
inline quint16 rdU16(const char *p) {
    return quint16(quint8(p[0]) | (quint16(quint8(p[1])) << 8));
}
inline quint32 rdU32(const char *p) {
    return quint32(quint8(p[0]))
         | (quint32(quint8(p[1])) << 8)
         | (quint32(quint8(p[2])) << 16)
         | (quint32(quint8(p[3])) << 24);
}
inline void putU16(QByteArray &b, quint16 v) {
    b.append(char(v & 0xFF));
    b.append(char((v >> 8) & 0xFF));
}
inline void putU32(QByteArray &b, quint32 v) {
    for (int i = 0; i < 4; ++i) b.append(char((v >> (8 * i)) & 0xFF));
}
inline void putU64(QByteArray &b, quint64 v) {
    for (int i = 0; i < 8; ++i) b.append(char((v >> (8 * i)) & 0xFF));
}

// payload 约定: [u16 len][bytes] 字符串块
inline void appendStringBlock(QByteArray &payload, const QString &text) {
    QByteArray bytes = text.toUtf8();
    putU16(payload, quint16(bytes.size()));
    payload.append(bytes);
}

} // namespace

MaNet2Source::MaNet2Source(QObject *parent)
    : IProtocolSource(parent) {
}

MaNet2Source::~MaNet2Source() {
    stop();
}

bool MaNet2Source::start(const ConnectionParams &params) {
    if (m_running) return false;

    m_socket = new QUdpSocket(this);
    connect(m_socket, &QUdpSocket::readyRead,
            this, &MaNet2Source::onReadyRead);

    quint16 port = params.localPort > 0 ? params.localPort : MaNet2::DEFAULT_PORT;
    QString bindAddr = params.localBindAddress.isEmpty() ? "0.0.0.0" : params.localBindAddress;

    m_filterUniverses = params.filterUniverses;
    m_filterEnabled = !params.filterUniverses.isEmpty();

    if (!m_socket->bind(QHostAddress(bindAddr), port,
                        QUdpSocket::ShareAddress | QUdpSocket::ReuseAddressHint)) {
        LOG_ERROR(QString("[MaNet2Source] 绑定失败 %1:%2 - %3")
            .arg(bindAddr).arg(port).arg(m_socket->errorString()));
        delete m_socket;
        m_socket = nullptr;
        return false;
    }

    m_running = true;
    m_state = State::Idle;
    m_seq = 1;
    m_consoleIp = 0;
    { const QHostAddress ba(bindAddr); m_localIp = ba.isNull() ? 0 : ba.toIPv4Address(); }
    m_consoleAddr = QHostAddress();
    m_consolePort = 0;
    m_subscribed.clear();
    m_assembly.clear();
    m_requests = 0;
    m_responses = 0;
    m_heartbeats = 0;
    m_frames = 0;
    m_filteredFrames = 0;
    m_listenPort = port;
    m_clock.start();

    if (m_announceOn) {
        sendAnnounce();   // 立即宣告一次, 之后定时器周期广播
        if (!m_announceTimer) {
            m_announceTimer = new QTimer(this);
            connect(m_announceTimer, &QTimer::timeout, this, &MaNet2Source::sendAnnounce);
        }
        m_announceTimer->start(1000);
    }

    LOG_INFO(QString("[MaNet2Source] 已启动监听 %1:%2 (NPU 模拟, %3)")
        .arg(bindAddr).arg(port)
        .arg(m_announceOn ? tr("主动宣告中, 等待控制台握手") : tr("被动等待控制台握手")));
    emit statusChanged(QString("Ma-Net2 listening on port %1").arg(port));

    return true;
}

void MaNet2Source::setAnnounceEnabled(bool on) {
    m_announceOn = on;
    if (!m_running) return;
    if (on) {
        sendAnnounce();
        if (!m_announceTimer) {
            m_announceTimer = new QTimer(this);
            connect(m_announceTimer, &QTimer::timeout, this, &MaNet2Source::sendAnnounce);
        }
        m_announceTimer->start(1000);
    } else if (m_announceTimer) {
        m_announceTimer->stop();
    }
}

// 模拟真实 NPU2 上线: 广播 Discover_Request + 设备信息, 让控台 NPU 设备列表能发现本机。
// 广播地址/包格式为校准点 (未与真实 grandMA2 验证), 见文件头注释。
void MaNet2Source::sendAnnounce() {
    if (!m_socket) return;
    QByteArray pkt = buildResponse(MaNet2::Discover_Request, 0,
                                   QHostAddress::Broadcast, 0xFFFFFFFF,
                                   deviceInfoPayload());
    ++m_seq;
    const qint64 sent = m_socket->writeDatagram(pkt, QHostAddress::Broadcast, m_listenPort);
    QString line = QString("TX ANNOUNCE %1 (255.255.255.255:%2 len=%3 seq=%4)")
        .arg(sent > 0 ? "已发送" : "失败")
        .arg(m_listenPort).arg(pkt.size()).arg(m_seq - 1);
    // 已登记控制台时再单播一份: 广播可能被交换机/防火墙拦截, 单播直达控台
    // (真实设备上"控台收不到广播"时的兜底宣告路径, 也便于本机回环校准)
    if (!m_consoleAddr.isNull()) {
        const qint64 u = m_socket->writeDatagram(pkt, m_consoleAddr, m_consolePort);
        line += QString(" | UC %1 %2:%3")
                    .arg(u > 0 ? "ok" : "fail").arg(m_consoleAddr.toString()).arg(m_consolePort);
    }
    emit packetLogged(line);
}

void MaNet2Source::stop() {
    if (!m_running) return;

    m_running = false;
    if (m_announceTimer) m_announceTimer->stop();
    if (m_socket) {
        m_socket->close();
        delete m_socket;
        m_socket = nullptr;
    }
    m_state = State::Idle;

    LOG_INFO(QString("[MaNet2Source] 已停止 (请求=%1 应答=%2 心跳=%3 DMX帧=%4)")
        .arg(m_requests).arg(m_responses).arg(m_heartbeats).arg(m_frames));
    emit statusChanged("Ma-Net2 stopped");
}

bool MaNet2Source::isRunning() const {
    return m_running;
}

void MaNet2Source::setFilterUniverses(const QList<quint16> &universes) {
    m_filterUniverses = universes;
    m_filterEnabled = !universes.isEmpty();
}

quint64 MaNet2Source::framesReceived() const {
    return m_frames;
}

MaNet2Source::State MaNet2Source::state() const {
    return m_state;
}

QString MaNet2Source::stateName() const {
    switch (m_state) {
        case State::Idle:       return QString::fromUtf8("未连接");
        case State::Discovered: return QString::fromUtf8("已发现");
        case State::Connected:  return QString::fromUtf8("已连接");
        case State::Subscribed: return QString::fromUtf8("已订阅");
    }
    return QString::fromUtf8("未连接");
}

quint64 MaNet2Source::requestsReceived() const {
    return m_requests;
}

quint64 MaNet2Source::responsesSent() const {
    return m_responses;
}

quint64 MaNet2Source::heartbeats() const {
    return m_heartbeats;
}

QList<quint16> MaNet2Source::subscribedUniverses() const {
    QList<quint16> list = m_subscribed.values();
    std::sort(list.begin(), list.end());
    return list;
}

void MaNet2Source::onReadyRead() {
    if (!m_socket) return;

    while (m_socket->hasPendingDatagrams()) {
        QNetworkDatagram datagram = m_socket->receiveDatagram();
        handlePacket(datagram.data(), datagram.senderAddress(), datagram.senderPort());
    }
}

void MaNet2Source::handlePacket(const QByteArray &pkt, const QHostAddress &peer, quint16 peerPort) {
    // 自回环/其他 NPU 的宣告包防护: 本项目宣告包 payload 固定含设备名 "Virtual NPU",
    // 收到含该特征的包说明发送者是设备端(NPU)而非控制台, 不应答
    if (pkt.contains("Virtual NPU"))
        return;

    // ---- 收包校验: size>=32 且 magic==0x7000 且 length 字段==size ----
    if (pkt.size() < MaNet2::HEADER_SIZE
        || rdU16(pkt.constData()) != MaNet2::HEADER_MAGIC
        || rdU16(pkt.constData() + 2) != quint16(pkt.size())) {
        emit packetLogged(QString("RX 非 Ma-Net2 包 len=%1 src=%2:%3 %4")
            .arg(pkt.size()).arg(peer.toString()).arg(peerPort)
            .arg(QString(pkt.left(64).toHex())));
        return;
    }

    const char *h = pkt.constData();
    const quint16 opcode = rdU16(h + 4);
    const quint32 seq    = rdU32(h + 8);
    const quint32 srcIp  = rdU32(h + 12);

    emit packetLogged(QString("RX 0x%1 len=%2 seq=%3 src=%4:%5 %6")
        .arg(opcode, 4, 16, QChar('0'))
        .arg(pkt.size()).arg(seq).arg(peer.toString()).arg(peerPort)
        .arg(QString(pkt.left(64).toHex())));

    // 应答目标: 默认单播回已登记控制台; 未登记 (Discover 阶段) 时回请求 peer
    QHostAddress targetAddr = peer;
    quint16 targetPort = peerPort;
    quint32 targetIp = srcIp;
    if (!m_consoleAddr.isNull()) {
        targetAddr = m_consoleAddr;
        targetPort = m_consolePort;
        targetIp = m_consoleIp;
    }

    auto sendResp = [&](quint16 respOpcode, const QHostAddress &dst, quint16 dstPort,
                        quint32 dstIp, const QByteArray &payload) {
        if (!m_socket) return;
        QByteArray resp = buildResponse(respOpcode, seq, dst, dstIp, payload);
        const quint32 usedSeq = m_seq;
        ++m_seq;
        m_socket->writeDatagram(resp, dst, dstPort);
        m_responses++;
        emit packetLogged(QString("TX 0x%1 len=%2 seq=%3 dst=%4:%5 %6")
            .arg(respOpcode, 4, 16, QChar('0'))
            .arg(resp.size()).arg(usedSeq).arg(dst.toString()).arg(dstPort)
            .arg(QString(resp.left(64).toHex())));
    };

    auto applyState = [&](State s) {
        if (int(s) <= int(m_state)) return;   // 只前进不退 (Discover 周期广播不打断已连接)
        m_state = s;
        LOG_INFO(QString("[MaNet2Source] 状态变化: %1").arg(stateName()));
        emit statusChanged(QString("Ma-Net2 状态: %1").arg(stateName()));
    };

    switch (opcode) {
    case MaNet2::Discover_Request: {
        m_requests++;
        // Discover 阶段控制台尚未登记: 应答目标用请求 peer
        quint32 peerIp = peer.toIPv4Address();
        sendResp(MaNet2::Discover_Response, peer, peerPort,
                 srcIp ? srcIp : peerIp, deviceInfoPayload());
        applyState(State::Discovered);
        break;
    }
    case MaNet2::Connect_Request: {
        m_requests++;
        m_consoleAddr = peer;
        m_consolePort = peerPort;
        m_consoleIp = srcIp ? srcIp : peer.toIPv4Address();
        sendResp(MaNet2::Connect_Response, peer, peerPort, m_consoleIp, QByteArray());
        LOG_INFO(QString("[MaNet2Source] 控制台已连接: %1:%2")
            .arg(peer.toString()).arg(peerPort));
        applyState(State::Connected);
        break;
    }
    case MaNet2::Subscribe_Request: {
        m_requests++;
        quint16 universe = 0;
        if (pkt.size() >= MaNet2::HEADER_SIZE + 2)
            universe = rdU16(pkt.constData() + MaNet2::HEADER_SIZE);
        m_subscribed.insert(universe);
        sendResp(MaNet2::Subscribe_Response, targetAddr, targetPort, targetIp,
                 pkt.mid(MaNet2::HEADER_SIZE));   // echo payload
        LOG_INFO(QString("[MaNet2Source] 控制台订阅 Universe %1").arg(universe));
        applyState(State::Subscribed);
        break;
    }
    case MaNet2::Unsubscribe_Request: {
        m_requests++;
        quint16 universe = 0;
        if (pkt.size() >= MaNet2::HEADER_SIZE + 2)
            universe = rdU16(pkt.constData() + MaNet2::HEADER_SIZE);
        m_subscribed.remove(universe);
        sendResp(MaNet2::Unsubscribe_Response, targetAddr, targetPort, targetIp, QByteArray());
        LOG_INFO(QString("[MaNet2Source] 控制台取消订阅 Universe %1").arg(universe));
        break;
    }
    case MaNet2::Heartbeat_Request: {
        m_requests++;
        m_heartbeats++;
        sendResp(MaNet2::Heartbeat_Response, targetAddr, targetPort, targetIp, QByteArray());
        break;
    }
    case MaNet2::Device_Request: {
        m_requests++;
        sendResp(MaNet2::Device_Response, targetAddr, targetPort, targetIp, deviceInfoPayload());
        break;
    }
    case MaNet2::DeviceWrite_Request: {
        m_requests++;
        sendResp(MaNet2::DeviceWrite_Response, targetAddr, targetPort, targetIp, QByteArray());
        break;
    }
    case MaNet2::Stream_Request: {
        m_requests++;
        sendResp(MaNet2::Stream_Response, targetAddr, targetPort, targetIp, QByteArray());
        break;
    }
    case MaNet2::Timecode_Request: {
        m_requests++;
        sendResp(MaNet2::Timecode_Response, targetAddr, targetPort, targetIp, QByteArray());
        break;
    }
    case MaNet2::Stream: {
        LightFrame lf;
        if (parseStream(pkt, lf)) {
            m_frames++;
            emit frameReceived(lf);
        }
        break;
    }
    default:
        // 未知 opcode: 记录, 不应答
        emit packetLogged(QString("RX 未知 opcode 0x%1 len=%2 seq=%3 src=%4:%5, 不应答")
            .arg(opcode, 4, 16, QChar('0'))
            .arg(pkt.size()).arg(seq).arg(peer.toString()).arg(peerPort));
        break;
    }
}

QByteArray MaNet2Source::buildResponse(quint16 opcode, quint16 replyTo, const QHostAddress &target,
                                       quint32 targetIpHost, const QByteArray &payload) const {
    Q_UNUSED(target);   // 目标地址由调用方 writeDatagram 使用, 包头只写 target IPv4 字段

    QByteArray pkt;
    pkt.reserve(MaNet2::HEADER_SIZE + payload.size());
    putU16(pkt, MaNet2::HEADER_MAGIC);                          // 0  magic
    putU16(pkt, quint16(MaNet2::HEADER_SIZE + payload.size())); // 2  整包字节数(含头)
    putU16(pkt, opcode);                                        // 4  opcode
    putU16(pkt, 0);                                             // 6  flags: 置 0
    putU32(pkt, m_seq);                                         // 8  sequence (本机发包序号)
    putU32(pkt, m_localIp);                                     // 12 source IPv4: 绑定地址 (0.0.0.0 时为 0, 校准点)
    putU32(pkt, targetIpHost);                                  // 16 target IPv4
    putU32(pkt, replyTo);                                       // 20 replyTo = 被应答包的 sequence
    putU64(pkt, m_clock.isValid() ? quint64(m_clock.elapsed()) * 1000ULL : 0); // 24 timestamp µs
    pkt.append(payload);
    return pkt;
}

/**
 * ⚠ 重要 (校准说明): 本函数 [u16 len][bytes] 块结构为社区逆向假设,
 *   未与真实 grandMA2 控制台校准。若真机握手被拒, 校准点集中在本函数
 *   与 MaNet2Source.h 中的 HEADER 偏移常量 (magic/length/opcode/sequence 等)。
 *
 * 设备信息块: 4 段 [u16 len][bytes] — 设备名 / 厂商 / 型号 / 版本
 */
QByteArray MaNet2Source::deviceInfoPayload() {
    QByteArray payload;
    appendStringBlock(payload, "Virtual NPU");
    appendStringBlock(payload, "TraeLight");
    appendStringBlock(payload, "TNPU-1");
    appendStringBlock(payload, "1.0");
    return payload;
}

bool MaNet2Source::parseStream(const QByteArray &pkt, LightFrame &out) {
    // Stream payload: [u16 universe][u16 offset][u16 length][DMX 数据...]
    if (pkt.size() < MaNet2::HEADER_SIZE + 8) {
        LOG_WARN(QString("[MaNet2Source] Stream 包 payload 过短 (%1 字节), 丢弃")
            .arg(pkt.size() - MaNet2::HEADER_SIZE));
        return false;
    }

    const char *p = pkt.constData() + MaNet2::HEADER_SIZE;
    const quint16 universe = rdU16(p);
    const quint16 offset   = rdU16(p + 2);
    const quint16 length   = rdU16(p + 4);
    const char  *data      = p + 8;

    // Universe 过滤 (原始 u16 编号)
    if (m_filterEnabled && !m_filterUniverses.contains(universe)) {
        m_filteredFrames++;
        if (m_filteredFrames % 100 == 1) {
            LOG_INFO(QString("[MaNet2Source] Universe %1 被过滤 (累计 %2 帧)")
                .arg(universe).arg(m_filteredFrames));
        }
        return false;
    }

    // 数据边界: length 截到包内实际字节数与 512 空间
    if (offset >= 512) return false;
    int len = int(length);
    const int avail = pkt.size() - (MaNet2::HEADER_SIZE + 8);
    if (len > avail) len = avail;
    if (len > 512 - int(offset)) len = 512 - int(offset);

    QByteArray dmx;
    if (offset == 0 && length == 512 && len == 512) {
        // 完整帧: 直接使用, 同时刷新装配缓存
        dmx = QByteArray(data, 512);
        m_assembly[universe] = dmx;
    } else {
        // 分片帧: 写入 per-universe 512B 装配缓存后 emit 完整帧
        QByteArray &cache = m_assembly[universe];
        if (cache.size() != 512) cache = QByteArray(512, char(0));
        cache.replace(int(offset), len, QByteArray(data, len));
        dmx = cache;
    }

    out.sourceProtocol = ProtocolType::Npu;
    out.universeRaw = quint8(universe & 0xFF);
    // 编码成 ArtNet 兼容格式 (对齐 NpuSource 约定: 低 4bit)
    out.universe = quint16(universe & 0x0F);
    out.dmxData = dmx;
    out.timestampUs = QDateTime::currentMSecsSinceEpoch() * 1000;
    out.sequence = quint32(m_frames);

    return true;
}

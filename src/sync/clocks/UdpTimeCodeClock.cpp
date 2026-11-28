// UdpTimeCodeClock.cpp
#include "UdpTimeCodeClock.h"
#include "../../core/Logger.h"
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <cmath>
#include <cstring>

#include "../SmpteParse.h"

UdpTimeCodeClock::UdpTimeCodeClock(QObject *parent)
    : ISyncClock(parent) {
    m_socket = new QUdpSocket(this);
    m_timeoutTimer = new QTimer(this);
    m_timeoutTimer->setSingleShot(false);
    m_timeoutTimer->setInterval(2000);   // 2 秒无新包 → 视为信号中断
    connect(m_timeoutTimer, &QTimer::timeout, this, &UdpTimeCodeClock::onTimeout);
    connect(m_socket, &QUdpSocket::readyRead, this, &UdpTimeCodeClock::onReadyRead);
}

UdpTimeCodeClock::~UdpTimeCodeClock() { stop(); }

bool UdpTimeCodeClock::parsePacket(const QByteArray &data, qint64 &tcUs) {
    if (data.size() < PACKET_SIZE) return false;
    const char magic[8] = { 'L','A','T','C','U','0','0','1' };
    if (std::memcmp(data.constData(), magic, 8) != 0) return false;

    // int64 小端
    quint64 v = 0;
    for (int i = 0; i < 8; ++i)
        v |= quint64(quint8(data.constData()[8 + i])) << (8 * i);

    const qint64 ts = qint64(v);
    if (ts < 0 || ts > MAX_US) return false;
    tcUs = ts;
    return true;
}

bool UdpTimeCodeClock::parseJsonPacket(const QByteArray &data, JsonPacket &out) {
    out = JsonPacket();
    if (data.isEmpty()) return false;
    const QByteArray trimmed = data.trimmed();
    if (trimmed.isEmpty() || trimmed.at(0) != '{') return false;

    QJsonParseError err{};
    const QJsonDocument doc = QJsonDocument::fromJson(trimmed, &err);
    if (err.error != QJsonParseError::NoError || !doc.isObject()) return false;
    const QJsonObject o = doc.object();

    out.fps = o.value(QStringLiteral("fps")).toDouble(0.0);
    if (o.contains(QStringLiteral("frameIndex")))
        out.frameIndex = qint64(o.value(QStringLiteral("frameIndex")).toDouble(-1));
    if (o.contains(QStringLiteral("ptsUs")))
        out.ptsUs = qint64(o.value(QStringLiteral("ptsUs")).toDouble(-1));
    out.wallMs = qint64(o.value(QStringLiteral("wallMs")).toDouble(0));
    if (o.contains(QStringLiteral("seq")))
        out.seq = qint64(o.value(QStringLiteral("seq")).toDouble(-1));
    out.role = o.value(QStringLiteral("role")).toString();
    out.timecode = o.value(QStringLiteral("timecode")).toString();
    out.material = o.value(QStringLiteral("material")).toString();
    if (o.contains(QStringLiteral("materialIndex")))
        out.materialIndex = o.value(QStringLiteral("materialIndex")).toInt(-1);

    out.valid = (out.fps > 0.0 || out.frameIndex >= 0 || out.ptsUs >= 0
                 || !out.timecode.isEmpty());
    return out.valid;
}

static inline int bcdToInt(quint8 v) { return (v >> 4) * 10 + (v & 0x0F); }

bool UdpTimeCodeClock::parseSysExPacket(const QByteArray &data, SysExPacket &out) {
    out = SysExPacket();
    if (data.size() < 6 || quint8(data.at(0)) != 0xF0) return false;

    int pos = 0;
    while (pos < data.size()) {
        if (quint8(data.at(pos)) != 0xF0) { ++pos; continue; }
        const int end = data.indexOf(char(0xF7), pos + 1);
        if (end < 0) break;
        const QByteArray msg = data.mid(pos + 1, end - pos - 1);
        pos = end + 1;

        if (msg.size() >= 8 && quint8(msg.at(0)) == 0x7F
            && quint8(msg.at(2)) == 0x01 && quint8(msg.at(3)) == 0x01) {
            // ---- MTC Full Frame: F0 7F <dev> 01 01 hh mm ss ff F7 ----
            const quint8 hh = quint8(msg.at(4));
            const int type = (hh >> 5) & 0x03;   // 0=24, 1=25, 2=29.97(drop), 3=30
            const int fps = (type == 0) ? 24 : (type == 1) ? 25 : 30;
            const int h = bcdToInt(hh & 0x1F);
            const int m = bcdToInt(quint8(msg.at(5)));
            const int s = bcdToInt(quint8(msg.at(6)));
            const int f = bcdToInt(quint8(msg.at(7)));
            if (h > 23 || m > 59 || s > 59 || f >= fps) continue;

            const qint64 total = (qint64(h) * 3600 + m * 60 + s) * fps + f;
            out.hasTimecode = true;
            out.fps = fps;
            out.timecodeText = QStringLiteral("%1:%2:%3:%4")
                                   .arg(h, 2, 10, QLatin1Char('0'))
                                   .arg(m, 2, 10, QLatin1Char('0'))
                                   .arg(s, 2, 10, QLatin1Char('0'))
                                   .arg(f, 2, 10, QLatin1Char('0'));
            out.frameIndex = total;
            out.tsUs = total * 1000000 / fps;
            out.valid = true;
        } else if (msg.size() >= 8 && quint8(msg.at(0)) == 0x7D
                   && quint8(msg.at(1)) == 0x00
                   && msg.at(2) == 'S' && msg.at(3) == 'P') {
            // ---- SyncPlayer 素材: F0 7D 00 'S' 'P' ver len idxHi idxLo <name> F7 ----
            const quint8 len = quint8(msg.at(5));
            const int idx = (quint8(msg.at(6)) << 8) | quint8(msg.at(7));
            QByteArray name = msg.mid(8);
            if (len > 0 && int(len) == name.size()) name = msg.mid(8, len);
            while (!name.isEmpty() && name.endsWith('\0')) name.chop(1);

            out.material = QString::fromUtf8(name);
            out.materialIndex = idx;
            out.valid = true;
        }
    }
    return out.valid;
}

void UdpTimeCodeClock::updateMaterial(const QString &material, int index) {
    if (material == m_material && index == m_materialIndex) return;
    m_material = material;
    m_materialIndex = index;
    emit materialChanged(m_material, m_materialIndex);
}

bool UdpTimeCodeClock::start(const SyncClockConfig &config) {
    stop();
    m_frameRate = config.frameRate > 0 ? config.frameRate : 30;
    m_lastTsUs.store(-1);
    m_hasReceived.store(false);
    m_lastSeq = -1;
    m_material.clear();
    m_materialIndex = -1;

    const quint16 port = config.udpTimeCodePort > 0
                             ? config.udpTimeCodePort
                             : DEFAULT_PORT;
    const QString addr = config.udpBindAddress.isEmpty()
                             ? QStringLiteral("0.0.0.0")
                             : config.udpBindAddress;

    if (!m_socket->bind(QHostAddress(addr), port)) {
        emit errorOccurred(tr("UdpTimeCodeClock: 绑定 %1:%2 失败").arg(addr).arg(port));
        return false;
    }

    m_running.store(true);
    m_timeoutTimer->start();
    m_lastReceive.start();

    LOG_INFO(QString("[UdpTimeCodeClock] start: bind %1:%2, fps=%3")
                 .arg(addr).arg(port).arg(m_frameRate));
    emit statusChanged(tr("UDP TimeCode 监听: %1:%2").arg(addr).arg(port));
    return true;
}

void UdpTimeCodeClock::stop() {
    if (m_timeoutTimer) m_timeoutTimer->stop();
    m_running.store(false);
    if (m_socket) m_socket->close();
    m_lastTsUs.store(-1);
}

void UdpTimeCodeClock::onReadyRead() {
    while (m_socket && m_socket->hasPendingDatagrams()) {
        QByteArray data;
        data.resize(int(m_socket->pendingDatagramSize()));
        QHostAddress sender;
        quint16 senderPort = 0;
        m_socket->readDatagram(data.data(), data.size(), &sender, &senderPort);

        qint64 ts = 0;
        qint64 frameIdx = -1;
        TimecodeFrame ctx;          // 完整上下文 (JSON/SysEx 才填充)
        bool hasCtx = false;

        if (!data.isEmpty() && quint8(data.at(0)) == 0xF0) {
            // ---- MIDI SysEx 报文 (MTC Full Frame / SyncPlayer 素材) ----
            SysExPacket sp;
            if (!parseSysExPacket(data, sp)) continue;

            if (!sp.material.isEmpty() || sp.materialIndex >= 0)
                updateMaterial(sp.material, sp.materialIndex);

            if (!sp.hasTimecode) {
                // 仅素材报文: 刷新超时, 不产生帧
                m_lastReceive.restart();
                m_timeoutTimer->start();
                continue;
            }
            ts = sp.tsUs;
            frameIdx = sp.frameIndex;

            ctx.role = QStringLiteral("host");
            ctx.frameRate = double(sp.fps);
            ctx.timecode = sp.timecodeText;
            ctx.material = m_material;
            ctx.materialIndex = m_materialIndex;
            ctx.ptsUs = ts;
            hasCtx = true;
        } else if (data.trimmed().startsWith('{')) {
            // ---- JSON 报文 (主机播放器) ----
            JsonPacket jp;
            if (!parseJsonPacket(data, jp)) continue;   // 非法包静默丢弃

            // seq 去重 / 乱序丢弃; 间隔过大视为发送端重启
            if (jp.seq >= 0) {
                if (m_lastSeq >= 0 && jp.seq <= m_lastSeq) {
                    if (m_lastSeq - jp.seq < 1000) continue;
                    m_lastSeq = jp.seq;
                } else {
                    m_lastSeq = jp.seq;
                }
            }

            const int fps = jp.fps > 0.5
                                ? qMax(1, int(std::lround(jp.fps)))
                                : m_frameRate;

            // 时间来源优先级: timecode > ptsUs > frameIndex
            qint64 frames = -1;
            if (syncutil::parseSmpteFrames(jp.timecode, fps, frames)) {
                ts = frames * 1000000 / fps;
                if (jp.frameIndex < 0) jp.frameIndex = frames;
            } else if (jp.ptsUs >= 0) {
                ts = jp.ptsUs;
                if (jp.frameIndex < 0) jp.frameIndex = ts * fps / 1000000;
            } else if (jp.frameIndex >= 0) {
                ts = jp.frameIndex * 1000000 / fps;
            } else {
                continue;   // 没有任何可用时间信息
            }
            if (ts < 0 || ts > MAX_US) continue;

            // 素材切换通知
            if (!jp.material.isEmpty() || jp.materialIndex >= 0)
                updateMaterial(jp.material, jp.materialIndex);
            frameIdx = jp.frameIndex;

            ctx.role = jp.role;
            ctx.frameRate = jp.fps > 0.0 ? jp.fps : double(fps);
            ctx.timecode = jp.timecode;
            ctx.material = m_material;
            ctx.materialIndex = m_materialIndex;
            ctx.ptsUs = ts;
            ctx.wallMsEpoch = jp.wallMs;
            ctx.sequence = jp.seq;
            hasCtx = true;
        } else {
            // ---- LATCU 二进制 (兼容旧发送端) ----
            if (!parsePacket(data, ts)) continue;
            frameIdx = ts * m_frameRate / 1000000;
        }

        m_lastReceive.restart();
        m_timeoutTimer->start();
        m_lastTsUs.store(ts);

        if (hasCtx) emit timecodeFrame(ctx);
        emit frameTick(frameIdx, ts);

        if (!m_hasReceived.exchange(true)) {
            LOG_INFO(QString("[UdpTimeCodeClock] 收到首个时间码: %1 us (来源 %2:%3)")
                         .arg(ts).arg(sender.toString()).arg(senderPort));
        }
    }
}

void UdpTimeCodeClock::onTimeout() {
    if (!m_running.load()) return;
    emit errorOccurred(tr("UDP TimeCode 超时 (2s 没收到新包)"));
    m_running.store(false);
    m_timeoutTimer->stop();
    emit clockFinished();
}

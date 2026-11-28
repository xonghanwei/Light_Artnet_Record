// DmxMultiSink.cpp — DMX512 多串口复合输出实现
#include "DmxMultiSink.h"
#include "sinks/Dmx512Sink.h"
#include <QStringList>

DmxMultiSink::DmxMultiSink(QObject *parent)
    : IProtocolSink(parent) {
}

DmxMultiSink::~DmxMultiSink() {
    stop();
}

int DmxMultiSink::findRouteIndex(const QList<DmxPortEntry> &entries, quint16 universe) {
    for (int i = 0; i < entries.size(); ++i) {
        const DmxPortEntry &e = entries.at(i);
        if (e.enabled && !e.port.trimmed().isEmpty() && e.universe == universe)
            return i;
    }
    return -1;
}

bool DmxMultiSink::start(const ConnectionParams &params) {
    if (m_running) stop();

    QStringList okList, failList;
    for (const DmxPortEntry &e : m_entries) {
        if (!e.enabled) continue;
        const QString port = e.port.trimmed();
        if (port.isEmpty()) continue;

        auto *sub = new Dmx512Sink(this);
        ConnectionParams sp = params;
        sp.protocol = ProtocolType::Dmx512;
        sp.serialPortName = port;
        sp.filterUniverses = { e.universe };
        if (!sub->start(sp)) {
            // 失败信号 (sendError) 在 sub->start 内部同步发射, 此时尚未 connect 到本复合 Sink,
            // 不会透传到 UI; 仅记入失败列表, 由本复合 Sink 统一发一次 errorOccurred
            delete sub;
            failList << port;
            continue;
        }
        // 转发子 Sink 的运行时信号 (帧发送 / 发送错误 / 连接断开)
        connect(sub, &IProtocolSink::frameSent, this, &IProtocolSink::frameSent);
        connect(sub, &IProtocolSink::sendError, this, &IProtocolSink::sendError);
        connect(sub, &IProtocolSink::errorOccurred, this, &IProtocolSink::errorOccurred);
        Sub s;
        s.sink = sub;
        s.universe = e.universe;
        s.port = port;
        m_subs.append(s);
        okList << QString("%1→u%2").arg(port).arg(e.universe);
    }

    if (m_subs.isEmpty()) {
        // 全部失败: 返回 false, UI 走通用"启动失败"路径
        return false;
    }
    if (!failList.isEmpty()) {
        emit errorOccurred(tr("DMX512 多串口: 以下串口打开失败已跳过 (%1)").arg(failList.join(", ")));
    }
    m_running = true;
    emit started(tr("DMX512 多串口输出: %1").arg(okList.join("  ")));
    return true;
}

void DmxMultiSink::stop() {
    if (m_subs.isEmpty() && !m_running) return;
    for (const Sub &s : m_subs) {
        if (s.sink) {
            // 停止子 Sink 前屏蔽信号, 避免 stop 期间 sendError/stopped 透传 (stopped 本就不转发)
            s.sink->blockSignals(true);
            s.sink->stop();
            s.sink->deleteLater();
        }
    }
    m_subs.clear();
    const bool was = m_running;
    m_running = false;
    if (was) emit stopped();
}

bool DmxMultiSink::isRunning() const {
    return m_running;
}

bool DmxMultiSink::sendFrame(const LightFrame &frame) {
    if (!m_running) return false;
    for (const Sub &s : m_subs) {
        if (s.universe == frame.universe && s.sink)
            return s.sink->sendFrame(frame);
    }
    // 无匹配域段 → 丢弃 (符合需求 4: 不匹配任何启用行的帧丢弃)
    return false;
}

void DmxMultiSink::blackout() {
    if (!m_running) return;
    for (const Sub &s : m_subs) {
        if (s.sink && s.sink->isRunning()) s.sink->blackout();
    }
}

quint64 DmxMultiSink::framesSent() const {
    quint64 total = 0;
    for (const Sub &s : m_subs) {
        if (s.sink) total += s.sink->framesSent();
    }
    return total;
}

QString DmxMultiSink::routingSummary() const {
    QStringList parts;
    for (const Sub &s : m_subs) {
        if (s.port.isEmpty()) continue;
        parts << QString("%1→u%2").arg(s.port).arg(s.universe);
    }
    return parts.join(' ');
}

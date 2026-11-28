// ExternalTimecodeClock.cpp
#include "ExternalTimecodeClock.h"
#include "../SmpteParse.h"
#include "../../core/Logger.h"
#include <cmath>

namespace {
constexpr qint64 kMaxUs = 360000000000LL;   // 100 小时
}

ExternalTimecodeClock::ExternalTimecodeClock(QObject *parent)
    : ISyncClock(parent) {}

bool ExternalTimecodeClock::start(const SyncClockConfig &config) {
    m_frameRate = config.frameRate > 0 ? config.frameRate : 30;
    m_lastTsUs = -1;
    m_running = true;
    LOG_INFO(QString("[ExternalTimecodeClock] start, fps=%1").arg(m_frameRate));
    emit statusChanged(tr("外部推送时间码已就绪"));
    return true;
}

void ExternalTimecodeClock::stop() {
    if (!m_running) return;
    m_running = false;
    m_lastTsUs = -1;
    LOG_INFO("[ExternalTimecodeClock] stop");
    emit statusChanged(tr("外部推送时间码已停止"));
}

void ExternalTimecodeClock::deliver(qint64 frameIndex, qint64 tsUs) {
    if (!m_running || tsUs < 0 || tsUs > kMaxUs) return;
    m_lastTsUs = tsUs;
    if (frameIndex < 0) frameIndex = tsUs * m_frameRate / 1000000;
    emit frameTick(frameIndex, tsUs);
}

void ExternalTimecodeClock::pushTimecodeUs(qint64 timestampUs) {
    if (timestampUs < 0) return;
    deliver(timestampUs * m_frameRate / 1000000, timestampUs);
}

void ExternalTimecodeClock::pushTimecodeFrames(qint64 frameIndex, int fps) {
    if (frameIndex < 0) return;
    const int rate = fps > 0 ? fps : m_frameRate;
    if (rate <= 0) return;
    deliver(frameIndex, frameIndex * 1000000 / rate);
}

void ExternalTimecodeClock::pushTimecodeSmpte(const QString &smpte, int fps) {
    const int rate = fps > 0 ? fps : m_frameRate;
    qint64 frames = -1;
    if (!syncutil::parseSmpteFrames(smpte, rate, frames)) return;
    deliver(frames, frames * 1000000 / rate);
}

void ExternalTimecodeClock::pushMaterial(const QString &material, int index) {
    if (!m_running) return;
    if (material == m_material && index == m_materialIndex) return;
    m_material = material;
    m_materialIndex = index;
    emit materialChanged(m_material, m_materialIndex);
}

void ExternalTimecodeClock::submit(const QString &role, double frameRate,
                                   const QString &timecode, const QString &material,
                                   int materialIndex, qint64 ptsUs,
                                   qint64 wallMsEpoch, qint64 sequence) {
    TimecodeFrame f;
    f.role = role;
    f.frameRate = frameRate;
    f.timecode = timecode;
    f.material = material;
    f.materialIndex = materialIndex;
    f.ptsUs = ptsUs;
    f.wallMsEpoch = wallMsEpoch;
    f.sequence = sequence;
    applyFrame(f);
}

void ExternalTimecodeClock::applyFrame(const TimecodeFrame &frame) {
    if (!m_running) return;

    const int rate = frame.frameRate > 0.5
                         ? qMax(1, int(std::lround(frame.frameRate)))
                         : m_frameRate;
    qint64 frames = -1;
    qint64 ts = -1;
    if (syncutil::parseSmpteFrames(frame.timecode, rate, frames)) {
        ts = frames * 1000000 / rate;
    } else if (frame.ptsUs >= 0) {
        ts = frame.ptsUs;
        frames = ts * rate / 1000000;
    } else {
        return;   // 无可用时间信息
    }

    if (!frame.material.isEmpty() || frame.materialIndex >= 0)
        pushMaterial(frame.material, frame.materialIndex);

    TimecodeFrame out = frame;
    out.frameRate = frame.frameRate > 0.0 ? frame.frameRate : double(rate);
    out.ptsUs = ts;
    if (out.sequence < 0) out.sequence = ++m_sequence;   // 未带序号时自动递增
    else                  m_sequence = out.sequence;

    emit timecodeFrame(out);
    deliver(frames, ts);
}

// ExternalTimecodeClock.h — 外部推送时间码时钟 (信号-槽公共接口)
//
// 供其他组件直接注入时间码: 既可以直接调用公共槽, 也可以把同签名的
// 信号连接到这些槽 (消息-槽方式), 无需走网络/MIDI/文件.
//
// 用法:
//   auto *clk = new ExternalTimecodeClock(this);
//   clk->start(config);
//   connect(player, &Player::timecodeUsChanged, clk, &ExternalTimecodeClock::pushTimecodeUs);
//   connect(player, &Player::materialChanged,   clk, &ExternalTimecodeClock::pushMaterial);
//   connect(player, &Player::smpteChanged,      clk, &ExternalTimecodeClock::pushTimecodeSmpte);
#ifndef EXTERNAL_TIMECODE_CLOCK_H
#define EXTERNAL_TIMECODE_CLOCK_H

#include "../ISyncClock.h"

class ExternalTimecodeClock : public ISyncClock {
    Q_OBJECT
public:
    explicit ExternalTimecodeClock(QObject *parent = nullptr);

    SyncClockType clockType() const override { return SyncClockType::ExternalTimecode; }
    QString clockName() const override { return "External Push (signal/slot)"; }

    bool start(const SyncClockConfig &config) override;
    void stop() override;
    bool isRunning() const override { return m_running; }

    qint64 currentTimestampUs() const override { return m_lastTsUs; }
    int frameRate() const override { return m_frameRate; }
    QString materialName() const override { return m_material; }
    int materialIndex() const override { return m_materialIndex; }

public slots:
    /** 推送媒体时间码 (微秒) */
    void pushTimecodeUs(qint64 timestampUs);
    /** 推送绝对帧号; fps<=0 用配置帧率 */
    void pushTimecodeFrames(qint64 frameIndex, int fps = 0);
    /** 推送 SMPTE 文本 "HH:MM:SS:FF" / "HH:MM:SS;FF"; fps<=0 用配置帧率 */
    void pushTimecodeSmpte(const QString &smpte, int fps = 0);
    /** 推送素材上下文 (变化时才发 materialChanged) */
    void pushMaterial(const QString &material, int materialIndex = -1);
    /**
     * 第三方消息接口 (与其 QtSignalTimecodeOutput::timecodeFrame 签名一致, 可直接 connect):
     *   role / frameRate / timecode / material / materialIndex / ptsUs / wallMsEpoch / sequence
     * 时间来源优先级: timecode > ptsUs; 随后发出 materialChanged / timecodeFrame / frameTick
     */
    void submit(const QString &role, double frameRate, const QString &timecode,
                const QString &material, int materialIndex,
                qint64 ptsUs, qint64 wallMsEpoch, qint64 sequence = -1);

private:
    void applyFrame(const TimecodeFrame &frame);
    void deliver(qint64 frameIndex, qint64 tsUs);

    bool    m_running = false;
    int     m_frameRate = 30;
    qint64  m_lastTsUs = -1;
    QString m_material;
    int     m_materialIndex = -1;
    qint64  m_sequence = 0;    // submit 未带 seq 时从 1 开始自动递增
};

#endif // EXTERNAL_TIMECODE_CLOCK_H

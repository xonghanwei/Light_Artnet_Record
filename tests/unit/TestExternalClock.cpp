// TestExternalClock.cpp — 外部推送时间码时钟 (信号-槽公共接口)
//
// 覆盖:
//   - 未 start / 已 stop 时推送被忽略
//   - 微秒 / 帧号 / SMPTE 三种推送换算
//   - 素材推送与 materialChanged 去重
//   - 非法输入 (负数 / 格式错误) 被丢弃
#include <QtTest>
#include <QSignalSpy>
#include "ExternalTimecodeClock.h"
#include "SyncTypes.h"

// 模拟第三方组件: 按 8 参数签名 emit timecodeFrame
class ThirdPartyEmitter : public QObject {
    Q_OBJECT
public:
    void fire(const QString &role, double fps, const QString &tc, const QString &material,
              int materialIndex, qint64 ptsUs, qint64 wallMs, qint64 seq) {
        emit timecodeFrame(role, fps, tc, material, materialIndex, ptsUs, wallMs, seq);
    }
signals:
    void timecodeFrame(const QString &role, double frameRate, const QString &timecode,
                       const QString &material, int materialIndex,
                       qint64 ptsUs, qint64 wallMs, qint64 sequence);
};

class TestExternalClock : public QObject {
    Q_OBJECT

private:
    static SyncClockConfig config(int fps = 30) {
        SyncClockConfig cfg;
        cfg.clockType = SyncClockType::ExternalTimecode;
        cfg.frameRate = fps;
        return cfg;
    }

private slots:
    void pushUsFramesSmpte() {
        ExternalTimecodeClock clk;
        QVERIFY(clk.start(config(30)));
        QVERIFY(clk.isRunning());

        QSignalSpy tick(&clk, &ISyncClock::frameTick);

        clk.pushTimecodeUs(1000000);
        QCOMPARE(tick.count(), 1);
        QCOMPARE(tick.at(0).at(0).toLongLong(), 30LL);
        QCOMPARE(tick.at(0).at(1).toLongLong(), 1000000LL);
        QCOMPARE(clk.currentTimestampUs(), 1000000LL);

        clk.pushTimecodeFrames(45);
        QCOMPARE(tick.count(), 2);
        QCOMPARE(tick.at(1).at(0).toLongLong(), 45LL);
        QCOMPARE(tick.at(1).at(1).toLongLong(), 1500000LL);

        clk.pushTimecodeSmpte(QStringLiteral("00:00:02:00"));
        QCOMPARE(tick.count(), 3);
        QCOMPARE(tick.at(2).at(0).toLongLong(), 60LL);
        QCOMPARE(tick.at(2).at(1).toLongLong(), 2000000LL);

        // 非整秒 SMPTE: 00:00:02:15 @30 → 第 75 帧
        clk.pushTimecodeSmpte(QStringLiteral("00:00:02:15"));
        QCOMPARE(tick.at(3).at(0).toLongLong(), 75LL);

        clk.pushTimecodeFrames(90, 24);            // 显式 fps 覆盖
        QCOMPARE(tick.at(4).at(1).toLongLong(), 3750000LL);

        clk.stop();
        QVERIFY(!clk.isRunning());
    }

    void ignoreWhenNotRunning() {
        ExternalTimecodeClock clk;
        QSignalSpy tick(&clk, &ISyncClock::frameTick);

        clk.pushTimecodeUs(1000000);               // 未 start
        QCOMPARE(tick.count(), 0);
        QCOMPARE(clk.currentTimestampUs(), -1LL);

        QVERIFY(clk.start(config(30)));
        clk.pushTimecodeUs(500000);
        QCOMPARE(tick.count(), 1);

        clk.stop();
        clk.pushTimecodeUs(900000);                // 已 stop
        QCOMPARE(tick.count(), 1);
        QCOMPARE(clk.currentTimestampUs(), -1LL);
    }

    void materialDedup() {
        ExternalTimecodeClock clk;
        QVERIFY(clk.start(config(30)));
        QSignalSpy mat(&clk, &ISyncClock::materialChanged);

        clk.pushMaterial(QString::fromUtf8("片头_showcase.mp4"), 2);
        QCOMPARE(mat.count(), 1);
        QCOMPARE(clk.materialName(), QString::fromUtf8("片头_showcase.mp4"));
        QCOMPARE(clk.materialIndex(), 2);

        clk.pushMaterial(QString::fromUtf8("片头_showcase.mp4"), 2);   // 相同 → 不发
        QCOMPARE(mat.count(), 1);

        clk.pushMaterial(QString::fromUtf8("主节目.mp4"), 3);
        QCOMPARE(mat.count(), 2);
        QCOMPARE(mat.at(1).at(1).toInt(), 3);

        clk.stop();
    }

    // 完整时间码帧 submit: 结构与信号字段一致
    void submitFullFrame() {
        ExternalTimecodeClock clk;
        QVERIFY(clk.start(config(30)));
        QSignalSpy tick(&clk, &ISyncClock::frameTick);
        QSignalSpy frameSpy(&clk, &ISyncClock::timecodeFrame);
        QSignalSpy mat(&clk, &ISyncClock::materialChanged);

        TimecodeFrame f;
        f.role = QStringLiteral("host");
        f.frameRate = 29.970;
        f.timecode = QStringLiteral("00:06:51:15");
        f.material = QString::fromUtf8("片头_showcase.mp4");
        f.materialIndex = 2;
        f.ptsUs = 411729;
        f.wallMsEpoch = 1732600000000LL;
        f.sequence = -1;

        // 按第三方 8 参数签名提交
        clk.submit(f.role, f.frameRate, f.timecode, f.material, f.materialIndex,
                   f.ptsUs, f.wallMsEpoch, f.sequence);
        QCOMPARE(frameSpy.count(), 1);
        QCOMPARE(tick.count(), 1);
        QCOMPARE(mat.count(), 1);
        QCOMPARE(tick.at(0).at(0).toLongLong(), 12345LL);       // timecode 优先
        QCOMPARE(tick.at(0).at(1).toLongLong(), 411500000LL);

        const TimecodeFrame got = frameSpy.at(0).at(0).value<TimecodeFrame>();
        QCOMPARE(got.role, QStringLiteral("host"));
        QCOMPARE(got.materialIndex, 2);
        QCOMPARE(got.material, QString::fromUtf8("片头_showcase.mp4"));
        QCOMPARE(got.sequence, 1LL);                           // 未带 seq → 自动递增
        QCOMPARE(got.ptsUs, 411500000LL);
        QCOMPARE(got.wallMsEpoch, 1732600000000LL);

        // 带 seq 时直接采用
        f.sequence = 12346;
        clk.submit(f.role, f.frameRate, f.timecode, f.material, f.materialIndex,
                   f.ptsUs, f.wallMsEpoch, f.sequence);
        QCOMPARE(frameSpy.at(1).at(0).value<TimecodeFrame>().sequence, 12346LL);

        // 无 timecode → 回退 ptsUs
        clk.submit(QString(), 0.0, QString(), QString(), -1, 1000000, 0, -1);
        QCOMPARE(tick.last().at(0).toLongLong(), 30LL);
        QCOMPARE(tick.last().at(1).toLongLong(), 1000000LL);

        // 无任何时间信息 → 丢弃
        clk.submit(QString(), 0.0, QString(), QString(), -1, -1, 0, -1);
        QCOMPARE(tick.count(), 3);

        clk.stop();
    }

    // 第三方直接 connect(emit 8 参数信号) → submit
    void thirdPartySignalConnection() {
        ExternalTimecodeClock clk;
        QVERIFY(clk.start(config(30)));
        QSignalSpy tick(&clk, &ISyncClock::frameTick);

        ThirdPartyEmitter src;
        QObject::connect(&src, &ThirdPartyEmitter::timecodeFrame,
                         &clk, &ExternalTimecodeClock::submit);

        src.fire(QStringLiteral("host"), 29.970, QStringLiteral("00:06:51:15"),
                 QString::fromUtf8("片头_showcase.mp4"), 2, 411729, 0, 7);

        QCOMPARE(tick.count(), 1);
        QCOMPARE(tick.at(0).at(0).toLongLong(), 12345LL);
        QCOMPARE(clk.currentTimestampUs(), 411500000LL);
        clk.stop();
    }

    void invalidInputIgnored() {
        ExternalTimecodeClock clk;
        QVERIFY(clk.start(config(30)));
        QSignalSpy tick(&clk, &ISyncClock::frameTick);

        clk.pushTimecodeUs(-1);
        clk.pushTimecodeFrames(-5);
        clk.pushTimecodeSmpte(QStringLiteral("garbage"));
        clk.pushTimecodeSmpte(QStringLiteral("00:00:02"));       // 字段不足
        QCOMPARE(tick.count(), 0);
        QCOMPARE(clk.currentTimestampUs(), -1LL);

        clk.stop();
    }

};

QTEST_MAIN(TestExternalClock)
#include "TestExternalClock.moc"

// TestFileReplay.cpp — 文件重演逻辑单元测试
//
// 测试范围 (仪表盘"文件重演"卡两条播放路径的契约):
//   1. 内建时钟模式 (ArtRecFileSource): 无 loop 播到文件末尾 → playbackFinished + 自动停止;
//   2. 当前时间源模式 (replayExtStep 契约): ArtRecReader 逐帧步进读取、
//      universe 索引→encoded 映射、帧数据/时间戳一致性、末尾返回 false (UI 自动结束);
//   3. 重演域过滤语义 (m_replayUniFilter.contains(encoded), 空列表 = 不过滤);
//   4. 重演重启: 读完 close 后重新 open 回到文件开头 (再次点击"开始重演");
//   5. 内建模式从头重播: 播放中途 stop 后重新 start → 从第 0 帧重新吐完整序列
//      (按键修复语义: 重演中再点"开始重演" = 先停旧源再启, 从头重播)。
//
// 依赖: Qt Test + src/protocol (ArtRecFileSource) + src/fileformat (Writer/Reader)
//
#include <QtTest>
#include <QTemporaryDir>
#include <QSignalSpy>
#include <QTest>

#include "core/Common.h"
#include "protocol/ProtocolFactory.h"
#include "protocol/IProtocolSource.h"
#include "protocol/ProtocolTypes.h"
#include "protocol/sources/ArtRecFileSource.h"
#include "fileformat/ArtRecWriter.h"
#include "fileformat/ArtRecReader.h"
#include "fileformat/ArtRecTypes.h"

using namespace ArtNet;

// ===== helper: 写测试用 .artrec (2 universe × frameCount 帧) =====
// 数据模式: u1 通道值 = (fi+1)&0xFF, u2 通道值 = (100-fi)&0xFF — 供逐帧内容断言
static void writeReplayFile(const QString &path, quint16 fps, quint32 frameCount,
                            quint16 u1 = 0x001, quint16 u2 = 0x002) {
    ArtRecHeader hdr;
    hdr.reset();
    hdr.frameRate       = fps;
    hdr.universeCount   = 2;
    hdr.totalFrames     = frameCount;
    hdr.totalDurationUs = (frameCount - 1) * quint64(1000000ULL / fps);

    QList<UniverseEntry> ues;
    ues.append(UniverseEntry(u1, 512));
    ues.append(UniverseEntry(u2, 512));

    ArtRecWriter w;
    QVERIFY(w.create(path, hdr, ues));
    for (quint32 fi = 0; fi < frameCount; ++fi) {
        QMap<quint16, QByteArray> data;
        data[u1] = QByteArray(512, char(int(fi + 1) & 0xFF));
        data[u2] = QByteArray(512, char(int(100 - fi) & 0xFF));
        w.writeFrame(qint64(fi), qint64(fi) * 1000000LL / fps, data, true);
    }
    w.finalize(frameCount, hdr.totalDurationUs);
    w.close();
}

class TestFileReplay : public QObject {
    Q_OBJECT
private slots:
    // 1) 内建时钟模式: 不循环播到末尾 → playbackFinished 一次 + 源自动停止
    void test_builtin_endOfPlaybackStops() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.path() + "/end.artrec";
        writeReplayFile(path, 30, 2);   // 2 帧 × 2 universe = 4 LightFrame

        auto *src = ProtocolFactory::createSource(ProtocolType::ArtRecFile);
        QVERIFY(src);
        auto *fsrc = static_cast<ArtRecFileSource *>(src);   // playbackFinished 为派生类信号

        ConnectionParams p;
        p.filePath      = path;
        p.playbackSpeed = 100.0;        // ~1ms/tick
        p.loopPlayback  = false;

        QSignalSpy spyFrame(src, &IProtocolSource::frameReceived);
        QSignalSpy spyFin(fsrc, &ArtRecFileSource::playbackFinished);
        QVERIFY(src->start(p));
        QVERIFY(src->isRunning());

        QTest::qWait(500);              // 跑事件循环, 2 帧早已吐完

        QCOMPARE(spyFrame.count(), 4);
        QCOMPARE(spyFin.count(), 1);    // 末尾自动结束 (仪表盘"播完自动停止"依赖)
        QVERIFY(!src->isRunning());     // stop() 已生效

        src->stop();                    // 幂等
        delete src;
    }

    // 2) 当前时间源模式步进契约: 逐帧 readNextFrame 成功, 帧号/时间戳/数据/
    //    universe 索引→encoded 映射与文件一致; 读完后返回 false (UI 据此自动结束)
    void test_extClock_stepReadAndMapping() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.path() + "/step.artrec";
        const quint32 kFrames = 5;
        writeReplayFile(path, 30, kFrames);

        ArtRecReader r;
        QVERIFY(r.open(path));
        const auto unis = r.universes();
        QCOMPARE(unis.size(), 2);

        int read = 0;
        while (true) {
            qint64 fi = -1, ts = -1;
            QMap<int, QByteArray> data;
            if (!r.readNextFrame(fi, ts, data)) break;

            QCOMPARE(fi, qint64(read));                     // 帧号连续
            QCOMPARE(ts, qint64(read) * 1000000LL / 30);    // 文件时间戳 = fi/fps
            QCOMPARE(data.size(), 2);

            // 键 = universe 索引 (0/1), 与 replayExtStep 的 unis[key].encoded() 映射一致
            for (auto it = data.constBegin(); it != data.constEnd(); ++it) {
                QVERIFY2(it.key() >= 0 && it.key() < unis.size(),
                         "universe 键必须是索引而非编码值");
                const quint16 enc = unis[it.key()].encoded();
                QVERIFY(enc == 0x001 || enc == 0x002);
                QCOMPARE(it.value().size(), 512);
                const char expect = (enc == 0x001)
                                    ? char((read + 1) & 0xFF)
                                    : char((100 - read) & 0xFF);
                QCOMPARE(it.value().at(0), expect);         // 帧内容逐帧校验
            }
            ++read;
        }
        QCOMPARE(read, int(kFrames));   // 第 6 次读取返回 false → UI "播放到末尾"
        r.close();
    }

    // 3) 重演域过滤语义: 仅列表内 encoded universe 被发送; 空列表 = 全部发送
    void test_replayUniverseFilter() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.path() + "/filt.artrec";
        const quint32 kFrames = 3;
        writeReplayFile(path, 30, kFrames);

        // 3a) 过滤 {0x002}: 每帧只发 u2 → 共 3 帧
        {
            ArtRecReader r;
            QVERIFY(r.open(path));
            const auto unis = r.universes();
            const QList<quint16> filter = { quint16(0x002) };
            int sent = 0;
            qint64 fi, ts;
            QMap<int, QByteArray> data;
            while (r.readNextFrame(fi, ts, data)) {
                for (auto it = data.constBegin(); it != data.constEnd(); ++it) {
                    const quint16 enc = unis[it.key()].encoded();
                    if (filter.isEmpty() || filter.contains(enc)) {
                        QCOMPARE(enc, quint16(0x002));
                        ++sent;
                    }
                }
            }
            QCOMPARE(sent, int(kFrames));   // 3 帧 × 1 universe
            r.close();
        }
        // 3b) 空过滤: 全部发送 → 3 帧 × 2 universe = 6
        {
            ArtRecReader r;
            QVERIFY(r.open(path));
            const auto unis = r.universes();
            const QList<quint16> filter;
            int sent = 0;
            qint64 fi, ts;
            QMap<int, QByteArray> data;
            while (r.readNextFrame(fi, ts, data)) {
                for (auto it = data.constBegin(); it != data.constEnd(); ++it) {
                    const quint16 enc = unis[it.key()].encoded();
                    if (filter.isEmpty() || filter.contains(enc)) ++sent;
                }
            }
            QCOMPARE(sent, int(kFrames) * 2);
            r.close();
        }
    }

    // 4) 重演重启: 读完 close 后重新 open 从第一帧开始 (再次点击"开始重演")
    void test_replayRestart_reopenFromHead() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.path() + "/again.artrec";
        writeReplayFile(path, 30, 4);

        ArtRecReader r;
        QVERIFY(r.open(path));
        qint64 fi, ts;
        QMap<int, QByteArray> data;
        while (r.readNextFrame(fi, ts, data)) { /* 读到末尾 */ }
        r.close();

        // 重开: 首帧回到 index 0, 数据与写入模式一致
        QVERIFY(r.open(path));
        QVERIFY(r.readNextFrame(fi, ts, data));
        QCOMPARE(fi, qint64(0));
        QCOMPARE(ts, qint64(0));
        QCOMPARE(data.size(), 2);
        const auto unis = r.universes();
        for (auto it = data.constBegin(); it != data.constEnd(); ++it) {
            const quint16 enc = unis[it.key()].encoded();
            const char expect = (enc == 0x001) ? char(1) : char(100);
            QCOMPARE(it.value().at(0), expect);
        }
        r.close();
    }

    // 5) 内建模式从头重播: 播放中途停止 → 重新 start 从第 0 帧吐完整序列
    //    (对应按键修复: 重演中再点"开始重演" = stopInputTab + startInputTab)
    void test_builtin_restartReplaysFromFirstFrame() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.path() + "/again_src.artrec";
        writeReplayFile(path, 30, 4);   // 4 帧 × 2 universe = 8 LightFrame

        auto *src = ProtocolFactory::createSource(ProtocolType::ArtRecFile);
        QVERIFY(src);
        ConnectionParams p;
        p.filePath      = path;
        p.playbackSpeed = 1.0;          // 1 倍速 (interval≈33ms), 保证第一段确系中途停止
        p.loopPlayback  = false;

        // 第一段: 播 ~50ms 后中途停止 (只吐出前 1~2 帧)
        {
            QSignalSpy spy(src, &IProtocolSource::frameReceived);
            QVERIFY(src->start(p));
            QTest::qWait(50);
            src->stop();
            QVERIFY(!src->isRunning());
            QVERIFY(spy.count() < 8);            // 确系中途停止, 未播完
        }

        // 第二段: 重新 start → 从头重播完整序列
        auto *fsrc = static_cast<ArtRecFileSource *>(src);
        QSignalSpy spy(src, &IProtocolSource::frameReceived);
        QSignalSpy spyFin(fsrc, &ArtRecFileSource::playbackFinished);
        QVERIFY(src->start(p));
        QTest::qWait(600);

        QCOMPARE(spy.count(), 8);                // 完整 4 帧 × 2 域
        QCOMPARE(spyFin.count(), 1);             // 末尾自动结束
        QVERIFY(!src->isRunning());

        // 首帧 = 文件第 0 帧 (u1 通道值 1), 而非续播中途位置
        const LightFrame first = qvariant_cast<LightFrame>(spy.at(0).at(0));
        QCOMPARE(first.universe, quint16(0x001));
        QCOMPARE(first.dmxData.at(0), char(1));
        QCOMPARE(first.timestampUs, qint64(0));

        src->stop();                             // 幂等
        delete src;
    }
};

QTEST_MAIN(TestFileReplay)
#include "TestFileReplay.moc"

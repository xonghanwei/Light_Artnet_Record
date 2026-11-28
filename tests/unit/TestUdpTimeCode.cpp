// TestUdpTimeCode.cpp — LATCU 约定 UDP 时间码时钟测试
//
// 覆盖:
//   - 报文解析 (合法 / 长度不足 / magic 错误 / 时间码越界)
//   - 真实 UDP 收包 → frameTick 帧号与时间戳换算
//   - 非法报文静默丢弃 (不发 frameTick)
#include <QtTest>
#include <QSignalSpy>
#include <QUdpSocket>
#include <cstring>
#include "UdpTimeCodeClock.h"
#include "SyncTypes.h"

class TestUdpTimeCode : public QObject {
    Q_OBJECT

private:
    // 构造 LATCU 报文: "LATCU001" + int64 小端 tcUs
    static QByteArray makePacket(qint64 us) {
        QByteArray p(16, '\0');
        std::memcpy(p.data(), "LATCU001", 8);
        const quint64 v = quint64(us);
        for (int i = 0; i < 8; ++i)
            p[8 + i] = char((v >> (8 * i)) & 0xFF);
        return p;
    }

    static quint16 freePort() {
        QUdpSocket s;
        if (!s.bind(QHostAddress(QHostAddress::LocalHost), 0)) return 0;
        const quint16 p = s.localPort();
        s.close();
        return p;
    }

private slots:
    void parse_valid() {
        qint64 us = -1;
        QVERIFY(UdpTimeCodeClock::parsePacket(makePacket(1000000), us));
        QCOMPARE(us, qint64(1000000));

        QVERIFY(UdpTimeCodeClock::parsePacket(makePacket(0), us));
        QCOMPARE(us, qint64(0));

        QVERIFY(UdpTimeCodeClock::parsePacket(makePacket(360000000000LL), us));
        QCOMPARE(us, qint64(360000000000LL));
    }

    void parse_invalid() {
        qint64 us = 0;

        // 长度不足
        QVERIFY(!UdpTimeCodeClock::parsePacket(QByteArray(15, '\0'), us));

        // magic 错误
        QByteArray bad = makePacket(1000);
        bad[0] = 'X';
        QVERIFY(!UdpTimeCodeClock::parsePacket(bad, us));

        // 时间码越界 (> 100 小时)
        QVERIFY(!UdpTimeCodeClock::parsePacket(makePacket(360000000001LL), us));

        // 全 0xFF (= -1, 负数)
        QVERIFY(!UdpTimeCodeClock::parsePacket(makePacket(-1), us));
    }

    void receive_valid() {
        const quint16 port = freePort();
        QVERIFY(port != 0);

        UdpTimeCodeClock clk;
        SyncClockConfig cfg;
        cfg.frameRate = 30;
        cfg.udpTimeCodePort = port;
        cfg.udpBindAddress = QStringLiteral("127.0.0.1");

        QSignalSpy spy(&clk, &ISyncClock::frameTick);
        QVERIFY(clk.start(cfg));
        QVERIFY(clk.isRunning());

        QUdpSocket tx;
        const QByteArray pkt = makePacket(1000000);   // 1s → 30 帧
        QCOMPARE(tx.writeDatagram(pkt, QHostAddress::LocalHost, port), qint64(pkt.size()));

        QTRY_VERIFY_WITH_TIMEOUT(spy.count() >= 1, 2000);
        const QList<QVariant> args = spy.at(0);
        QCOMPARE(args.at(0).toLongLong(), 30LL);        // frameIndex
        QCOMPARE(args.at(1).toLongLong(), 1000000LL);   // timestampUs
        QCOMPARE(clk.currentTimestampUs(), qint64(1000000));

        clk.stop();
        QVERIFY(!clk.isRunning());
    }

    void invalid_ignored() {
        const quint16 port = freePort();
        QVERIFY(port != 0);

        UdpTimeCodeClock clk;
        SyncClockConfig cfg;
        cfg.frameRate = 30;
        cfg.udpTimeCodePort = port;
        cfg.udpBindAddress = QStringLiteral("127.0.0.1");

        QSignalSpy spy(&clk, &ISyncClock::frameTick);
        QVERIFY(clk.start(cfg));

        QUdpSocket tx;
        QByteArray bad(16, '\0');
        std::memcpy(bad.data(), "XXXXX001", 8);
        tx.writeDatagram(bad, QHostAddress::LocalHost, port);

        QTest::qWait(150);
        QCOMPARE(spy.count(), 0);
        QCOMPARE(clk.currentTimestampUs(), qint64(-1));

        clk.stop();
    }

    // JSON 报文解析: 主机播放器时间码格式
    void json_parse_valid() {
        const QByteArray pkt = R"({
          "role": "host", "fps": 29.970, "frameIndex": 12345,
          "ptsUs": 411729, "timecode": "00:06:51:15",
          "wallMs": 1732600000000, "seq": 12346,
          "material": "片头_showcase.mp4", "materialIndex": 2
        })";

        UdpTimeCodeClock::JsonPacket jp;
        QVERIFY(UdpTimeCodeClock::parseJsonPacket(pkt, jp));
        QCOMPARE(jp.frameIndex, 12345LL);
        QCOMPARE(jp.seq, 12346LL);
        QCOMPARE(jp.materialIndex, 2);
        QCOMPARE(jp.material, QString::fromUtf8("片头_showcase.mp4"));
        QCOMPARE(jp.timecode, QStringLiteral("00:06:51:15"));
        QVERIFY(qAbs(jp.fps - 29.970) < 0.001);
    }

    void json_parse_invalid() {
        UdpTimeCodeClock::JsonPacket jp;
        QVERIFY(!UdpTimeCodeClock::parseJsonPacket("not json", jp));
        QVERIFY(!UdpTimeCodeClock::parseJsonPacket("{\"role\":\"host\"}", jp));  // 无时间信息
        QVERIFY(!UdpTimeCodeClock::parseJsonPacket("{\"timecode\":", jp));       // 语法错误
    }

    // JSON 真实收包: 时间码换算 / seq 去重 / 素材切换通知
    void json_receive_dedup_material() {
        const quint16 port = freePort();
        QVERIFY(port != 0);

        UdpTimeCodeClock clk;
        SyncClockConfig cfg;
        cfg.frameRate = 30;
        cfg.udpTimeCodePort = port;
        cfg.udpBindAddress = QStringLiteral("127.0.0.1");

        QSignalSpy tick(&clk, &ISyncClock::frameTick);
        QSignalSpy mat(&clk, &ISyncClock::materialChanged);
        QSignalSpy frameSpy(&clk, &ISyncClock::timecodeFrame);
        QVERIFY(clk.start(cfg));

        QUdpSocket tx;
        auto send = [&](int seq, int materialIndex, const char *material) {
            const QByteArray p = QStringLiteral(
                R"({"role":"host","fps":29.970,"frameIndex":12345,)"
                R"("timecode":"00:06:51:15","seq":%1,)"
                R"("material":"%2","materialIndex":%3})")
                .arg(seq).arg(QString::fromUtf8(material)).arg(materialIndex)
                .toUtf8();
            tx.writeDatagram(p, QHostAddress::LocalHost, port);
        };

        send(10, 2, "片头_showcase.mp4");
        QTRY_VERIFY_WITH_TIMEOUT(tick.count() >= 1, 2000);
        QCOMPARE(tick.at(0).at(0).toLongLong(), 12345LL);
        QCOMPARE(tick.at(0).at(1).toLongLong(), 411500000LL);   // 12345 / 30fps

        // 完整上下文信号与 JSON 字段一致
        QCOMPARE(frameSpy.count(), 1);
        const TimecodeFrame tf = frameSpy.at(0).at(0).value<TimecodeFrame>();
        QCOMPARE(tf.role, QStringLiteral("host"));
        QCOMPARE(tf.sequence, 10LL);
        QCOMPARE(tf.materialIndex, 2);
        QCOMPARE(tf.timecode, QStringLiteral("00:06:51:15"));
        QCOMPARE(tf.ptsUs, 411500000LL);

        // 重复 seq → 去重, 不再发帧
        send(10, 2, "片头_showcase.mp4");
        QTest::qWait(100);
        QCOMPARE(tick.count(), 1);

        // 新 seq + 素材切换
        send(11, 3, "主节目.mp4");
        QTRY_VERIFY_WITH_TIMEOUT(tick.count() >= 2, 2000);
        QCOMPARE(clk.lastMaterialIndex(), 3);
        QCOMPARE(clk.lastMaterial(), QString::fromUtf8("主节目.mp4"));
        QVERIFY(mat.count() >= 2);                              // 首次 + 切换

        clk.stop();
    }

    // MTC Full Frame: F0 7F 7E 01 01 06 51 15 0F F7 (BCD)
    void sysex_parse_mtc_full_frame() {
        QByteArray pkt;
        const char bytes[] = { char(0xF0), 0x7F, 0x7E, 0x01, 0x01,
                               0x06, 0x51, 0x15, 0x0F, char(0xF7) };
        pkt.append(bytes, sizeof(bytes));

        UdpTimeCodeClock::SysExPacket sp;
        QVERIFY(UdpTimeCodeClock::parseSysExPacket(pkt, sp));
        QVERIFY(sp.hasTimecode);
        QCOMPARE(sp.fps, 24);                    // hh=0x06, 高 2 位=0 → 24fps
        QCOMPARE(sp.frameIndex, 592215LL);       // 06:51:15:15 @24
        QCOMPARE(sp.tsUs, 24675625000LL);

        // hh=0x46 → 帧率类型 2 → 30fps
        pkt[5] = char(0x46);
        QVERIFY(UdpTimeCodeClock::parseSysExPacket(pkt, sp));
        QCOMPARE(sp.fps, 30);
    }

    // SyncPlayer 素材 SysEx: F0 7D 00 'S' 'P' 01 10 00 02 <name> F7
    void sysex_parse_material() {
        QByteArray pkt;
        const char head[] = { char(0xF0), 0x7D, 0x00, 'S', 'P',
                              0x01, 0x10, 0x00, 0x02 };
        pkt.append(head, sizeof(head));
        pkt.append("piantou_showcase.mp4");
        pkt.append(char(0xF7));

        UdpTimeCodeClock::SysExPacket sp;
        QVERIFY(UdpTimeCodeClock::parseSysExPacket(pkt, sp));
        QVERIFY(!sp.hasTimecode);
        QCOMPARE(sp.materialIndex, 2);
        QCOMPARE(sp.material, QStringLiteral("piantou_showcase.mp4"));
    }

    // 同一数据报内 MTC + 素材 → 一帧 + 素材通知
    void sysex_receive_combined() {
        const quint16 port = freePort();
        QVERIFY(port != 0);

        UdpTimeCodeClock clk;
        SyncClockConfig cfg;
        cfg.frameRate = 30;
        cfg.udpTimeCodePort = port;
        cfg.udpBindAddress = QStringLiteral("127.0.0.1");

        QSignalSpy tick(&clk, &ISyncClock::frameTick);
        QSignalSpy mat(&clk, &ISyncClock::materialChanged);
        QSignalSpy frameSpy(&clk, &ISyncClock::timecodeFrame);
        QVERIFY(clk.start(cfg));

        QByteArray pkt;
        const char mtc[] = { char(0xF0), 0x7F, 0x7E, 0x01, 0x01,
                             0x06, 0x51, 0x15, 0x0F, char(0xF7) };
        const char matHead[] = { char(0xF0), 0x7D, 0x00, 'S', 'P',
                                 0x01, 0x10, 0x00, 0x02 };
        pkt.append(mtc, sizeof(mtc));
        pkt.append(matHead, sizeof(matHead));
        pkt.append("piantou_showcase.mp4");
        pkt.append(char(0xF7));

        QUdpSocket tx;
        tx.writeDatagram(pkt, QHostAddress::LocalHost, port);

        QTRY_VERIFY_WITH_TIMEOUT(tick.count() >= 1, 2000);
        QCOMPARE(tick.at(0).at(0).toLongLong(), 592215LL);
        QCOMPARE(tick.at(0).at(1).toLongLong(), 24675625000LL);
        QTRY_VERIFY_WITH_TIMEOUT(mat.count() >= 1, 2000);
        QCOMPARE(clk.lastMaterialIndex(), 2);
        QCOMPARE(clk.lastMaterial(), QStringLiteral("piantou_showcase.mp4"));
        QCOMPARE(frameSpy.count(), 1);
        const TimecodeFrame tf = frameSpy.at(0).at(0).value<TimecodeFrame>();
        QCOMPARE(tf.timecode, QStringLiteral("06:51:15:15"));
        QCOMPARE(tf.frameRate, 24.0);
        QCOMPARE(tf.materialIndex, 2);

        clk.stop();
    }
};

QTEST_MAIN(TestUdpTimeCode)
#include "TestUdpTimeCode.moc"

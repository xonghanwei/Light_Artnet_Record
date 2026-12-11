// TestPlaybackUniverseFilter.cpp — 回放 Universe 过滤 (1.5) C API 测试
//
// 覆盖:
//   - 默认不设置过滤: 输出文件内全部 Universe
//   - ans_set_playback_universe_filter 只输出选中域
//   - ans_clear_playback_universe_filter 恢复全输出
//   - ans_has_capability("playback-universe-filter") 能力位
//
// 方式: 本机 UDP 自环抓包, 解析 ArtDmx 的 net/subUni 判断实际输出域。
#include <QtTest>
#include <QTemporaryDir>
#include <QSet>
#include <QUdpSocket>

#include "ArtNetSdk.h"

namespace {

// 解析 ArtDmx 包的 15 位 encoded universe; 非 ArtDmx 返回 -1
int parseEncodedUniverse(const QByteArray& packet)
{
    if (packet.size() < 18) return -1;
    if (memcmp(packet.constData(), "Art-Net", 8) != 0) return -1;
    const int opCode = quint8(packet.at(8)) | (quint8(packet.at(9)) << 8);
    if (opCode != 0x5000) return -1;
    const int subUni = quint8(packet.at(14));
    const int net = quint8(packet.at(15));
    return (net << 8) | subUni;
}

// 收包直到 waitMs 结束, 返回出现过的 encoded universe 集合
QSet<int> drainUniverses(QUdpSocket& socket, int waitMs, bool* allZero = nullptr)
{
    if (allZero) *allZero = true;
    QSet<int> seen;
    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < waitMs) {
        while (socket.hasPendingDatagrams()) {
            QByteArray packet(int(socket.pendingDatagramSize()), '\0');
            socket.readDatagram(packet.data(), packet.size());
            const int universe = parseEncodedUniverse(packet);
            if (universe >= 0) {
                seen.insert(universe);
                if (allZero) {
                    if (packet.size() < 530) {
                        *allZero = false;
                    } else {
                        for (int i = 18; i < 530; ++i) {
                            if (packet.at(i) != '\0') {
                                *allZero = false;
                                break;
                            }
                        }
                    }
                }
            }
        }
        QTest::qWait(10);
    }
    return seen;
}

} // namespace

class TestPlaybackUniverseFilter : public QObject {
    Q_OBJECT

private:
    QTemporaryDir m_dir;

    // 生成 2 Universe (encoded 1 / 2) × frames 帧的 .artrec
    static bool makeRecording(const QString& path, int frames)
    {
        ArtNetSdk* sdk = ans_create();
        if (sdk == nullptr) return false;
        const int universes[2] = {1, 2};
        bool ok = ans_start_recording(sdk, path.toUtf8().constData(), 30, universes, 2) == 0;
        QByteArray dmxA(512, '\0');
        QByteArray dmxB(512, '\0');
        for (int frame = 0; ok && frame < frames; ++frame) {
            dmxA[0] = char(0xA0 + frame);
            dmxB[0] = char(0xB0 + frame);
            const unsigned char* data[2] = {
                reinterpret_cast<const unsigned char*>(dmxA.constData()),
                reinterpret_cast<const unsigned char*>(dmxB.constData())};
            const int lens[2] = {512, 512};
            ok = ans_record_frame(sdk, qint64(frame) * 33333LL, universes, data, lens, 2) == 0;
        }
        if (ok) ok = ans_stop_recording(sdk) == 0;
        ans_destroy(sdk);
        return ok;
    }

    struct Harness {
        ArtNetSdk* sdk = nullptr;
        QUdpSocket socket;
        quint16 port = 0;
    };

    bool openHarness(Harness& h, const QString& path)
    {
        if (!h.socket.bind(QHostAddress(QHostAddress::LocalHost), 0)) return false;
        h.port = h.socket.localPort();
        h.sdk = ans_create();
        if (h.sdk == nullptr) return false;
        if (ans_open_recording(h.sdk, path.toUtf8().constData()) != 0) return false;
        if (ans_add_artnet_target(h.sdk, "127.0.0.1", int(h.port)) < 0) return false;
        return ans_start_outputs(h.sdk) == 0;
    }

    static void closeHarness(Harness& h)
    {
        if (h.sdk != nullptr) {
            ans_blackout(h.sdk);
            ans_stop_outputs(h.sdk);
            ans_destroy(h.sdk);
            h.sdk = nullptr;
        }
        h.socket.close();
    }

private slots:
    void initTestCase() { QVERIFY(m_dir.isValid()); }

    void default_outputs_all_universes()
    {
        const QString rec = m_dir.filePath(QStringLiteral("all.artrec"));
        QVERIFY(makeRecording(rec, 4));

        Harness h;
        QVERIFY(openHarness(h, rec));
        QCOMPARE(ans_seek_frame(h.sdk, 0), 0);
        const QSet<int> seen = drainUniverses(h.socket, 300);
        closeHarness(h);

        QVERIFY2(seen.contains(1), "默认应输出 Universe 1");
        QVERIFY2(seen.contains(2), "默认应输出 Universe 2");
    }

    void filter_outputs_only_selected()
    {
        const QString rec = m_dir.filePath(QStringLiteral("filter.artrec"));
        QVERIFY(makeRecording(rec, 4));

        Harness h;
        QVERIFY(openHarness(h, rec));
        const int only[] = {1};
        QCOMPARE(ans_set_playback_universe_filter(h.sdk, only, 1), 0);
        QCOMPARE(ans_seek_frame(h.sdk, 1), 0);
        const QSet<int> seen = drainUniverses(h.socket, 300);
        closeHarness(h);

        QVERIFY2(seen.contains(1), "选中 Universe 1 应输出");
        QVERIFY2(!seen.contains(2), "未选中的 Universe 2 不应输出");
    }

    void clear_filter_restores_all()
    {
        const QString rec = m_dir.filePath(QStringLiteral("clear.artrec"));
        QVERIFY(makeRecording(rec, 4));

        Harness h;
        QVERIFY(openHarness(h, rec));
        const int only[] = {2};
        QCOMPARE(ans_set_playback_universe_filter(h.sdk, only, 1), 0);
        QCOMPARE(ans_clear_playback_universe_filter(h.sdk), 0);
        QCOMPARE(ans_seek_frame(h.sdk, 2), 0);
        const QSet<int> seen = drainUniverses(h.socket, 300);
        closeHarness(h);

        QVERIFY2(seen.contains(1), "清除过滤后应恢复 Universe 1");
        QVERIFY2(seen.contains(2), "清除过滤后应恢复 Universe 2");
    }

    void empty_filter_means_all()
    {
        const QString rec = m_dir.filePath(QStringLiteral("empty.artrec"));
        QVERIFY(makeRecording(rec, 4));

        Harness h;
        QVERIFY(openHarness(h, rec));
        QCOMPARE(ans_set_playback_universe_filter(h.sdk, nullptr, 0), 0);
        QCOMPARE(ans_seek_frame(h.sdk, 3), 0);
        const QSet<int> seen = drainUniverses(h.socket, 300);
        closeHarness(h);

        QVERIFY(seen.contains(1));
        QVERIFY(seen.contains(2));
    }

    void blackout_covers_all_output_universes()
    {
        const QString rec = m_dir.filePath(QStringLiteral("blackout.artrec"));
        QVERIFY(makeRecording(rec, 2));

        Harness h;
        QVERIFY(openHarness(h, rec));
        QCOMPARE(ans_seek_frame(h.sdk, 0), 0);
        const QSet<int> output = drainUniverses(h.socket, 300);
        QVERIFY(output.contains(1));
        QVERIFY(output.contains(2));

        QCOMPARE(ans_blackout(h.sdk), 0);
        bool allZero = false;
        const QSet<int> blacked = drainUniverses(h.socket, 300, &allZero);
        closeHarness(h);

        QVERIFY(blacked.contains(1));
        QVERIFY(blacked.contains(2));
        QVERIFY(allZero);
    }

    void capability_advertised()
    {
        QCOMPARE(ans_has_capability("playback-universe-filter"), 1);
        QCOMPARE(ans_has_capability("no-such-capability"), 0);
    }
};

QTEST_MAIN(TestPlaybackUniverseFilter)
#include "TestPlaybackUniverseFilter.moc"

// TestSdkReadFrames.cpp — SDK 批量读取的协议解析与容量边界回归测试
#include <QtTest>
#include <QTemporaryDir>
#include <QByteArray>
#include <cstring>

#include "ArtNetSdk.h"
#include "SacnFrameFormat.h"

class TestSdkReadFrames : public QObject {
    Q_OBJECT

private slots:
    void sacnPacketsAndCapacityBounds();

private:
    static QByteArray sacnPacket(quint16 universe, quint8 value) {
        QByteArray p(656, '\0');
        std::memcpy(p.data() + 20, "ASC-E1.17", 9);
        auto put32 = [&p](int off, quint32 v) {
            p[off] = char((v >> 24) & 0xFF);
            p[off + 1] = char((v >> 16) & 0xFF);
            p[off + 2] = char((v >> 8) & 0xFF);
            p[off + 3] = char(v & 0xFF);
        };
        auto put16 = [&p](int off, quint16 v) {
            p[off] = char((v >> 8) & 0xFF);
            p[off + 1] = char(v & 0xFF);
        };
        put32(34, 0x00000004u);
        put32(56, 0x00000002u);
        put16(131, universe);
        p[135] = 0x02;
        put16(141, 513);
        p[143] = 0x00;
        p[144] = char(value);
        return p;
    }
};

void TestSdkReadFrames::sacnPacketsAndCapacityBounds() {
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString path = dir.filePath("sdk-read.artsacn");

    SacnFrameFormat fmt;
    QScopedPointer<IFrameFileWriter> writer(fmt.createWriter());
    QVERIFY(writer);
    FileMeta meta;
    meta.frameRate = 30;
    meta.flags = FrameFileFlags::kTimecodeHasFrames;
    QVERIFY(writer->create(path, meta, {}));

    RecordFrame frame;
    frame.smpte.valid = true;
    frame.rawPackets.append(sacnPacket(1, 0x11));
    frame.rawPackets.append(sacnPacket(300, 0x22));
    QVERIFY(writer->writeFrame(frame));
    QVERIFY(writer->finalize());
    writer->close();

    ArtNetSdk *sdk = ans_create();
    QVERIFY(sdk);
    QVERIFY(ans_open_recording(sdk, path.toUtf8().constData()) == 0);

    AnsFrameInfo info;
    std::memset(&info, 0, sizeof(info));
    const int expectedBytes = int(2 * sizeof(AnsEndpointHeader) + 1024);
    int need = 0;

    // info 容量不足: 返回完整所需数据字节数, 不再返回伪成功或 0
    QCOMPARE(ans_read_frames(sdk, 0, 1, &info, 0, nullptr, 0, &need), -1);
    QCOMPARE(need, expectedBytes);

    // 两阶段查询: infos 可省略; 提供时容量必须覆盖全部实际帧
    QCOMPARE(ans_read_frames(sdk, 0, 1, nullptr, 0, nullptr, 0, &need), 1);
    QCOMPARE(need, expectedBytes);
    QCOMPARE(ans_read_frames(sdk, 0, 1, &info, 1, nullptr, 0, &need), 1);
    QCOMPARE(info.protocol, int(FRAME_PROTO_SACN));
    QCOMPARE(info.endpointCount, 2);
    QCOMPARE(need, expectedBytes);
    QCOMPARE(info.dataLength, need);

    // data 容量不足: 不写部分帧, 并报告完整所需容量
    QByteArray tooSmall(need - 1, char(0x5A));
    const QByteArray unchanged = tooSmall;
    QCOMPARE(ans_read_frames(sdk, 0, 1, &info, 1,
                             reinterpret_cast<unsigned char *>(tooSmall.data()),
                             tooSmall.size(), &need), -1);
    QCOMPARE(need, expectedBytes);
    QCOMPARE(tooSmall, unchanged);

    QByteArray data(need, '\0');
    int written = 0;
    QCOMPARE(ans_read_frames(sdk, 0, 1, &info, 1,
                             reinterpret_cast<unsigned char *>(data.data()),
                             data.size(), &written), 1);
    QCOMPARE(written, need);

    const char *cursor = data.constData();
    const int universes[2] = {1, 300};
    const quint8 values[2] = {0x11, 0x22};
    for (int i = 0; i < 2; ++i) {
        AnsEndpointHeader header;
        std::memcpy(&header, cursor, sizeof(header));
        QCOMPARE(header.protocol, int(FRAME_PROTO_SACN));
        QCOMPARE(header.address, universes[i]);
        QCOMPARE(header.length, 512);
        cursor += sizeof(header);
        QCOMPARE(quint8(cursor[0]), values[i]);
        cursor += header.length;
    }
    QCOMPARE(cursor - data.constData(), qint64(data.size()));

    ans_destroy(sdk);
}

QTEST_GUILESS_MAIN(TestSdkReadFrames)
#include "TestSdkReadFrames.moc"

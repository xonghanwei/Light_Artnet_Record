// TestArtRecPacketRecorder.cpp - ArtRec 逐包保存的读写闭环测试
#include <QtTest>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <cstring>
#include <memory>

#include "core/Common.h"
#include "recorder/ArtRecPacketRecorder.h"
#include "fileformat/ArtNetFrameFormat.h"

namespace {

// 协议依据: 18 字节固定头 + len 字节数据, 整包 = 18 + len (无起始码)
QByteArray makeArtDmx(quint8 net, quint8 subnet, quint8 uni, int len) {
    QByteArray p(18 + len, '\0');
    auto *d = reinterpret_cast<uchar *>(p.data());
    std::memcpy(d, ArtNet::ID_STRING, 8);
    d[8]  = 0x00;
    d[9]  = 0x50;                          // OpCode 0x5000 (小端)
    d[10] = 0x00;
    d[11] = 0x0E;                          // 协议版本 14
    d[12] = 0x01;                          // sequence
    d[14] = uchar(uni & 0x0F);
    d[15] = uchar(((net & 0x7F) << 4) | (subnet & 0x0F));
    d[16] = uchar((len >> 8) & 0xFF);
    d[17] = uchar(len & 0xFF);
    for (int i = 0; i < len; ++i)
        d[18 + i] = uchar((i * 3) & 0xFF);
    return p;
}

} // namespace

class TestArtRecPacketRecorder : public QObject {
    Q_OBJECT
private slots:
    void recordsPacketsToV2File();
    void rejectsInvalidPacket();
    void startWithoutPathFails();
};

void TestArtRecPacketRecorder::recordsPacketsToV2File() {
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString path = dir.filePath(QStringLiteral("cdc_capture.artrec"));

    ArtRecPacketRecorder recorder;
    QSignalSpy errorSpy(&recorder, &ArtRecPacketRecorder::errorOccurred);

    QVERIFY(recorder.start(path, 30));
    QVERIFY(recorder.isRecording());

    const QByteArray p0 = makeArtDmx(0, 0, 0, 24);
    const QByteArray p1 = makeArtDmx(0, 0, 0, 48);
    const QByteArray p2 = makeArtDmx(1, 2, 3, 12);
    const QByteArray p3 = makeArtDmx(0, 0, 0, 512);   // 530 字节标准满帧
    QVERIFY(recorder.recordPacket(p0, 0));
    QVERIFY(recorder.recordPacket(p1, 40000));      // 40ms → 第 1 个 30fps tick
    QVERIFY(recorder.recordPacket(p2, 80000));      // 80ms → 第 2 个 tick
    QVERIFY(recorder.recordPacket(p3, 120000));
    QCOMPARE(recorder.packetsWritten(), qint64(4));
    QCOMPARE(recorder.bytesWritten(), qint64(p0.size() + p1.size() + p2.size() + p3.size()));

    recorder.stop();
    QVERIFY(!recorder.isRecording());
    QCOMPARE(errorSpy.count(), 0);

    // 读回校验: v2 容器 / Art-Net 协议 / 帧数与包内容
    ArtNetFrameFormat format;
    std::unique_ptr<IFrameFileReader> reader(format.createReader());
    QVERIFY(reader);
    QVERIFY(reader->open(path));
    QCOMPARE(reader->meta().protocol, quint8(FRAME_PROTO_ARTNET));
    QCOMPARE(int(reader->meta().frameRate), 30);
    QCOMPARE(reader->frameCount(), qint64(4));

    RecordFrame frame;
    QVERIFY(reader->readNextFrame(frame));
    QCOMPARE(frame.rawPackets.size(), 1);
    const QByteArray &saved = frame.rawPackets.at(0);
    QVERIFY(saved.size() >= 18);
    QCOMPARE(std::memcmp(saved.constData(), ArtNet::ID_STRING, 8), 0);
    reader->close();
}

void TestArtRecPacketRecorder::rejectsInvalidPacket() {
    QTemporaryDir dir;
    QVERIFY(dir.isValid());

    ArtRecPacketRecorder recorder;
    QVERIFY(recorder.start(dir.filePath(QStringLiteral("invalid.artrec")), 30));

    // Length=3 为奇数 → 跳过, 但不算写入
    QVERIFY(!recorder.recordPacket(makeArtDmx(0, 0, 0, 3), 0));
    QCOMPARE(recorder.packetsWritten(), qint64(0));
    QCOMPARE(recorder.packetsSkipped(), qint64(1));

    // 旧 19+N 口径 (531 字节含起始码) → 整包 ≠ 18+Length, 跳过
    QByteArray legacy = makeArtDmx(0, 0, 0, 512);
    legacy.insert(18, char(0x00));
    QVERIFY(!recorder.recordPacket(legacy, 0));
    QCOMPARE(recorder.packetsSkipped(), qint64(2));
    recorder.stop();

    // 未开始录制时同样拒绝
    QVERIFY(!recorder.recordPacket(makeArtDmx(0, 0, 0, 4), 0));
}

void TestArtRecPacketRecorder::startWithoutPathFails() {
    ArtRecPacketRecorder recorder;
    QSignalSpy errorSpy(&recorder, &ArtRecPacketRecorder::errorOccurred);
    QVERIFY(!recorder.start(QString(), 30));
    QVERIFY(!recorder.isRecording());
    QCOMPARE(errorSpy.count(), 1);
}

QTEST_MAIN(TestArtRecPacketRecorder)
#include "TestArtRecPacketRecorder.moc"

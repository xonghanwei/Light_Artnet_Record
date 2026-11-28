// TestFrameFile.cpp — 文件格式抽象层 v2 冻结版单元测试
#include <QtTest>
#include <QTemporaryDir>
#include <QFile>
#include <cstring>

#include "FrameFileTypes.h"
#include "ArtNetFrameFormat.h"
#include "Dmx512FrameFormat.h"
#include "SacnFrameFormat.h"
#include "FileFormatFactory.h"
#include "ArtRecWriter.h"

class TestFrameFile : public QObject {
    Q_OBJECT

private slots:
    void artNetRawRoundTrip();
    void frameLevelTimecodeKeepsLast();
    void dmx512RoundTrip();
    void sacnRoundTrip();
    void batchReadSemantics();
    void corruptFrameSkipped();
    void dmxEndpointValidationAndDedup();
    void mediaNameLengthBoundary();
    void emptyFileOmitsIndex();
    void oversizedIndexRejected();
    void invalidMediaOffsetAndLengthRejected();
    void invalidSmpteRejected();
    void blockPayloadLengthMismatchSkipped();
    void invalidDmxBlocksHandled();
    void v1ReadOnly();
    void unknownFormatRejected();

private:
    static QByteArray artDmx(quint16 portAddr, quint8 seq, quint8 val) {
        QByteArray p(19 + 512, '\0');
        std::memcpy(p.data(), "Art-Net\0", 8);
        p[8] = 0x00; p[9] = 0x50;          // OpCode 0x5000 (小端)
        p[10] = 0x00; p[11] = 0x0E;        // ProtVer 14 (大端)
        p[12] = char(seq);                  // Sequence (写入时被替换)
        p[13] = 0x00;                       // SubUni
        p[14] = char(portAddr & 0xFF);
        p[15] = char((portAddr >> 8) & 0x7F);
        p[16] = 0x02; p[17] = 0x00;        // Length 512 (大端)
        p[18] = 0x00;                       // Start Code
        p[19] = char(val);
        return p;
    }

    static QByteArray sacnPacket(quint8 seq, quint16 universe, quint8 val) {
        QByteArray p(656, '\0');                 // 完整 E1.31 Data 包 (20B 前导 + 512 槽位)
        std::memcpy(p.data() + 20, "ASC-E1.17", 9);   // ACN Packet Identifier
        auto put32 = [&](int off, quint32 v) {
            p[off] = char((v >> 24) & 0xFF); p[off + 1] = char((v >> 16) & 0xFF);
            p[off + 2] = char((v >> 8) & 0xFF); p[off + 3] = char(v & 0xFF);
        };
        auto put16 = [&](int off, quint16 v) {
            p[off] = char((v >> 8) & 0xFF); p[off + 1] = char(v & 0xFF);
        };
        put32(34, 0x00000004u);             // Root Vector
        put32(56, 0x00000002u);             // Framing Vector
        p[129] = char(seq);
        put16(131, universe);
        p[135] = 0x02;                      // DMP Vector
        put16(141, 513);                    // Property Value Count
        p[143] = 0x00;                      // Start Code
        p[144] = char(val);
        return p;
    }

    static QByteArray dmx(int seed) {
        QByteArray b(512, '\0');
        b[0] = char(seed & 0xFF);
        b[1] = char((seed * 3) & 0xFF);
        return b;
    }

    static quint16 readLe16(const QByteArray &raw, int pos) {
        return quint16(quint8(raw.at(pos)) | (quint16(quint8(raw.at(pos + 1))) << 8));
    }

    static quint32 readLe32(const QByteArray &raw, int pos) {
        return quint32(quint8(raw.at(pos))) | (quint32(quint8(raw.at(pos + 1))) << 8)
             | (quint32(quint8(raw.at(pos + 2))) << 16)
             | (quint32(quint8(raw.at(pos + 3))) << 24);
    }

    static quint64 readLe64(const QByteArray &raw, int pos) {
        quint64 value = 0;
        for (int i = 0; i < 8; ++i)
            value |= quint64(quint8(raw.at(pos + i))) << (8 * i);
        return value;
    }

    static void writeLe16(QByteArray &raw, int pos, quint16 value) {
        raw[pos] = char(value & 0xFF);
        raw[pos + 1] = char((value >> 8) & 0xFF);
    }

    static void writeLe32(QByteArray &raw, int pos, quint32 value) {
        for (int i = 0; i < 4; ++i) raw[pos + i] = char((value >> (8 * i)) & 0xFF);
    }

    static void writeLe64(QByteArray &raw, int pos, quint64 value) {
        for (int i = 0; i < 8; ++i) raw[pos + i] = char((value >> (8 * i)) & 0xFF);
    }

    static QByteArray readBinary(const QString &path) {
        QFile file(path);
        if (!file.open(QIODevice::ReadOnly)) return QByteArray();
        return file.readAll();
    }

    static bool writeBinary(const QString &path, const QByteArray &raw) {
        QFile file(path);
        if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) return false;
        return file.write(raw) == qint64(raw.size());
    }

    static qint64 firstFrameOffset(const QByteArray &raw) {
        if (raw.size() < 48) return -1;
        const quint64 index = readLe64(raw, 40);
        if (index == 0 || index + 8 > quint64(raw.size())) return -1;
        return qint64(readLe64(raw, int(index)));
    }
};

void TestFrameFile::artNetRawRoundTrip() {
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString path = dir.filePath("raw.artrec");

    ArtNetFrameFormat fmt;
    QScopedPointer<IFrameFileWriter> writer(fmt.createWriter());
    QVERIFY(writer);

    FileMeta meta;
    meta.frameRate = 25;
    meta.flags = FrameFileFlags::kTimecodeHasFrames;   // 帧级时码
    QVERIFY(writer->create(path, meta, {}));

    const int frames = 6;
    for (int i = 0; i < frames; ++i) {
        RecordFrame f;
        f.smpte.hours = 0; f.smpte.minutes = 0; f.smpte.seconds = 0;
        f.smpte.frames = quint8(i); f.smpte.valid = true;
        f.flags = FRAME_FLAG_DATA_CHANGED;
        f.rawPackets.append(artDmx(1, 0xAA, quint8(i * 10)));
        f.rawPackets.append(artDmx(2, 0xAA, quint8(i * 10 + 1)));
        QVERIFY(writer->writeFrame(f));
    }
    QVERIFY(writer->finalize());
    writer->close();

    QString error;
    QScopedPointer<IFrameFileReader> reader(
        FileFormatFactory::instance().openReader(path, &error));
    QVERIFY2(reader, qPrintable(error));
    QCOMPARE(reader->meta().version, quint16(0x0201));
    QCOMPARE(reader->meta().frameRate, quint16(25));
    QCOMPARE(reader->meta().protocol, quint8(FRAME_PROTO_ARTNET));
    QCOMPARE(reader->meta().totalFrames, quint32(frames));
    QCOMPARE(reader->endpoints().size(), 0);
    QCOMPARE(reader->frameCount(), qint64(frames));

    QVector<RecordFrame> out;
    QCOMPARE(reader->readFrames(0, 1, out), qint64(1));
    QCOMPARE(out.at(0).rawPackets.size(), 2);
    QCOMPARE(out.at(0).endpointData.size(), 0);
    // 原始包完整落盘, Sequence 被替换为帧号
    QCOMPARE(out.at(0).rawPackets.at(0).size(), 531);
    QCOMPARE(quint8(out.at(0).rawPackets.at(0).at(12)), quint8(0));
    QCOMPARE(quint8(out.at(0).rawPackets.at(0).at(19)), quint8(0));

    QCOMPARE(reader->readFrames(3, 1, out), qint64(1));
    QCOMPARE(out.at(0).frameIndex, quint32(3));
    QCOMPARE(quint8(out.at(0).rawPackets.at(0).at(12)), quint8(3));
    QCOMPARE(quint8(out.at(0).rawPackets.at(1).at(19)), quint8(31));
    QCOMPARE(out.at(0).smpte.frames, quint8(3));

    // 最近帧定位
    SmpteTimecode tc; tc.frames = 5; tc.valid = true;
    QCOMPARE(reader->findFrameBySmpte(tc), qint64(5));
    tc.frames = 0;
    QCOMPARE(reader->findFrameBySmpte(tc), qint64(0));

    // 预留接口: 单帧读 / 时间码查询 / 下界 / 精确首帧
    RecordFrame one;
    QCOMPARE(reader->readFrame(2, one), qint64(1));
    QCOMPARE(one.frameIndex, quint32(2));
    SmpteTimecode at;
    QVERIFY(reader->timecodeAt(3, at));
    QCOMPARE(at.frames, quint8(3));
    SmpteTimecode target; target.frames = 4; target.valid = true;
    QCOMPARE(reader->findFirstFrameAtOrAfter(target), qint64(4));
    QCOMPARE(reader->firstFrameWithTimecode(target), qint64(4));
    SmpteTimecode missing; missing.frames = 9; missing.valid = true;
    QCOMPARE(reader->firstFrameWithTimecode(missing), qint64(-1));
    QVector<RecordFrame> viaTc;
    QCOMPARE(reader->readFramesAtTimecode(target, 2, viaTc), qint64(2));
    QCOMPARE(viaTc.at(0).frameIndex, quint32(4));
}

void TestFrameFile::frameLevelTimecodeKeepsLast() {
    QTemporaryDir dir;
    const QString path = dir.filePath("dedup.artrec");

    ArtNetFrameFormat fmt;
    QScopedPointer<IFrameFileWriter> writer(fmt.createWriter());
    FileMeta meta;
    meta.frameRate = 25;
    meta.flags = FrameFileFlags::kTimecodeHasFrames;
    QVERIFY(writer->create(path, meta, {}));

    auto make = [](int second, quint8 val) {
        RecordFrame f;
        f.smpte.seconds = quint8(second);
        f.smpte.frames = 0;
        f.smpte.valid = true;
        f.rawPackets.append(artDmx(1, 0, val));
        return f;
    };
    // 0s, 0s(重复), 1s, 0s(倒退) → 保留最后的 0s(值2) + 1s
    QVERIFY(writer->writeFrame(make(0, 1)));
    QVERIFY(writer->writeFrame(make(0, 2)));
    QVERIFY(writer->writeFrame(make(1, 3)));
    QVERIFY(writer->writeFrame(make(0, 9)));   // 倒退, 丢弃
    QVERIFY(writer->finalize());
    writer->close();

    QString error;
    QScopedPointer<IFrameFileReader> reader(
        FileFormatFactory::instance().openReader(path, &error));
    QVERIFY2(reader, qPrintable(error));
    QCOMPARE(reader->frameCount(), qint64(2));

    QVector<RecordFrame> out;
    QCOMPARE(reader->readFrames(0, 2, out), qint64(2));
    QCOMPARE(quint8(out.at(0).rawPackets.at(0).at(19)), quint8(2));   // 保留最后一帧
    QCOMPARE(quint8(out.at(1).rawPackets.at(0).at(19)), quint8(3));
}

void TestFrameFile::dmx512RoundTrip() {
    QTemporaryDir dir;
    const QString path = dir.filePath("dmx.artdmx");

    Dmx512FrameFormat fmt;
    QScopedPointer<IFrameFileWriter> writer(fmt.createWriter());
    QVERIFY(writer);

    FileMeta meta;
    meta.frameRate = 25;
    meta.sourceName = QStringLiteral("DMX Box");
    QList<Endpoint> eps;
    Endpoint ep1; ep1.protocol = FRAME_PROTO_DMX512; ep1.universe = 1;
    ep1.comPort = QStringLiteral("COM3");
    Endpoint ep2; ep2.protocol = FRAME_PROTO_DMX512; ep2.universe = 2;
    ep2.comPort = QStringLiteral("/dev/ttyUSB0");
    eps << ep1 << ep2;
    QVERIFY(writer->create(path, meta, eps));

    for (int i = 0; i < 4; ++i) {
        RecordFrame f;
        f.timestampUs = qint64(i) * 40000;   // 秒级模式按经过时间生成时码
        f.endpointData.insert(0, dmx(i * 10));
        f.endpointData.insert(1, dmx(i * 10 + 1));
        QVERIFY(writer->writeFrame(f));
    }
    QVERIFY(writer->finalize());
    writer->close();

    QString error;
    QScopedPointer<IFrameFileReader> reader(
        FileFormatFactory::instance().openReader(path, &error));
    QVERIFY2(reader, qPrintable(error));
    QCOMPARE(reader->meta().protocol, quint8(FRAME_PROTO_DMX512));
    QCOMPARE(reader->endpoints().size(), 2);
    QCOMPARE(reader->endpoints().at(0).universe, quint16(1));
    QCOMPARE(reader->endpoints().at(0).comPort, QStringLiteral("COM3"));
    QCOMPARE(reader->endpoints().at(1).comPort, QStringLiteral("/dev/ttyUSB0"));
    QCOMPARE(reader->meta().sourceName, QStringLiteral("DMX Box"));

    QVector<RecordFrame> out;
    QCOMPARE(reader->readFrames(2, 1, out), qint64(1));
    QCOMPARE(out.at(0).endpointData.size(), 2);
    QCOMPARE(out.at(0).endpointData.value(0).at(0), char(20));
    QCOMPARE(out.at(0).endpointData.value(1).at(0), char(21));
    QCOMPARE(out.at(0).smpte.frames, quint8(2));
    QCOMPARE(out.at(0).smpte.seconds, quint8(0));
}

void TestFrameFile::sacnRoundTrip() {
    QTemporaryDir dir;
    const QString path = dir.filePath("sacn.artsacn");

    SacnFrameFormat fmt;
    QScopedPointer<IFrameFileWriter> writer(fmt.createWriter());
    QVERIFY(writer);

    FileMeta meta;
    meta.frameRate = 30;
    meta.flags = FrameFileFlags::kTimecodeHasFrames;
    meta.sourceName = QStringLiteral("Node-A");
    meta.sourceCid = QByteArray(16, char(0x11));
    QVERIFY(writer->create(path, meta, {}));

    for (int i = 0; i < 3; ++i) {
        RecordFrame f;
        f.smpte.frames = quint8(i);
        f.smpte.valid = true;
        f.rawPackets.append(sacnPacket(0x55, 1, quint8(i * 7)));
        QVERIFY(writer->writeFrame(f));
    }
    QVERIFY(writer->finalize());
    writer->close();

    QString error;
    QScopedPointer<IFrameFileReader> reader(
        FileFormatFactory::instance().openReader(path, &error));
    QVERIFY2(reader, qPrintable(error));
    QCOMPARE(reader->meta().protocol, quint8(FRAME_PROTO_SACN));
    QCOMPARE(reader->meta().sourceName, QStringLiteral("Node-A"));
    QCOMPARE(reader->meta().sourceCid.size(), 16);
    QCOMPARE(reader->endpoints().size(), 0);

    QVector<RecordFrame> out;
    QCOMPARE(reader->readFrames(1, 1, out), qint64(1));
    QCOMPARE(out.at(0).rawPackets.size(), 1);
    QCOMPARE(quint8(out.at(0).rawPackets.at(0).at(129)), quint8(1));  // Sequence 已替换
    QCOMPARE(quint8(out.at(0).rawPackets.at(0).at(144)), quint8(7));
}

void TestFrameFile::batchReadSemantics() {
    QTemporaryDir dir;
    const QString path = dir.filePath("batch.artdmx");

    Dmx512FrameFormat fmt;
    QScopedPointer<IFrameFileWriter> writer(fmt.createWriter());
    QList<Endpoint> eps;
    Endpoint ep; ep.universe = 1; ep.comPort = QStringLiteral("COM1");
    eps << ep;

    FileMeta meta;
    meta.frameRate = 25;
    QVERIFY(writer->create(path, meta, eps));
    for (int i = 0; i < 5; ++i) {
        RecordFrame f;
        f.timestampUs = qint64(i) * 40000;   // 25fps 一帧
        f.endpointData.insert(0, dmx(i));
        QVERIFY(writer->writeFrame(f));
    }
    QVERIFY(writer->finalize());
    writer->close();

    QString error;
    QScopedPointer<IFrameFileReader> reader(
        FileFormatFactory::instance().openReader(path, &error));
    QVERIFY2(reader, qPrintable(error));

    QVector<RecordFrame> out;
    QCOMPARE(reader->readFrames(1, 3, out), qint64(3));
    for (int i = 0; i < 3; ++i) {
        QCOMPARE(out.at(i).frameIndex, quint32(1 + i));
        QCOMPARE(out.at(i).endpointData.value(0).at(0), char(1 + i));
    }
    QCOMPARE(reader->readFrames(3, 10, out), qint64(2));
    QCOMPARE(reader->readFrames(5, 1, out), qint64(0));
    QCOMPARE(reader->readFrames(-1, 1, out), qint64(0));
    QCOMPARE(reader->readFrames(0, 0, out), qint64(0));

    SmpteTimecode tc;
    tc.frames = 2;
    QCOMPARE(reader->findFrameBySmpte(tc), qint64(2));

    QVERIFY(reader->seek(2));
    RecordFrame one;
    QVERIFY(reader->readNextFrame(one));
    QCOMPARE(one.frameIndex, quint32(2));
    QVERIFY(reader->readNextFrame(one));
    QCOMPARE(one.frameIndex, quint32(3));
}

void TestFrameFile::corruptFrameSkipped() {
    QTemporaryDir dir;
    const QString path = dir.filePath("corrupt.artrec");

    ArtNetFrameFormat fmt;
    QScopedPointer<IFrameFileWriter> writer(fmt.createWriter());
    FileMeta meta;
    meta.frameRate = 30;
    meta.flags = FrameFileFlags::kTimecodeHasFrames;
    QVERIFY(writer->create(path, meta, {}));
    for (int i = 0; i < 3; ++i) {
        RecordFrame f;
        f.smpte.frames = quint8(i);
        f.smpte.valid = true;
        f.rawPackets.append(artDmx(1, 0, quint8(i + 1)));
        QVERIFY(writer->writeFrame(f));
    }
    QVERIFY(writer->finalize());
    writer->close();

    QFile file(path);
    QVERIFY(file.open(QIODevice::ReadOnly));
    QByteArray raw = file.readAll();
    file.close();
    auto le32 = [&raw](int pos) {
        return quint32(quint8(raw.at(pos))) | (quint32(quint8(raw.at(pos + 1))) << 8)
             | (quint32(quint8(raw.at(pos + 2))) << 16)
             | (quint32(quint8(raw.at(pos + 3))) << 24);
    };
    auto le64 = [&raw](int pos) {
        quint64 v = 0;
        for (int i = 0; i < 8; ++i) v |= quint64(quint8(raw.at(pos + i))) << (8 * i);
        return v;
    };
    const quint32 frames = le32(20);
    const quint64 indexOffset = le64(40);
    QCOMPARE(frames, quint32(3));
    QVERIFY(indexOffset + frames * 8 <= quint64(raw.size()));

    // 保留索引与 AFRM, 仅破坏第 1 帧 AEND, 验证读取时能跳过并继续第 2 帧.
    const qint64 badOffset = qint64(le64(int(indexOffset) + 8));
    const quint32 badLength = le32(int(badOffset) + 4);
    const int badEnd = int(badOffset + 8 + badLength);
    QVERIFY(badEnd + 4 <= raw.size());
    raw.replace(badEnd, 4, QByteArray("BAD!"));
    QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
    QCOMPARE(file.write(raw), qint64(raw.size()));
    file.close();

    QString error;
    QScopedPointer<IFrameFileReader> reader(
        FileFormatFactory::instance().openReader(path, &error));
    QVERIFY2(reader, qPrintable(error));
    QVector<RecordFrame> out;
    QCOMPARE(reader->readFrames(0, 3, out), qint64(2));
    QCOMPARE(out.at(0).frameIndex, quint32(0));
    QCOMPARE(out.at(1).frameIndex, quint32(2));

    QVERIFY(reader->seek(1));
    RecordFrame next;
    QVERIFY(reader->readNextFrame(next));
    QCOMPARE(next.frameIndex, quint32(2));
}

void TestFrameFile::dmxEndpointValidationAndDedup() {
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    Dmx512FrameFormat fmt;
    FileMeta meta;
    meta.frameRate = 30;

    auto rejected = [&](const Endpoint &ep, const QString &name) {
        QScopedPointer<IFrameFileWriter> writer(fmt.createWriter());
        QList<Endpoint> eps;
        eps << ep;
        return writer && !writer->create(dir.filePath(name), meta, eps);
    };

    Endpoint invalid;
    invalid.protocol = FRAME_PROTO_DMX512;
    invalid.comPort = QStringLiteral("COM3");
    invalid.universe = 0;
    QVERIFY(rejected(invalid, QStringLiteral("invalid-universe.artdmx")));
    invalid.universe = 1;
    invalid.comPort.clear();
    QVERIFY(rejected(invalid, QStringLiteral("empty-com.artdmx")));
    invalid.comPort = QString(256, QLatin1Char('x'));
    QVERIFY(rejected(invalid, QStringLiteral("long-com.artdmx")));

    Endpoint first;
    first.protocol = FRAME_PROTO_DMX512;
    first.universe = 1;
    first.comPort = QStringLiteral("COM3");
    Endpoint duplicate = first;
    duplicate.comPort = QStringLiteral("COM4");
    Endpoint second = first;
    second.universe = 2;
    second.comPort = QStringLiteral("COM5");
    QList<Endpoint> eps;
    eps << first << duplicate << second;

    const QString path = dir.filePath("dedup-endpoints.artdmx");
    QScopedPointer<IFrameFileWriter> writer(fmt.createWriter());
    QVERIFY(writer->create(path, meta, eps));
    QVERIFY(writer->finalize());
    writer->close();

    QString error;
    QScopedPointer<IFrameFileReader> reader(
        FileFormatFactory::instance().openReader(path, &error));
    QVERIFY2(reader, qPrintable(error));
    QCOMPARE(reader->endpoints().size(), 2);
    QCOMPARE(reader->endpoints().at(0).comPort, QStringLiteral("COM3"));
    QCOMPARE(reader->endpoints().at(1).comPort, QStringLiteral("COM5"));
}

void TestFrameFile::mediaNameLengthBoundary() {
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    ArtNetFrameFormat fmt;
    FileMeta meta;
    meta.frameRate = 30;

    const QString validPath = dir.filePath("media-4096.artrec");
    meta.mediaFilePath = QString(4096, QLatin1Char('m'));
    QScopedPointer<IFrameFileWriter> writer(fmt.createWriter());
    QVERIFY(writer->create(validPath, meta, {}));
    QVERIFY(writer->finalize());
    writer->close();

    QString error;
    QScopedPointer<IFrameFileReader> reader(
        FileFormatFactory::instance().openReader(validPath, &error));
    QVERIFY2(reader, qPrintable(error));
    QCOMPARE(reader->meta().mediaFilePath, meta.mediaFilePath);

    meta.mediaFilePath = QString(4097, QLatin1Char('m'));
    QScopedPointer<IFrameFileWriter> rejected(fmt.createWriter());
    QVERIFY(!rejected->create(dir.filePath("media-4097.artrec"), meta, {}));
}

void TestFrameFile::emptyFileOmitsIndex() {
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString path = dir.filePath("empty.artrec");
    ArtNetFrameFormat fmt;
    QScopedPointer<IFrameFileWriter> writer(fmt.createWriter());
    FileMeta meta;
    meta.frameRate = 30;
    QVERIFY(writer->create(path, meta, {}));
    QVERIFY(writer->finalize());
    writer->close();

    const QByteArray raw = readBinary(path);
    QVERIFY(raw.size() >= 64);
    QCOMPARE(readLe32(raw, 20), quint32(0));
    QCOMPARE(readLe64(raw, 40), quint64(0));
    QCOMPARE(readLe64(raw, 48), quint64(0));
    const quint8 flags = quint8(raw.at(15));
    QVERIFY((flags & FrameFileFlags::kHasIndex) == 0);
    QVERIFY((flags & FrameFileFlags::kHasMedia) == 0);

    QString error;
    QScopedPointer<IFrameFileReader> reader(
        FileFormatFactory::instance().openReader(path, &error));
    QVERIFY2(reader, qPrintable(error));
    QCOMPARE(reader->frameCount(), qint64(0));
    QVector<RecordFrame> out;
    QCOMPARE(reader->readFrames(0, 1, out), qint64(0));
}

void TestFrameFile::oversizedIndexRejected() {
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString path = dir.filePath("oversized-index.artrec");
    ArtNetFrameFormat fmt;
    QScopedPointer<IFrameFileWriter> writer(fmt.createWriter());
    FileMeta meta;
    QVERIFY(writer->create(path, meta, {}));
    QVERIFY(writer->finalize());
    writer->close();

    QByteArray raw = readBinary(path);
    QVERIFY(raw.size() >= 64);
    writeLe32(raw, 20, 0x80000000u);
    raw[15] = char(quint8(raw.at(15)) | FrameFileFlags::kHasIndex);
    QVERIFY(writeBinary(path, raw));

    QString error;
    QScopedPointer<IFrameFileReader> reader(
        FileFormatFactory::instance().openReader(path, &error));
    QVERIFY(!reader);
    QVERIFY(!error.isEmpty());
}

void TestFrameFile::invalidMediaOffsetAndLengthRejected() {
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString path = dir.filePath("media.artrec");
    ArtNetFrameFormat fmt;
    QScopedPointer<IFrameFileWriter> writer(fmt.createWriter());
    FileMeta meta;
    meta.mediaFilePath = QStringLiteral("demo.mp4");
    QVERIFY(writer->create(path, meta, {}));
    QVERIFY(writer->finalize());
    writer->close();

    const QByteArray raw = readBinary(path);
    QVERIFY(raw.size() >= 72);
    const quint64 mediaOffset = readLe64(raw, 48);
    QVERIFY(mediaOffset > 0);

    QByteArray badOffset = raw;
    writeLe64(badOffset, 48, quint64(raw.size()));
    const QString badOffsetPath = dir.filePath("bad-media-offset.artrec");
    QVERIFY(writeBinary(badOffsetPath, badOffset));
    QString error;
    QScopedPointer<IFrameFileReader> reader(
        FileFormatFactory::instance().openReader(badOffsetPath, &error));
    QVERIFY(!reader);

    QByteArray badLength = raw;
    writeLe32(badLength, int(mediaOffset), 4097);
    const QString badLengthPath = dir.filePath("bad-media-length.artrec");
    QVERIFY(writeBinary(badLengthPath, badLength));
    reader.reset(FileFormatFactory::instance().openReader(badLengthPath, &error));
    QVERIFY(!reader);
}

void TestFrameFile::invalidSmpteRejected() {
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString path = dir.filePath("valid-timecode.artrec");
    ArtNetFrameFormat fmt;
    QScopedPointer<IFrameFileWriter> writer(fmt.createWriter());
    FileMeta meta;
    meta.frameRate = 30;
    meta.flags = FrameFileFlags::kTimecodeHasFrames;
    QVERIFY(writer->create(path, meta, {}));
    RecordFrame frame;
    frame.smpte.valid = true;
    frame.rawPackets.append(artDmx(1, 0, 0x11));
    QVERIFY(writer->writeFrame(frame));
    QVERIFY(writer->finalize());
    writer->close();

    const QByteArray raw = readBinary(path);
    const qint64 frameOffset = firstFrameOffset(raw);
    QVERIFY(frameOffset >= 0);

    QByteArray badHeader = raw;
    badHeader[27] = char(30);   // 30fps 的 ff 合法范围为 0..29
    const QString badHeaderPath = dir.filePath("bad-header-timecode.artrec");
    QVERIFY(writeBinary(badHeaderPath, badHeader));
    QString error;
    QScopedPointer<IFrameFileReader> reader(
        FileFormatFactory::instance().openReader(badHeaderPath, &error));
    QVERIFY(!reader);

    QByteArray badFrame = raw;
    badFrame[int(frameOffset) + 15] = char(30);
    const QString badFramePath = dir.filePath("bad-frame-timecode.artrec");
    QVERIFY(writeBinary(badFramePath, badFrame));
    reader.reset(FileFormatFactory::instance().openReader(badFramePath, &error));
    QVERIFY2(reader, qPrintable(error));
    QVector<RecordFrame> out;
    QCOMPARE(reader->readFrames(0, 1, out), qint64(0));
}

void TestFrameFile::blockPayloadLengthMismatchSkipped() {
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString path = dir.filePath("bad-block-length.artrec");
    ArtNetFrameFormat fmt;
    QScopedPointer<IFrameFileWriter> writer(fmt.createWriter());
    FileMeta meta;
    meta.frameRate = 30;
    meta.flags = FrameFileFlags::kTimecodeHasFrames;
    QVERIFY(writer->create(path, meta, {}));
    RecordFrame frame;
    frame.smpte.valid = true;
    frame.rawPackets.append(artDmx(1, 0, 0x22));
    QVERIFY(writer->writeFrame(frame));
    QVERIFY(writer->finalize());
    writer->close();

    QByteArray raw = readBinary(path);
    const qint64 frameOffset = firstFrameOffset(raw);
    QVERIFY(frameOffset >= 0);
    QCOMPARE(readLe16(raw, int(frameOffset) + 22), quint16(531));
    writeLe16(raw, int(frameOffset) + 22, 530);   // AEND 不动, 只让块总长少 1B
    QVERIFY(writeBinary(path, raw));

    QString error;
    QScopedPointer<IFrameFileReader> reader(
        FileFormatFactory::instance().openReader(path, &error));
    QVERIFY2(reader, qPrintable(error));
    QVector<RecordFrame> out;
    QCOMPARE(reader->readFrames(0, 1, out), qint64(0));
}

void TestFrameFile::invalidDmxBlocksHandled() {
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString path = dir.filePath("invalid-dmx-blocks.artdmx");
    Dmx512FrameFormat fmt;
    QScopedPointer<IFrameFileWriter> writer(fmt.createWriter());
    FileMeta meta;
    meta.frameRate = 25;
    QList<Endpoint> eps;
    for (int i = 0; i < 2; ++i) {
        Endpoint ep;
        ep.protocol = FRAME_PROTO_DMX512;
        ep.universe = quint16(i + 1);
        ep.comPort = QStringLiteral("COM%1").arg(i + 3);
        eps << ep;
    }
    QVERIFY(writer->create(path, meta, eps));

    RecordFrame frame;
    frame.endpointData.insert(0, dmx(7));
    frame.endpointData.insert(1, QByteArray(513, char(0xFF))); // 长度非法, 丢弃该块
    frame.endpointData.insert(2, dmx(9));                      // 下标非法, 丢弃该块
    QVERIFY(writer->writeFrame(frame));
    QVERIFY(writer->finalize());
    writer->close();

    QString error;
    QScopedPointer<IFrameFileReader> reader(
        FileFormatFactory::instance().openReader(path, &error));
    QVERIFY2(reader, qPrintable(error));
    QVector<RecordFrame> out;
    QCOMPARE(reader->readFrames(0, 1, out), qint64(1));
    QCOMPARE(out.at(0).endpointData.size(), 1);
    QCOMPARE(out.at(0).endpointData.value(0).at(0), char(7));

    QByteArray raw = readBinary(path);
    const qint64 frameOffset = firstFrameOffset(raw);
    QVERIFY(frameOffset >= 0);
    writeLe16(raw, int(frameOffset) + 19, quint16(eps.size()));
    const QString badReadPath = dir.filePath("invalid-read-endpoint.artdmx");
    QVERIFY(writeBinary(badReadPath, raw));
    reader.reset(FileFormatFactory::instance().openReader(badReadPath, &error));
    QVERIFY2(reader, qPrintable(error));
    QCOMPARE(reader->readFrames(0, 1, out), qint64(0));
}

void TestFrameFile::v1ReadOnly() {
    QTemporaryDir dir;
    const QString path = dir.filePath("legacy.artrec");

    ArtRecWriter writer;
    ArtRecHeader header;
    header.frameRate = 30;
    QList<UniverseEntry> unis;
    unis.append(UniverseEntry(0, 512));
    QVERIFY(writer.create(path, header, unis));
    for (int i = 0; i < 3; ++i) {
        QMap<quint16, QByteArray> data;
        data.insert(0, dmx(i));
        QVERIFY(writer.writeFrame(i, qint64(i) * 33333, data, true));
    }
    QVERIFY(writer.finalize(3, 2 * 33333, QString()));
    writer.close();

    QString error;
    QScopedPointer<IFrameFileReader> reader(
        FileFormatFactory::instance().openReader(path, &error));
    QVERIFY2(reader, qPrintable(error));
    QCOMPARE(reader->meta().version, quint16(0x0100));
    QCOMPARE(reader->frameCount(), qint64(3));
    QCOMPARE(reader->endpoints().size(), 1);

    QVector<RecordFrame> out;
    QCOMPARE(reader->readFrames(1, 1, out), qint64(1));
    QCOMPARE(out.at(0).timestampUs, qint64(33333));   // v1 保留原始微秒
    QCOMPARE(out.at(0).endpointData.value(0).at(0), char(1));

    QCOMPARE(reader->readFrames(2, 5, out), qint64(1));
    QCOMPARE(out.at(0).endpointData.value(0).at(0), char(2));
}

void TestFrameFile::unknownFormatRejected() {
    QTemporaryDir dir;
    const QString path = dir.filePath("garbage.artrec");
    QFile f(path);
    QVERIFY(f.open(QIODevice::WriteOnly));
    f.write("not a lighting recording file");
    f.close();

    QString error;
    QScopedPointer<IFrameFileReader> reader(
        FileFormatFactory::instance().openReader(path, &error));
    QVERIFY(!reader);
    QVERIFY(!error.isEmpty());
}

QTEST_GUILESS_MAIN(TestFrameFile)
#include "TestFrameFile.moc"

// ArtRecPacketRecorder.cpp - 把原始 ArtDmx 包逐包写入 ArtRec (v2) 文件
#include "ArtRecPacketRecorder.h"

#include "../fileformat/ArtNetFrameFormat.h"
#include <QDateTime>
#include <QScopedPointer>

ArtRecPacketRecorder::ArtRecPacketRecorder(QObject *parent) : QObject(parent) {}

ArtRecPacketRecorder::~ArtRecPacketRecorder() {
    stop();
}

bool ArtRecPacketRecorder::start(const QString &filePath, int frameRate) {
    stop();

    if (filePath.trimmed().isEmpty()) {
        emit errorOccurred(tr("未指定 ArtRec 保存路径"));
        return false;
    }

    ArtNetFrameFormat format;
    QScopedPointer<IFrameFileWriter> writer(format.createWriter());
    if (!writer) {
        emit errorOccurred(tr("当前构建不支持 ArtRec 写入"));
        return false;
    }

    FileMeta meta;
    meta.protocol = FRAME_PROTO_ARTNET;
    meta.frameRate = quint16(frameRate > 0 ? frameRate : 30);
    meta.flags = FrameFileFlags::kTimecodeHasFrames;   // 帧级时码
    meta.createTimestampMs = quint64(QDateTime::currentMSecsSinceEpoch());

    if (!writer->create(filePath, meta, QList<Endpoint>())) {
        emit errorOccurred(tr("创建 ArtRec 文件失败: %1").arg(filePath));
        return false;
    }

    m_writer = writer.take();
    m_path = filePath;
    m_frameRate = meta.frameRate;
    m_startUs = -1;
    m_packets = 0;
    m_bytes = 0;
    m_skipped = 0;
    return true;
}

void ArtRecPacketRecorder::stop() {
    if (!m_writer) return;
    m_writer->finalize();
    m_writer->close();
    delete m_writer;
    m_writer = nullptr;
}

bool ArtRecPacketRecorder::isRecording() const {
    return m_writer && m_writer->isOpen();
}

bool ArtRecPacketRecorder::recordPacket(const QByteArray &rawPacket, qint64 timestampUs) {
    if (!isRecording()) return false;

    // 与 ArtNetCdcBridge 一致的 ArtDmx 口径: 18 字节固定头 + Length 字节数据,
    // Length 偶数 2..512, 整包 = 18 + Length (20..530), 无起始码
    if (rawPacket.size() < 18) {
        ++m_skipped;
        return false;
    }
    const auto *d = reinterpret_cast<const quint8 *>(rawPacket.constData());
    const int len = int((d[16] << 8) | d[17]);
    if (len < 2 || len > 512 || (len & 1) != 0 || rawPacket.size() != 18 + len) {
        ++m_skipped;
        return false;
    }

    if (m_startUs < 0) m_startUs = timestampUs;

    RecordFrame frame;
    frame.timestampUs = timestampUs;
    frame.smpte = smpteFromTimestampUs(qMax<qint64>(0, timestampUs - m_startUs), m_frameRate);
    frame.smpte.valid = true;
    frame.rawPackets.append(rawPacket);

    if (!m_writer->writeFrame(frame)) {
        emit errorOccurred(tr("写入 ArtRec 帧失败: %1").arg(m_path));
        return false;
    }

    ++m_packets;
    m_bytes += rawPacket.size();
    return true;
}

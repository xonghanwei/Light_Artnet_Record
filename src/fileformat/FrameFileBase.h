// FrameFileBase.h — v2 容器通用读写基类 (规范 2.2, 文件头 0x0201)
//
// 负责与协议无关的部分: 64 字节文件头 / 协议扩展头 / 端点表 / 帧记录 /
// 尾部索引 / 批量读 / 随机定位. 子类只实现协议差异:
//   * 协议扩展头 (Art-Net 无; DMX512 设备名; sACN 源名 + CID)
//   * 端点表记录编码与解码 (仅 DMX512 有)
//
// 帧记录结构:
//   AFRM(4) + frameLength(u32) + [11B 帧头 + 数据块] + AEND(4)
//   11B 帧头 = frameIndex(u32) + hh/mm/ss/ff(各1) + flags(u8) + blockCount(u16)
//   数据块   = endpointIndex(u16) + dataType(u8) + dataLength(u16) + data
//
// v1 (.artrec < 0x0200) 不使用本基类, 由 ArtNetFrameFormat 委托 ArtRecReader 读取.
#ifndef FRAME_FILE_BASE_H
#define FRAME_FILE_BASE_H

#include "IFrameFile.h"
#include <QFile>
#include <QVector>

namespace FrameFileV2 {
constexpr int      kHeaderSize          = 64;
constexpr quint16  kVersion             = 0x0201;      // 当前写版本
constexpr quint16  kVersionV1Threshold  = 0x0200;      // < 本值走 v1 只读
constexpr int      kFrameHeaderSize     = 11;          // frameIndex/时码/flags/blockCount
constexpr int      kBlockHeaderSize     = 5;           // endpointIndex/dataType/dataLength
constexpr quint32  kMaxFrameLength      = 16u * 1024u * 1024u;
constexpr quint32  kMaxEndpointTable    = 1024u * 1024u;
constexpr quint32  kMaxMediaNameLen     = 4096;

const char kFrameMagic[4] = {'A', 'F', 'R', 'M'};
const char kFrameEnd[4]   = {'A', 'E', 'N', 'D'};
} // namespace FrameFileV2

// 通用 v2 读取器
class FrameFileReaderBase : public IFrameFileReader {
public:
    ~FrameFileReaderBase() override = default;

    bool open(const QString &path) override;
    void close() override;
    bool isOpen() const override { return m_file.isOpen(); }

    const FileMeta        &meta() const override { return m_meta; }
    const QList<Endpoint> &endpoints() const override { return m_endpoints; }
    qint64                 frameCount() const override;

    qint64 readFrames(qint64 index, qint64 count, QVector<RecordFrame> &out) override;
    bool   readNextFrame(RecordFrame &out) override;
    bool   seek(qint64 index) override;
    qint64 findFrameBySmpte(const SmpteTimecode &tc) override;
    qint64 findFrameByTimecode(qint64 timestampUs) override;

    // 预留读取接口的索引加速实现 (O(log n) / O(1))
    qint64 readFrame(qint64 index, RecordFrame &out) override;
    bool   timecodeAt(qint64 index, SmpteTimecode &out) override;
    qint64 findFirstFrameAtOrAfter(const SmpteTimecode &tc) override;
    qint64 firstFrameWithTimecode(const SmpteTimecode &tc) override;
    qint64 readFramesAtTimecode(const SmpteTimecode &tc, qint64 count,
                                QVector<RecordFrame> &out) override;

protected:
    virtual quint8 protocolId() const = 0;
    // 读取协议扩展头; 当前文件游标已位于扩展头起点. 无扩展头返回 true.
    virtual bool decodeExtHeader(quint16 version) { Q_UNUSED(version); return true; }
    // 读取端点表; tableBytes 为容器头 endpointTableBytes, count 为 endpointCount.
    // 无端点表协议应确认 tableBytes==0.
    virtual bool decodeEndpointTable(quint32 tableBytes, quint16 count) {
        Q_UNUSED(count);
        return tableBytes == 0;
    }

    mutable QFile m_file;

private:
    bool buildIndex() const;
    bool readFrameAt(qint64 offset, RecordFrame &out) const;
    bool smpteAt(qint64 index, SmpteTimecode &tc) const;

protected:
    FileMeta &metaRef() { return m_meta; }
    QList<Endpoint> &endpointsRef() { return m_endpoints; }

private:
    FileMeta m_meta;
    QList<Endpoint> m_endpoints;
    qint64 m_dataStart = 0;
    qint64 m_fileSize = 0;
    quint64 m_indexOffset = 0;
    mutable qint64 m_frameCount = 0;
    qint64 m_cursor = 0;
    mutable QVector<qint64> m_offsets;
    mutable bool m_indexBuilt = false;
    mutable bool m_indexReady = false;
};

// 通用 v2 写入器
class FrameFileWriterBase : public IFrameFileWriter {
public:
    ~FrameFileWriterBase() override = default;

    bool create(const QString &path, const FileMeta &meta,
                const QList<Endpoint> &endpoints) override;
    bool writeFrame(const RecordFrame &frame) override;
    bool finalize() override;
    void close() override;
    bool isOpen() const override { return m_file.isOpen(); }

protected:
    virtual quint8 protocolId() const = 0;
    // 编码协议扩展头 (追加到 out); 无扩展头留空.
    virtual void encodeExtHeader(QByteArray &out) { Q_UNUSED(out); }
    // 编码端点表 (追加到 out); 无端点表留空.
    virtual void encodeEndpointTable(const QList<Endpoint> &eps, QByteArray &out) {
        Q_UNUSED(eps); Q_UNUSED(out);
    }
    // 原始协议包落盘前处理 (如替换 Sequence); 返回 false 表示丢弃该包.
    virtual bool prepareRawPacket(QByteArray &packet, quint32 frameIndex) {
        Q_UNUSED(packet); Q_UNUSED(frameIndex);
        return true;
    }

    FileMeta &metaMutable() { return m_meta; }
    const FileMeta &metaRef() const { return m_meta; }

private:
    bool commitFrame(const RecordFrame &frame);
    QByteArray buildHeader(quint8 flags, quint32 totalFrames,
                           quint64 indexOffset, quint64 mediaNameOffset) const;

    QFile m_file;
    FileMeta m_meta;
    QList<Endpoint> m_endpoints;
    QVector<quint64> m_offsets;
    qint64 m_dataStart = 0;
    quint32 m_nextIndex = 0;

    // 帧级时间码单帧滞后: 相邻同码时保留最后一帧, 前帧丢弃
    bool m_pendingValid = false;
    RecordFrame m_pending;
    qint64 m_pendingTotal = 0;
    qint64 m_lastCommittedTotal = -1;
    bool m_firstTimestampSet = false;
    qint64 m_firstTimestampUs = 0;
};

#endif // FRAME_FILE_BASE_H

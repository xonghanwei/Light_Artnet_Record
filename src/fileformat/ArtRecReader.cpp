// ArtRecReader.cpp
#include "ArtRecReader.h"
#include "FileFormatFactory.h"
#include "../core/Logger.h"
#include <cstring>

namespace {
inline quint16 getU16le(const char *p) {
    return quint16(quint8(p[0]) | (quint16(quint8(p[1])) << 8));
}
} // namespace

ArtRecReader::ArtRecReader() {
}

ArtRecReader::~ArtRecReader() {
    close();
}

bool ArtRecReader::open(const QString &filePath) {
    close();

    // 先按魔数 + 版本判定是否走 v2 (冻结版) 容器
    {
        QFile probe(filePath);
        if (!probe.open(QIODevice::ReadOnly)) {
            LOG_ERROR(QString("无法打开录制文件: %1 - %2")
                          .arg(filePath, probe.errorString()));
            return false;
        }
        const QByteArray head = probe.read(16);
        probe.close();
        if (head.size() >= 10
            && std::memcmp(head.constData(), ARTREC_MAGIC, 8) == 0
            && getU16le(head.constData() + 8) >= 0x0200) {
            return openV2(filePath);
        }
    }

    m_file.setFileName(filePath);
    if (!m_file.open(QIODevice::ReadOnly)) {
        LOG_ERROR(QString("无法打开录制文件: %1 - %2")
            .arg(filePath, m_file.errorString()));
        return false;
    }
    
    // 读取文件头
    if (m_file.read(reinterpret_cast<char*>(&m_header), ArtRecHeader::size()) != ArtRecHeader::size()) {
        LOG_ERROR("读取文件头失败");
        return false;
    }
    
    if (!m_header.isValid()) {
        LOG_ERROR("文件魔数无效");
        return false;
    }
    
    // 读取 Universe 映射表
    m_universes.clear();
    for (quint16 i = 0; i < m_header.universeCount; ++i) {
        UniverseEntry entry;
        if (m_file.read(reinterpret_cast<char*>(&entry), UniverseEntry::size()) != UniverseEntry::size()) {
            LOG_ERROR("读取 Universe 映射失败");
            return false;
        }
        m_universes.append(entry);
    }
    
    m_initialized = true;
    m_currentFrame = -1;

    m_dataStart = ArtRecHeader::size() + qint64(m_header.universeCount) * UniverseEntry::size();
    m_fileSize = m_file.size();
    m_fixedFrameSize = 0;
    m_frameOffsets.clear();
    m_indexBuilt = false;
    detectFixedFrameSize();
    m_file.seek(m_dataStart);   // 探测帧长后复位读指针, 否则首帧会被跳过

    LOG_INFO(QString("已打开录制文件: %1 (Universe: %2, 帧率: %3, 总帧: %4)")
        .arg(filePath)
        .arg(m_header.universeCount)
        .arg(m_header.frameRate)
        .arg(m_header.totalFrames));
    
    return true;
}

void ArtRecReader::close() {
    if (m_file.isOpen()) {
        m_file.close();
    }
    if (m_v2) {
        m_v2->close();
        delete m_v2;
        m_v2 = nullptr;
    }
    m_universeIndex.clear();
    m_initialized = false;
    m_currentFrame = -1;
    m_dataStart = 0;
    m_fileSize = 0;
    m_fixedFrameSize = 0;
    m_frameOffsets.clear();
    m_indexBuilt = false;
}

bool ArtRecReader::readNextFrame(qint64 &frameIndex, qint64 &timestampUs,
                                 QMap<int, QByteArray> &universeData) {
    if (!m_initialized) return false;
    if (m_v2) return readNextFrameV2(frameIndex, timestampUs, universeData);
    if (!m_file.isOpen()) {
        return false;
    }
    
    FrameRecordHeader frameHeader;
    if (!readFrameRecord(frameHeader, universeData)) {
        return false;
    }
    
    frameIndex = frameHeader.frameIndex;
    timestampUs = frameHeader.timestampUs;
    m_currentFrame = frameIndex;
    
    return true;
}

bool ArtRecReader::readFrameRecord(FrameRecordHeader &frameHeader,
                                   QMap<int, QByteArray> &universeData) {
    // 读取帧头
    if (m_file.read(reinterpret_cast<char*>(&frameHeader), 
                    FrameRecordHeader::size()) != FrameRecordHeader::size()) {
        return false; // EOF
    }
    
    // 读取每个数据块
    universeData.clear();
    for (quint16 i = 0; i < frameHeader.blockCount; ++i) {
        UniverseDataBlockHeader blockHeader;
        if (m_file.read(reinterpret_cast<char*>(&blockHeader), 
                        UniverseDataBlockHeader::size()) != UniverseDataBlockHeader::size()) {
            return false;
        }
        
        QByteArray data = m_file.read(blockHeader.dataLength);
        if (data.size() != blockHeader.dataLength) {
            return false;
        }
        
        // 只保存 DMX 类型的数据块
        if (blockHeader.dataType == UniverseDataBlockHeader::DATA_DMX) {
            universeData[blockHeader.universeIndex] = data;
        }
    }
    
    return true;
}

bool ArtRecReader::detectFixedFrameSize() {
    m_fixedFrameSize = 0;
    if (m_dataStart <= 0 || m_fileSize <= m_dataStart) return false;

    if (!m_file.seek(m_dataStart)) return false;

    FrameRecordHeader frameHeader;
    if (m_file.read(reinterpret_cast<char*>(&frameHeader), FrameRecordHeader::size())
        != FrameRecordHeader::size()) {
        return false;
    }

    qint64 recordSize = FrameRecordHeader::size();
    for (quint16 i = 0; i < frameHeader.blockCount; ++i) {
        UniverseDataBlockHeader block;
        if (m_file.read(reinterpret_cast<char*>(&block), UniverseDataBlockHeader::size())
            != UniverseDataBlockHeader::size()) {
            return false;
        }
        recordSize += UniverseDataBlockHeader::size() + qint64(block.dataLength);
        if (!m_file.seek(m_file.pos() + block.dataLength)) return false;
    }

    const qint64 totalFrames = qint64(m_header.totalFrames);
    if (totalFrames <= 0 || recordSize <= FrameRecordHeader::size()) return false;
    // 定长判定: 帧区总长 + 尾部媒体文件名正好覆盖整个文件
    if (m_dataStart + recordSize * totalFrames + qint64(m_header.mediaFileLen) != m_fileSize) {
        return false;
    }

    m_fixedFrameSize = recordSize;
    return true;
}

bool ArtRecReader::buildFrameIndex() {
    if (m_indexBuilt) return !m_frameOffsets.isEmpty();
    m_indexBuilt = true;
    m_frameOffsets.clear();
    if (m_fileSize <= m_dataStart) return false;

    const qint64 totalFrames = qint64(m_header.totalFrames);
    qint64 offset = m_dataStart;
    while (offset < m_fileSize && (totalFrames <= 0 || m_frameOffsets.size() < totalFrames)) {
        if (!m_file.seek(offset)) break;
        FrameRecordHeader frameHeader;
        if (m_file.read(reinterpret_cast<char*>(&frameHeader), FrameRecordHeader::size())
            != FrameRecordHeader::size()) {
            break;
        }
        qint64 next = offset + FrameRecordHeader::size();
        bool ok = true;
        for (quint16 i = 0; i < frameHeader.blockCount; ++i) {
            UniverseDataBlockHeader block;
            if (m_file.read(reinterpret_cast<char*>(&block), UniverseDataBlockHeader::size())
                != UniverseDataBlockHeader::size()) {
                ok = false;
                break;
            }
            next += UniverseDataBlockHeader::size() + qint64(block.dataLength);
            // 跳过块数据, 让下一次读取落在下一个块头 (next 为绝对文件偏移)
            if (!m_file.seek(next)) {
                ok = false;
                break;
            }
        }
        if (!ok || next > m_fileSize) break;
        m_frameOffsets.append(offset);
        offset = next;
    }
    return !m_frameOffsets.isEmpty();
}

bool ArtRecReader::seekToFrame(qint64 frameIndex) {
    if (!m_initialized || frameIndex < 0) return false;
    if (m_v2) {
        if (frameIndex >= m_v2->frameCount()) return false;
        if (!m_v2->seek(frameIndex)) return false;
        m_currentFrame = frameIndex - 1;
        return true;
    }
    if (frameIndex >= qint64(m_header.totalFrames)) return false;

    // 定长帧: 直接按帧长算偏移, 代价与目标帧号无关
    if (m_fixedFrameSize > 0) {
        if (!m_file.seek(m_dataStart + frameIndex * m_fixedFrameSize)) return false;
        m_currentFrame = frameIndex - 1;
        return true;
    }

    // 变长帧: 首次构建偏移索引 (只扫块头, 跳过块数据), 之后按索引 O(1) 定位
    if (!buildFrameIndex()) {
        // 索引不可用 (文件损坏): 退回逐帧跳过, 至少保持语义正确
        m_file.seek(m_dataStart);
        FrameRecordHeader frameHeader;
        QMap<int, QByteArray> universeData;
        qint64 current = -1;
        while (current + 1 < frameIndex) {
            if (!readFrameRecord(frameHeader, universeData)) return false;
            current = frameHeader.frameIndex;
        }
        m_currentFrame = frameIndex - 1;
        return true;
    }
    if (frameIndex >= m_frameOffsets.size()) return false;
    if (!m_file.seek(m_frameOffsets.at(int(frameIndex)))) return false;
    m_currentFrame = frameIndex - 1;
    return true;
}

QString ArtRecReader::mediaFilePath() const {
    if (m_v2) return m_v2->meta().mediaFilePath;
    if (!m_initialized || m_header.mediaFileLen == 0) {
        return QString();
    }
    
    // 临时保存当前位置
    qint64 savedPos = m_file.pos();
    
    // 定位到媒体文件名位置
    if (m_file.seek(m_header.mediaFileOffset)) {
        QByteArray data = m_file.read(m_header.mediaFileLen);
        m_file.seek(savedPos);
        return QString::fromUtf8(data);
    }
    
    m_file.seek(savedPos);
    return QString();
}

// ---- v2 (冻结版) 读取 ----

bool ArtRecReader::openV2(const QString &filePath) {
    QString error;
    IFrameFileReader *r = FileFormatFactory::instance().openReader(filePath, &error);
    if (!r) {
        LOG_ERROR(QString("打开 v2 录制文件失败: %1 (%2)").arg(filePath, error));
        return false;
    }
    if (r->meta().protocol != FRAME_PROTO_ARTNET) {
        LOG_ERROR(QString("ArtRecReader 仅支持 Art-Net 容器, 实际协议 %1")
                      .arg(int(r->meta().protocol)));
        delete r;
        return false;
    }
    m_v2 = r;

    const FileMeta &m = r->meta();
    m_header.reset();
    m_header.version         = m.version;
    m_header.frameRate       = m.frameRate;
    m_header.timeCodeType    = m.timeCodeType;
    m_header.timeCodeFormat  = m.timeCodeFormat;
    m_header.totalFrames     = m.totalFrames;
    m_header.totalDurationUs = m.totalDurationUs;
    m_header.createTimestamp = m.createTimestampMs;
    m_header.mediaFileOffset = 0;
    m_header.mediaFileLen    = 0;

    // 扫描全部帧, 按首次出现顺序收集 ArtDmx 的 Port-Address
    m_universes.clear();
    m_universeIndex.clear();
    const qint64 total = r->frameCount();
    QVector<RecordFrame> frames;
    for (qint64 i = 0; i < total; ) {
        const qint64 n = r->readFrames(i, qMin<qint64>(512, total - i), frames);
        if (n <= 0) break;
        for (const RecordFrame &f : frames) {
            for (const QByteArray &p : f.rawPackets) {
                if (p.size() < 18) continue;
                if (std::memcmp(p.constData(), "Art-Net\0", 8) != 0) continue;
                const quint16 port = quint16((quint16(quint8(p.at(15))) & 0x7F) << 8)
                                     | quint8(p.at(14));
                if (!m_universeIndex.contains(port)) {
                    m_universeIndex.insert(port, m_universes.size());
                    m_universes.append(UniverseEntry(port, 512));
                }
            }
        }
        i += n;
    }
    m_header.universeCount = quint16(m_universes.size());

    m_initialized = true;
    m_currentFrame = -1;
    m_fileSize = 0;
    m_fixedFrameSize = 0;
    m_frameOffsets.clear();
    m_indexBuilt = false;

    LOG_INFO(QString("已打开 v2 录制文件: %1 (Universe: %2, 帧率: %3, 总帧: %4)")
                 .arg(filePath).arg(m_universes.size())
                 .arg(m_header.frameRate).arg(m_header.totalFrames));
    return true;
}

bool ArtRecReader::readNextFrameV2(qint64 &frameIndex, qint64 &timestampUs,
                                   QMap<int, QByteArray> &universeData) {
    if (!m_v2) return false;
    const qint64 next = (m_currentFrame < 0) ? 0 : m_currentFrame + 1;
    QVector<RecordFrame> one;
    if (m_v2->readFrames(next, 1, one) != 1) return false;

    const RecordFrame &f = one.at(0);
    frameIndex = qint64(f.frameIndex);
    timestampUs = f.timestampUs;
    universeData.clear();

    for (const QByteArray &p : f.rawPackets) {
        if (p.size() < 18) continue;
        if (std::memcmp(p.constData(), "Art-Net\0", 8) != 0) continue;
        const quint16 port = quint16((quint16(quint8(p.at(15))) & 0x7F) << 8)
                             | quint8(p.at(14));
        int idx = m_universeIndex.value(port, -1);
        if (idx < 0) {
            idx = m_universes.size();
            m_universeIndex.insert(port, idx);
            m_universes.append(UniverseEntry(port, 512));
            m_header.universeCount = quint16(m_universes.size());
        }
        const quint16 protVer = quint16((quint16(quint8(p.at(10))) << 8) | quint8(p.at(11)));
        const int dataOff = (protVer >= 14) ? 19 : 18;
        const int dataLen = qBound(0, p.size() - dataOff, 512);
        universeData.insert(idx, p.mid(dataOff, dataLen));
    }

    m_currentFrame = qint64(f.frameIndex);
    return true;
}

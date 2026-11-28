// FrameFileBase.cpp — v2 容器通用读写实现 (冻结版 2.0)
#include "FrameFileBase.h"
#include "core/Logger.h"

#include <QDateTime>
#include <QSet>
#include <cstring>
#include <limits>

#ifdef Q_OS_WIN
#  include <io.h>
#else
#  include <unistd.h>
#endif

namespace {

const char kMagic[8] = {'A', 'R', 'T', 'R', 'E', 'C', '\0', '\0'};

inline void putU8(QByteArray &b, quint8 v) { b.append(char(v)); }
inline void putU16(QByteArray &b, quint16 v) {
    b.append(char(v & 0xFF));
    b.append(char((v >> 8) & 0xFF));
}
inline void putU32(QByteArray &b, quint32 v) {
    for (int i = 0; i < 4; ++i) b.append(char((v >> (8 * i)) & 0xFF));
}
inline void putU64(QByteArray &b, quint64 v) {
    for (int i = 0; i < 8; ++i) b.append(char((v >> (8 * i)) & 0xFF));
}
inline quint16 getU16(const char *p) {
    return quint16(quint8(p[0]) | (quint16(quint8(p[1])) << 8));
}
inline quint32 getU32(const char *p) {
    return quint32(quint8(p[0])) | (quint32(quint8(p[1])) << 8)
         | (quint32(quint8(p[2])) << 16) | (quint32(quint8(p[3])) << 24);
}
inline quint64 getU64(const char *p) {
    quint64 v = 0;
    for (int i = 0; i < 8; ++i) v |= (quint64(quint8(p[i])) << (8 * i));
    return v;
}
inline bool isFrameMagic(const char *p) {
    return std::memcmp(p, FrameFileV2::kFrameMagic, 4) == 0;
}
inline bool isFrameEnd(const char *p) {
    return std::memcmp(p, FrameFileV2::kFrameEnd, 4) == 0;
}
inline bool validSmpte(const SmpteTimecode &tc, quint16 frameRate) {
    return tc.hours <= 23 && tc.minutes <= 59 && tc.seconds <= 59
           && int(tc.frames) < nominalFpsOf(frameRate);
}

bool syncFileToDisk(QFile &file) {
    if (!file.flush()) return false;
#ifdef Q_OS_WIN
    return file.handle() >= 0 && _commit(file.handle()) == 0;
#else
    return file.handle() >= 0 && fsync(file.handle()) == 0;
#endif
}

} // namespace

/* ================= FrameFileReaderBase ================= */

bool FrameFileReaderBase::open(const QString &path) {
    close();

    m_file.setFileName(path);
    if (!m_file.open(QIODevice::ReadOnly)) {
        LOG_ERROR(QString("无法打开文件: %1 - %2").arg(path, m_file.errorString()));
        return false;
    }
    m_fileSize = m_file.size();
    if (m_fileSize < FrameFileV2::kHeaderSize) {
        LOG_ERROR(QString("文件过短: %1").arg(path));
        close();
        return false;
    }

    const QByteArray head = m_file.read(FrameFileV2::kHeaderSize);
    if (head.size() != FrameFileV2::kHeaderSize
        || std::memcmp(head.constData(), kMagic, 8) != 0) {
        LOG_ERROR(QString("文件魔数无效: %1").arg(path));
        close();
        return false;
    }

    const quint16 version = getU16(head.constData() + 8);
    if (version < FrameFileV2::kVersionV1Threshold || version > FrameFileV2::kVersion) {
        // v1 由 ArtNetFrameFormat 的 v1 读取器负责; 更高版本暂不支持
        close();
        return false;
    }

    m_meta.version            = version;
    const quint16 storedRate = getU16(head.constData() + 10);
    m_meta.frameRate          = normalizeFrameRate(storedRate);   // 29.97→30, 不留小数
    m_meta.timeCodeType       = quint8(head.at(12));
    m_meta.timeCodeFormat     = quint8(head.at(13));
    m_meta.protocol           = quint8(head.at(14));
    m_meta.flags              = quint8(head.at(15));
    if (m_meta.frameRate != storedRate)
        m_meta.flags &= quint8(~FrameFileFlags::kDropFrame);      // 归一化后不再丢帧
    m_meta.endpointCount      = getU16(head.constData() + 16);
    m_meta.totalFrames        = getU32(head.constData() + 20);
    m_meta.startTimecode.hours   = quint8(head.at(24));
    m_meta.startTimecode.minutes = quint8(head.at(25));
    m_meta.startTimecode.seconds = quint8(head.at(26));
    m_meta.startTimecode.frames  = quint8(head.at(27));
    m_meta.startTimecode.dropFrame = (m_meta.flags & FrameFileFlags::kDropFrame) != 0;
    m_meta.startTimecode.valid = true;
    m_meta.endpointTableBytes = getU32(head.constData() + 28);
    m_meta.createTimestampMs  = getU64(head.constData() + 32);
    m_indexOffset             = getU64(head.constData() + 40);
    const quint64 mediaOffset = getU64(head.constData() + 48);

    if (!validSmpte(m_meta.startTimecode, m_meta.frameRate)) {
        LOG_ERROR("文件头 startTimecode 越界");
        close();
        return false;
    }
    if (m_meta.protocol != protocolId()) {
        LOG_ERROR(QString("协议不匹配: 文件 %1, 期望 %2")
                      .arg(int(m_meta.protocol)).arg(int(protocolId())));
        close();
        return false;
    }
    if (m_meta.endpointTableBytes > FrameFileV2::kMaxEndpointTable) {
        LOG_ERROR("端点表长度越界");
        close();
        return false;
    }

    if ((m_meta.flags & FrameFileFlags::kHasExtHeader)
        && !decodeExtHeader(version)) {
        LOG_ERROR("协议扩展头解析失败");
        close();
        return false;
    }
    if (!decodeEndpointTable(m_meta.endpointTableBytes, m_meta.endpointCount)) {
        LOG_ERROR("端点表解析失败");
        close();
        return false;
    }

    m_dataStart = m_file.pos();
    m_cursor = 0;
    m_frameCount = qint64(m_meta.totalFrames);

    // 尾部帧偏移索引: QVector/QByteArray 均为 int 容量, 超限必须明确拒绝
    const qint64 indexBytes = qint64(m_meta.totalFrames) * 8;
    if ((m_meta.flags & FrameFileFlags::kHasIndex)
        && (m_meta.totalFrames > quint32(std::numeric_limits<int>::max())
            || indexBytes > qint64(std::numeric_limits<int>::max()))) {
        LOG_ERROR("帧索引超过当前平台可寻址上限");
        close();
        return false;
    }
    if ((m_meta.flags & FrameFileFlags::kHasIndex) && m_indexOffset > 0 && indexBytes > 0
        && qint64(m_indexOffset) + indexBytes <= m_fileSize) {
        if (m_file.seek(qint64(m_indexOffset))) {
            const QByteArray raw = m_file.read(indexBytes);
            if (raw.size() == indexBytes) {
                QVector<qint64> offsets;
                offsets.reserve(int(m_meta.totalFrames));
                bool ok = true;
                qint64 prev = -1;
                for (quint32 i = 0; i < m_meta.totalFrames; ++i) {
                    const qint64 off = qint64(getU64(raw.constData() + i * 8));
                    if (off < m_dataStart || off >= qint64(m_indexOffset) || off <= prev) {
                        ok = false;
                        break;
                    }
                    offsets.append(off);
                    prev = off;
                }
                // 等距抽样最多 16 项 (含首尾), 避免打开长文件时逐帧随机 I/O
                if (ok && !offsets.isEmpty()) {
                    const int sampleCount = qMin(16, offsets.size());
                    for (int s = 0; s < sampleCount && ok; ++s) {
                        const int i = (sampleCount == 1)
                                          ? 0
                                          : int(qint64(s) * (offsets.size() - 1)
                                                / (sampleCount - 1));
                        if (!m_file.seek(offsets.at(i))) { ok = false; break; }
                        const QByteArray m = m_file.read(4);
                        if (m.size() != 4 || !isFrameMagic(m.constData())) ok = false;
                    }
                }
                if (ok && !offsets.isEmpty()) {
                    m_offsets = offsets;
                    m_indexBuilt = true;
                    m_indexReady = true;
                    m_frameCount = m_offsets.size();
                } else {
                    LOG_WARN("帧偏移索引校验失败, 改为顺序扫描");
                }
            }
        }
    }

    // 媒体文件名 (u32 长度 + UTF-8), 标志存在时任何越界都拒绝打开
    if (m_meta.flags & FrameFileFlags::kHasMedia) {
        const qint64 saved = m_file.pos();
        bool ok = mediaOffset > 0 && mediaOffset <= quint64(m_fileSize)
                  && quint64(m_fileSize) - mediaOffset >= 4
                  && m_file.seek(qint64(mediaOffset));
        quint32 len = 0;
        if (ok) {
            const QByteArray lenBuf = m_file.read(4);
            ok = lenBuf.size() == 4;
            if (ok) len = getU32(lenBuf.constData());
        }
        if (ok) {
            ok = len <= FrameFileV2::kMaxMediaNameLen
                 && quint64(len) <= quint64(m_fileSize) - mediaOffset - 4;
        }
        if (ok) {
            const QByteArray name = m_file.read(len);
            ok = name.size() == int(len);
            if (ok) m_meta.mediaFilePath = QString::fromUtf8(name);
        }
        if (!ok) {
            LOG_ERROR("媒体文件名偏移或长度越界");
            close();
            return false;
        }
        m_file.seek(saved);
    }

    // 总时长 (由首末帧时码换算, 仅元数据)
    if (m_frameCount > 0 && !m_indexReady) buildIndex();
    if (m_frameCount > 0 && m_indexReady && !m_offsets.isEmpty()) {
        SmpteTimecode first, last;
        if (smpteAt(0, first) && smpteAt(m_offsets.size() - 1, last)) {
            const qint64 t0 = smpteToTotal(first, m_meta.frameRate);
            const qint64 t1 = smpteToTotal(last, m_meta.frameRate);
            if (t1 > t0)
                m_meta.totalDurationUs = quint64((t1 - t0) * 1000000LL
                                                 / (nominalFpsOf(m_meta.frameRate)));
        }
    }

    LOG_INFO(QString("已打开文件: %1 (版本 0x%2, 端点 %3, 帧数 %4, 协议 %5)")
                 .arg(path)
                 .arg(version, 4, 16, QLatin1Char('0'))
                 .arg(m_endpoints.size())
                 .arg(m_frameCount)
                 .arg(int(m_meta.protocol)));
    return true;
}

void FrameFileReaderBase::close() {
    if (m_file.isOpen()) m_file.close();
    m_meta = FileMeta();
    m_endpoints.clear();
    m_dataStart = 0;
    m_fileSize = 0;
    m_indexOffset = 0;
    m_frameCount = 0;
    m_cursor = 0;
    m_offsets.clear();
    m_indexBuilt = false;
    m_indexReady = false;
}

qint64 FrameFileReaderBase::frameCount() const {
    if (!m_file.isOpen()) return 0;
    if (m_indexReady) return m_offsets.size();
    if (m_meta.totalFrames > 0) return qint64(m_meta.totalFrames);
    if (buildIndex()) return m_offsets.size();
    return 0;
}

bool FrameFileReaderBase::buildIndex() const {
    if (m_indexBuilt) return m_indexReady;
    m_indexBuilt = true;
    m_offsets.clear();
    if (!m_file.isOpen() || m_dataStart <= 0) return false;

    const qint64 limit = (m_indexOffset > 0) ? qint64(m_indexOffset) : m_fileSize;
    qint64 offset = m_dataStart;
    while (offset + 8 <= limit) {
        if (!m_file.seek(offset)) break;
        const QByteArray hdr = m_file.read(8);
        if (hdr.size() != 8) break;

        if (!isFrameMagic(hdr.constData())) {
            ++offset;   // 重同步: 逐字节扫描下一个 AFRM
            continue;
        }
        const quint32 len = getU32(hdr.constData() + 4);
        if (len < quint32(FrameFileV2::kFrameHeaderSize)
            || len > FrameFileV2::kMaxFrameLength) {
            ++offset;
            continue;
        }
        const qint64 payloadEnd = offset + 8 + qint64(len);
        if (payloadEnd + 4 > limit) break;

        if (!m_file.seek(payloadEnd)) break;
        const QByteArray tail = m_file.read(4);
        if (tail.size() != 4 || !isFrameEnd(tail.constData())) {
            ++offset;
            continue;
        }

        if (m_offsets.size() == std::numeric_limits<int>::max()) {
            LOG_ERROR("顺序扫描帧数超过当前平台索引上限");
            m_offsets.clear();
            return false;
        }
        m_offsets.append(offset);
        offset = payloadEnd + 4;
        if (m_meta.totalFrames > 0
            && qint64(m_offsets.size()) >= qint64(m_meta.totalFrames)) break;
    }

    m_indexReady = !m_offsets.isEmpty();
    if (m_indexReady) m_frameCount = m_offsets.size();
    return m_indexReady;
}

bool FrameFileReaderBase::readFrameAt(qint64 offset, RecordFrame &out) const {
    if (!m_file.seek(offset)) { LOG_WARN("readFrameAt: seek 失败"); return false; }
    const QByteArray lead = m_file.read(8);   // AFRM(4) + frameLength(4)
    if (lead.size() != 8 || !isFrameMagic(lead.constData())) {
        LOG_WARN(QString("readFrameAt: AFRM 校验失败 @%1 (size=%2)").arg(offset).arg(lead.size()));
        return false;
    }

    const quint32 len = getU32(lead.constData() + 4);
    if (len < quint32(FrameFileV2::kFrameHeaderSize)
        || len > FrameFileV2::kMaxFrameLength) {
        LOG_WARN(QString("readFrameAt: 长度越界 %1 @%2").arg(len).arg(offset));
        return false;
    }

    const QByteArray payload = m_file.read(len);
    if (payload.size() != qint64(len)) {
        LOG_WARN(QString("readFrameAt: 负载截断 %1/%2 @%3").arg(payload.size()).arg(len).arg(offset));
        return false;
    }
    const QByteArray tail = m_file.read(4);
    if (tail.size() != 4 || !isFrameEnd(tail.constData())) {
        LOG_WARN(QString("帧尾 AEND 校验失败 @%1, 跳过").arg(offset));
        return false;
    }

    out = RecordFrame();
    const char *p = payload.constData();
    out.frameIndex = getU32(p + 0);
    SmpteTimecode tc;
    tc.hours   = quint8(payload.at(4));
    tc.minutes = quint8(payload.at(5));
    tc.seconds = quint8(payload.at(6));
    tc.frames  = quint8(payload.at(7));
    tc.dropFrame = (m_meta.flags & FrameFileFlags::kDropFrame) != 0;
    if (!validSmpte(tc, m_meta.frameRate)) {
        LOG_WARN(QString("帧 %1 SMPTE 时间码越界, 跳过").arg(out.frameIndex));
        return false;
    }
    tc.valid = true;
    out.smpte = tc;
    out.flags = quint8(payload.at(8));
    const quint16 blockCount = getU16(p + 9);

    if (quint32(blockCount) > (len - FrameFileV2::kFrameHeaderSize)
                                  / FrameFileV2::kBlockHeaderSize) {
        LOG_WARN(QString("帧 %1 数据块数量越界, 跳过").arg(out.frameIndex));
        return false;
    }

    int pos = FrameFileV2::kFrameHeaderSize;
    for (quint16 i = 0; i < blockCount; ++i) {
        if (pos + FrameFileV2::kBlockHeaderSize > int(len)) return false;
        const quint16 epIndex = getU16(p + pos);
        const quint8  type    = quint8(payload.at(pos + 2));
        const quint16 dlen    = getU16(p + pos + 3);
        pos += FrameFileV2::kBlockHeaderSize;
        if (pos + int(dlen) > int(len)) return false;
        const QByteArray data = payload.mid(pos, dlen);
        pos += dlen;

        if (type == FRAME_BLOCK_DMX) {
            if (epIndex >= m_meta.endpointCount || dlen > 512) {
                LOG_WARN(QString("帧 %1 DMX512 数据块越界, 跳过整帧").arg(out.frameIndex));
                return false;
            }
            if (out.endpointData.contains(int(epIndex)))
                LOG_WARN(QString("帧 %1 端点 %2 重复, 保留最后一个")
                             .arg(out.frameIndex).arg(epIndex));
            out.endpointData.insert(int(epIndex), data);
        } else if (type == FRAME_BLOCK_ARTNET || type == FRAME_BLOCK_SACN) {
            out.rawPackets.append(data);
        }
        // RDM (1) 本期读回忽略
    }
    if (pos != int(len)) {
        LOG_WARN(QString("帧 %1 数据块总长与 frameLength 不一致, 跳过").arg(out.frameIndex));
        return false;
    }
    if (blockCount == 0)
        LOG_WARN(QString("帧 %1 没有数据块").arg(out.frameIndex));

    out.timestampUs = timestampUsFromSmpte(tc, m_meta.frameRate);
    return true;
}

qint64 FrameFileReaderBase::readFrames(qint64 index, qint64 count,
                                       QVector<RecordFrame> &out) {
    out.clear();
    if (!isOpen() || index < 0 || count <= 0) return 0;
    if (!m_indexReady && !buildIndex()) return 0;

    const qint64 total = m_offsets.size();
    if (index >= total) return 0;

    const qint64 kMaxBatch = 1000000;
    qint64 n = qMin<qint64>(count, total - index);
    n = qMin<qint64>(n, kMaxBatch);

    out.reserve(int(n));
    for (qint64 i = 0; i < n; ++i) {
        RecordFrame frame;
        if (!readFrameAt(m_offsets.at(int(index + i)), frame)) {
            LOG_WARN(QString("跳过损坏帧, 文件偏移 %1").arg(m_offsets.at(int(index + i))));
            continue;
        }
        out.append(frame);
    }
    // 游标按已扫描的候选帧前进, 避免损坏帧导致重复读取或死循环.
    m_cursor = index + n;
    return out.size();
}

bool FrameFileReaderBase::readNextFrame(RecordFrame &out) {
    if (!isOpen()) return false;
    if (m_cursor < 0) m_cursor = 0;
    while (m_cursor < frameCount()) {
        const qint64 before = m_cursor;
        QVector<RecordFrame> one;
        if (readFrames(m_cursor, 1, one) == 1) {
            out = one.at(0);
            return true;
        }
        if (m_cursor <= before) return false;   // 无前进时避免死循环
    }
    return false;
}

bool FrameFileReaderBase::seek(qint64 index) {
    if (!isOpen() || index < 0) return false;
    if (index > frameCount()) return false;
    m_cursor = index;
    return true;
}

bool FrameFileReaderBase::smpteAt(qint64 index, SmpteTimecode &tc) const {
    if (!m_file.isOpen()) return false;
    if (!m_indexReady && !buildIndex()) return false;
    if (index < 0 || index >= m_offsets.size()) return false;
    // AFRM(4)+frameLength(4)+frameIndex(4) 之后为时码 hh/mm/ss/ff
    if (!m_file.seek(m_offsets.at(int(index)) + 12)) return false;
    const QByteArray b = m_file.read(4);
    if (b.size() != 4) return false;
    tc.hours   = quint8(b.at(0));
    tc.minutes = quint8(b.at(1));
    tc.seconds = quint8(b.at(2));
    tc.frames  = quint8(b.at(3));
    tc.dropFrame = (m_meta.flags & FrameFileFlags::kDropFrame) != 0;
    tc.valid = true;
    return true;
}

qint64 FrameFileReaderBase::findFrameBySmpte(const SmpteTimecode &tc) {
    if (!isOpen()) return -1;
    if (!m_indexReady && !buildIndex()) return -1;
    const qint64 total = m_offsets.size();
    if (total <= 0) return -1;

    const qint64 target = smpteToTotal(tc, m_meta.frameRate);

    auto totalAt = [this](qint64 i, qint64 &out) -> bool {
        SmpteTimecode t;
        if (!smpteAt(i, t)) return false;
        out = smpteToTotal(t, m_meta.frameRate);
        return true;
    };

    qint64 first = 0, last = 0;
    if (!totalAt(0, first)) return -1;
    if (target <= first) return 0;
    if (!totalAt(total - 1, last)) return -1;
    if (target >= last) return total - 1;

    qint64 lo = 0, hi = total - 1;
    while (lo < hi) {
        const qint64 mid = (lo + hi + 1) / 2;
        qint64 t = 0;
        if (!totalAt(mid, t)) return -1;
        if (t <= target) lo = mid;
        else hi = mid - 1;
    }
    // lo 为 <= target 的最后一帧; 与下一帧比较, 取最近 (等距取前)
    if (lo + 1 < total) {
        qint64 tCur = 0, tNext = 0;
        if (totalAt(lo, tCur) && totalAt(lo + 1, tNext)) {
            // 等距时取较前一帧
            if ((tNext - target) < (target - tCur)) return lo + 1;
        }
    }
    return lo;
}

qint64 FrameFileReaderBase::findFrameByTimecode(qint64 timestampUs) {
    if (timestampUs < 0) timestampUs = 0;
    return findFrameBySmpte(smpteFromTimestampUs(timestampUs, m_meta.frameRate));
}

qint64 FrameFileReaderBase::readFrame(qint64 index, RecordFrame &out) {
    if (!isOpen() || index < 0) return 0;
    if (!m_indexReady && !buildIndex()) return 0;
    if (index >= m_offsets.size()) return 0;
    return readFrameAt(m_offsets.at(int(index)), out) ? 1 : 0;
}

bool FrameFileReaderBase::timecodeAt(qint64 index, SmpteTimecode &out) {
    return smpteAt(index, out);
}

qint64 FrameFileReaderBase::findFirstFrameAtOrAfter(const SmpteTimecode &tc) {
    if (!isOpen()) return -1;
    if (!m_indexReady && !buildIndex()) return -1;
    const qint64 n = m_offsets.size();
    if (n <= 0) return -1;
    const qint64 target = smpteToTotal(tc, m_meta.frameRate);
    qint64 lo = 0, hi = n;   // lower_bound: 第一个 >= target
    while (lo < hi) {
        const qint64 mid = (lo + hi) / 2;
        SmpteTimecode t;
        if (!smpteAt(mid, t)) return -1;
        if (smpteToTotal(t, m_meta.frameRate) < target) lo = mid + 1;
        else hi = mid;
    }
    return lo < n ? lo : -1;
}

qint64 FrameFileReaderBase::firstFrameWithTimecode(const SmpteTimecode &tc) {
    const qint64 i = findFirstFrameAtOrAfter(tc);
    if (i < 0) return -1;
    SmpteTimecode t;
    if (!smpteAt(i, t)) return -1;
    return smpteToTotal(t, m_meta.frameRate) == smpteToTotal(tc, m_meta.frameRate)
               ? i : -1;
}

qint64 FrameFileReaderBase::readFramesAtTimecode(const SmpteTimecode &tc, qint64 count,
                                                 QVector<RecordFrame> &out) {
    out.clear();
    const qint64 i = findFirstFrameAtOrAfter(tc);
    if (i < 0) return 0;
    return readFrames(i, count, out);
}

/* ================= FrameFileWriterBase ================= */

QByteArray FrameFileWriterBase::buildHeader(quint8 flags, quint32 totalFrames,
                                            quint64 indexOffset,
                                            quint64 mediaNameOffset) const {
    QByteArray b;
    b.reserve(FrameFileV2::kHeaderSize);
    b.append(kMagic, 8);
    putU16(b, FrameFileV2::kVersion);
    putU16(b, m_meta.frameRate);
    putU8(b, m_meta.timeCodeType);
    putU8(b, m_meta.timeCodeFormat);
    putU8(b, protocolId());
    putU8(b, flags);
    putU16(b, quint16(m_endpoints.size()));
    putU16(b, 0);   // reserved
    putU32(b, totalFrames);
    putU8(b, m_meta.startTimecode.hours);
    putU8(b, m_meta.startTimecode.minutes);
    putU8(b, m_meta.startTimecode.seconds);
    putU8(b, m_meta.startTimecode.frames);
    putU32(b, quint32(m_meta.endpointTableBytes));
    putU64(b, quint64(m_meta.createTimestampMs));
    putU64(b, indexOffset);
    putU64(b, mediaNameOffset);
    putU64(b, 0);   // reserved
    while (b.size() < FrameFileV2::kHeaderSize) b.append('\0');
    return b;
}

bool FrameFileWriterBase::create(const QString &path, const FileMeta &meta,
                                 const QList<Endpoint> &endpoints) {
    close();

    m_meta = meta;
    m_endpoints = endpoints;
    m_offsets.clear();
    m_nextIndex = 0;
    m_pendingValid = false;
    m_pending = RecordFrame();
    m_pendingTotal = 0;
    m_lastCommittedTotal = -1;
    m_firstTimestampSet = false;
    m_firstTimestampUs = 0;

    if (m_endpoints.size() > int(std::numeric_limits<quint16>::max())) {
        LOG_ERROR("端点数量超过 u16 上限");
        return false;
    }
    if (m_meta.mediaFilePath.toUtf8().size() > int(FrameFileV2::kMaxMediaNameLen)) {
        LOG_ERROR("媒体文件名超过 4096 字节上限");
        return false;
    }
    if (protocolId() == FRAME_PROTO_DMX512) {
        QList<Endpoint> validated;
        QSet<quint16> seen;
        for (const Endpoint &ep : m_endpoints) {
            const QByteArray com = ep.comPort.toUtf8();
            if (ep.universe < 1 || ep.universe > 32767 || com.isEmpty() || com.size() > 255) {
                LOG_ERROR(QString("DMX512 端点非法: universe=%1, COM 长度=%2")
                              .arg(ep.universe).arg(com.size()));
                return false;
            }
            if (seen.contains(ep.universe)) {
                LOG_WARN(QString("DMX512 universe %1 重复, 保留第一条").arg(ep.universe));
                continue;
            }
            seen.insert(ep.universe);
            validated.append(ep);
        }
        m_endpoints = validated;
    }

    if (m_meta.frameRate == 0) m_meta.frameRate = 30;
    const quint16 normalizedRate = normalizeFrameRate(m_meta.frameRate);
    if (normalizedRate != m_meta.frameRate) {
        m_meta.frameRate = normalizedRate;                 // 29.97→30, 不留小数
        m_meta.flags &= quint8(~FrameFileFlags::kDropFrame);
    }
    if (m_meta.createTimestampMs == 0)
        m_meta.createTimestampMs = quint64(QDateTime::currentMSecsSinceEpoch());

    m_file.setFileName(path);
    if (!m_file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        LOG_ERROR(QString("无法创建文件: %1 - %2").arg(path, m_file.errorString()));
        return false;
    }

    QByteArray ext;
    encodeExtHeader(ext);
    QByteArray table;
    encodeEndpointTable(m_endpoints, table);
    if (table.size() > int(FrameFileV2::kMaxEndpointTable)) {
        LOG_ERROR("端点表超过 1 MiB 上限");
        close();
        return false;
    }

    m_meta.endpointTableBytes = quint32(table.size());
    quint8 flags = 0;
    if (!ext.isEmpty()) flags |= FrameFileFlags::kHasExtHeader;
    flags |= (m_meta.flags & (FrameFileFlags::kTimecodeHasFrames | FrameFileFlags::kDropFrame));
    m_meta.flags = flags;

    const QByteArray header = buildHeader(flags, 0, 0, 0);
    if (m_file.write(header) != header.size()
        || (!ext.isEmpty() && m_file.write(ext) != ext.size())
        || (!table.isEmpty() && m_file.write(table) != table.size())) {
        close();
        return false;
    }
    m_dataStart = m_file.pos();
    return true;
}

bool FrameFileWriterBase::commitFrame(const RecordFrame &frame) {
    if (!m_file.isOpen()) return false;
    if (m_offsets.size() == std::numeric_limits<int>::max()) {
        LOG_ERROR("帧数超过当前平台索引上限");
        return false;
    }

    RecordFrame f = frame;
    f.frameIndex = m_nextIndex;

    QByteArray blocks;
    int blockCount = 0;
    const int maxBlocksBytes = int(FrameFileV2::kMaxFrameLength)
                             - FrameFileV2::kFrameHeaderSize;

    if (protocolId() == FRAME_PROTO_DMX512) {
        for (auto it = f.endpointData.constBegin(); it != f.endpointData.constEnd(); ++it) {
            const QByteArray &data = it.value();
            if (it.key() < 0 || it.key() >= m_endpoints.size()) {
                LOG_WARN(QString("DMX512 端点下标 %1 越界, 丢弃该数据块").arg(it.key()));
                continue;
            }
            if (data.size() > 512) {
                LOG_WARN(QString("DMX512 端点 %1 数据长度 %2 超过 512, 丢弃该数据块")
                             .arg(it.key()).arg(data.size()));
                continue;
            }
            if (blockCount >= int(std::numeric_limits<quint16>::max())) {
                LOG_WARN("数据块数量超过 u16 上限, 丢弃后续数据块");
                break;
            }
            if (blocks.size() + FrameFileV2::kBlockHeaderSize + data.size() > maxBlocksBytes) {
                LOG_WARN("帧负载超过 16 MiB, 丢弃后续数据块");
                break;
            }
            putU16(blocks, quint16(it.key()));
            putU8(blocks, FRAME_BLOCK_DMX);
            putU16(blocks, quint16(data.size()));
            blocks.append(data);
            ++blockCount;
        }
    } else {
        const quint8 type = (protocolId() == FRAME_PROTO_SACN) ? FRAME_BLOCK_SACN
                                                               : FRAME_BLOCK_ARTNET;
        for (QByteArray packet : f.rawPackets) {
            if (!prepareRawPacket(packet, f.frameIndex)) continue;
            if (packet.size() > 65535) {
                LOG_WARN(QString("原始协议包长度 %1 超过 u16 上限, 丢弃").arg(packet.size()));
                continue;
            }
            if (blockCount >= int(std::numeric_limits<quint16>::max())) {
                LOG_WARN("数据块数量超过 u16 上限, 丢弃后续数据包");
                break;
            }
            if (blocks.size() + FrameFileV2::kBlockHeaderSize + packet.size() > maxBlocksBytes) {
                LOG_WARN("帧负载超过 16 MiB, 丢弃后续数据包");
                break;
            }
            putU16(blocks, 0xFFFF);
            putU8(blocks, type);
            putU16(blocks, quint16(packet.size()));
            blocks.append(packet);
            ++blockCount;
        }
    }

    QByteArray payload;
    putU32(payload, f.frameIndex);
    putU8(payload, f.smpte.hours);
    putU8(payload, f.smpte.minutes);
    putU8(payload, f.smpte.seconds);
    putU8(payload, f.smpte.frames);
    putU8(payload, f.flags);
    putU16(payload, quint16(blockCount));
    payload.append(blocks);

    const quint32 frameLength = quint32(payload.size());
    if (frameLength < quint32(FrameFileV2::kFrameHeaderSize)
        || frameLength > FrameFileV2::kMaxFrameLength) {
        LOG_WARN(QString("帧 %1 负载长度越界 (%2), 丢弃").arg(f.frameIndex).arg(frameLength));
        return true;
    }

    const quint64 offset = quint64(m_file.pos());
    QByteArray record;
    record.reserve(12 + payload.size() + 4);
    record.append(FrameFileV2::kFrameMagic, 4);
    putU32(record, frameLength);
    record.append(payload);
    record.append(FrameFileV2::kFrameEnd, 4);

    if (m_file.write(record) != record.size()) {
        LOG_ERROR(QString("写入第 %1 帧失败").arg(f.frameIndex));
        return false;
    }

    m_offsets.append(offset);
    ++m_nextIndex;
    m_lastCommittedTotal = smpteToTotal(f.smpte, m_meta.frameRate);
    if (!m_meta.startTimecode.valid) m_meta.startTimecode = f.smpte;
    return true;
}

bool FrameFileWriterBase::writeFrame(const RecordFrame &frame) {
    if (!m_file.isOpen()) return false;

    const bool frameLevel = (m_meta.flags & FrameFileFlags::kTimecodeHasFrames) != 0;
    SmpteTimecode tc = frame.smpte;

    if (!frameLevel) {
        // 秒级: 按距首帧的经过时间生成唯一时码, 全部写入
        if (!m_firstTimestampSet) {
            m_firstTimestampUs = frame.timestampUs;
            m_firstTimestampSet = true;
        }
        qint64 elapsed = frame.timestampUs - m_firstTimestampUs;
        if (elapsed < 0) elapsed = 0;
        tc = smpteFromTimestampUs(elapsed, m_meta.frameRate);
        tc.dropFrame = (m_meta.flags & FrameFileFlags::kDropFrame) != 0;
        tc.valid = true;
        const qint64 total = smpteToTotal(tc, m_meta.frameRate);
        if (m_lastCommittedTotal >= 0 && total <= m_lastCommittedTotal) {
            LOG_WARN(QString("时间码未前进, 丢弃当前帧 (%1:%2:%3:%4)")
                         .arg(tc.hours).arg(tc.minutes).arg(tc.seconds).arg(tc.frames));
            return true;
        }
        RecordFrame f = frame;
        f.smpte = tc;
        return commitFrame(f);
    }

    // 帧级: 使用输入时码; 相邻同码保留最后一帧, 倒退丢弃
    if (!tc.valid) tc = smpteFromTimestampUs(frame.timestampUs, m_meta.frameRate);
    tc.dropFrame = (m_meta.flags & FrameFileFlags::kDropFrame) != 0;
    tc.valid = true;
    const qint64 total = smpteToTotal(tc, m_meta.frameRate);

    if (m_pendingValid) {
        if (total == m_pendingTotal) {
            m_pending = frame;          // 保留最后一帧, 前帧丢弃
            m_pending.smpte = tc;
            return true;
        }
        if (total < m_pendingTotal) {
            LOG_WARN(QString("时间码倒退, 丢弃当前帧 (%1:%2:%3:%4)")
                         .arg(tc.hours).arg(tc.minutes).arg(tc.seconds).arg(tc.frames));
            return true;
        }
        if (!commitFrame(m_pending)) return false;
        m_pending = frame;
        m_pending.smpte = tc;
        m_pendingTotal = total;
        return true;
    }

    m_pending = frame;
    m_pending.smpte = tc;
    m_pendingTotal = total;
    m_pendingValid = true;
    return true;
}

bool FrameFileWriterBase::finalize() {
    if (!m_file.isOpen()) return false;
    if (m_meta.mediaFilePath.toUtf8().size() > int(FrameFileV2::kMaxMediaNameLen)) {
        LOG_ERROR("媒体文件名超过 4096 字节上限");
        return false;
    }

    if (m_pendingValid) {
        if (!commitFrame(m_pending)) return false;
        m_pendingValid = false;
    }

    if (m_offsets.size() > std::numeric_limits<int>::max() / 8) {
        LOG_ERROR("帧索引字节数超过当前平台上限");
        return false;
    }
    const qint64 framesEnd = m_file.pos();
    if (framesEnd < 0) return false;
    const quint64 indexOffset = m_offsets.isEmpty() ? 0 : quint64(framesEnd);

    QByteArray index;
    index.reserve(m_offsets.size() * 8);
    for (quint64 off : m_offsets) putU64(index, off);
    if (!index.isEmpty() && m_file.write(index) != index.size()) return false;

    quint64 mediaOffset = 0;
    if (!m_meta.mediaFilePath.isEmpty()) {
        mediaOffset = quint64(m_file.pos());
        const QByteArray name = m_meta.mediaFilePath.toUtf8();
        QByteArray blob;
        putU32(blob, quint32(name.size()));
        blob.append(name);
        if (m_file.write(blob) != blob.size()) return false;
    }

    m_meta.totalFrames = quint32(m_offsets.size());
    m_meta.flags &= quint8(~(FrameFileFlags::kHasIndex | FrameFileFlags::kHasMedia));
    if (!m_offsets.isEmpty()) m_meta.flags |= FrameFileFlags::kHasIndex;
    if (mediaOffset > 0) m_meta.flags |= FrameFileFlags::kHasMedia;

    const QByteArray header = buildHeader(m_meta.flags, m_meta.totalFrames,
                                          indexOffset, mediaOffset);
    if (!m_file.seek(0)) return false;
    if (m_file.write(header) != header.size()) return false;
    if (!syncFileToDisk(m_file)) {
        LOG_ERROR(QString("文件同步到磁盘失败: %1").arg(m_file.errorString()));
        return false;
    }
    return true;
}

void FrameFileWriterBase::close() {
    if (m_file.isOpen()) {
        m_file.flush();
        m_file.close();
    }
    m_offsets.clear();
    m_endpoints.clear();
    m_pendingValid = false;
}

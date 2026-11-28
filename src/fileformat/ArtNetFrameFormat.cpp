// ArtNetFrameFormat.cpp
#include "ArtNetFrameFormat.h"
#include "ArtRecReader.h"

#include <cstring>
#include <memory>

namespace {

const char kMagic[8] = {'A', 'R', 'T', 'R', 'E', 'C', '\0', '\0'};

inline quint16 getU16le(const char *p) {
    return quint16(quint8(p[0]) | (quint16(quint8(p[1])) << 8));
}
inline quint16 getU16be(const char *p) {
    return quint16((quint16(quint8(p[0])) << 8) | quint8(p[1]));
}
inline quint16 readVersion(const QByteArray &head) {
    if (head.size() < 10) return 0;
    if (std::memcmp(head.constData(), kMagic, 8) != 0) return 0;
    return getU16le(head.constData() + 8);
}

// ArtDmx 基本校验 (ID / OpCode / 长度口径), 并返回可替换 Sequence 的包
bool validArtDmx(const QByteArray &p) {
    if (p.size() < 19) return false;
    if (std::memcmp(p.constData(), "Art-Net\0", 8) != 0) return false;
    if (getU16le(p.constData() + 8) != 0x5000) return false;   // 只收 ArtDmx
    const quint16 protVer = getU16be(p.constData() + 10);
    const quint16 length  = getU16be(p.constData() + 16);
    if (protVer >= 14) {
        // 起始码独立: Length 为通道字节数, 偶数 2..512, 包长 = 19 + Length
        if (length < 2 || length > 512 || (length & 1) != 0) return false;
        if (p.size() < 19 + int(length)) return false;
    } else {
        // ProtVer < 14: 兼容 530B 口径 (512B 数据区含起始码)
        if (p.size() < 19) return false;
    }
    return true;
}

// v2 容器读取器 (协议 = Art-Net, 无端点表 / 无扩展头)
class ArtNetV2Reader : public FrameFileReaderBase {
protected:
    quint8 protocolId() const override { return FRAME_PROTO_ARTNET; }
};

// v2 容器写入器
class ArtNetV2Writer : public FrameFileWriterBase {
protected:
    quint8 protocolId() const override { return FRAME_PROTO_ARTNET; }

    bool prepareRawPacket(QByteArray &packet, quint32 frameIndex) override {
        if (!validArtDmx(packet)) return false;
        if (packet.size() >= 13) packet[12] = char(frameIndex & 0xFF);  // Sequence
        return true;
    }
};

// v1 旧文件读取器: 委托 ArtRecReader, 映射到统一模型
class ArtNetV1Reader : public IFrameFileReader {
public:
    bool open(const QString &path) override {
        close();
        if (!m_reader.open(path)) return false;
        const ArtRecHeader &h = m_reader.header();
        if (h.version >= FrameFileV2::kVersionV1Threshold) {
            m_reader.close();
            return false;
        }

        m_meta = FileMeta();
        m_meta.version           = h.version;
        m_meta.protocol          = FRAME_PROTO_ARTNET;
        m_meta.frameRate         = h.frameRate;
        m_meta.timeCodeType      = h.timeCodeType;
        m_meta.timeCodeFormat    = h.timeCodeFormat;
        m_meta.totalFrames       = h.totalFrames;
        m_meta.totalDurationUs   = h.totalDurationUs;
        m_meta.createTimestampMs = h.createTimestamp;
        m_meta.mediaFilePath     = m_reader.mediaFilePath();
        m_meta.endpointCount     = quint16(m_reader.universes().size());

        m_endpoints.clear();
        for (const UniverseEntry &u : m_reader.universes()) {
            Endpoint ep;
            ep.protocol = FRAME_PROTO_ARTNET;
            ep.universe = u.encoded();
            m_endpoints.append(ep);
        }
        m_cursor = 0;
        return true;
    }

    void close() override {
        m_reader.close();
        m_meta = FileMeta();
        m_endpoints.clear();
        m_cursor = 0;
    }

    bool isOpen() const override { return m_reader.isValid(); }

    const FileMeta        &meta() const override { return m_meta; }
    const QList<Endpoint> &endpoints() const override { return m_endpoints; }
    qint64                 frameCount() const override { return qint64(m_meta.totalFrames); }

    qint64 readFrames(qint64 index, qint64 count, QVector<RecordFrame> &out) override {
        out.clear();
        if (!isOpen() || index < 0 || count <= 0) return 0;
        const qint64 total = frameCount();
        if (total > 0 && index >= total) return 0;
        if (!m_reader.seekToFrame(index)) return 0;

        for (qint64 i = 0; i < count; ++i) {
            qint64 idx = -1, tsUs = 0;
            QMap<int, QByteArray> data;
            if (!m_reader.readNextFrame(idx, tsUs, data)) break;
            RecordFrame f;
            f.frameIndex  = quint32(idx);
            f.timestampUs = tsUs;
            f.smpte        = smpteFromTimestampUs(tsUs, m_meta.frameRate);
            f.endpointData = data;
            out.append(f);
            if (total > 0 && index + out.size() >= total) break;
        }
        m_cursor = index + out.size();
        return out.size();
    }

    bool readNextFrame(RecordFrame &out) override {
        QVector<RecordFrame> one;
        if (readFrames(m_cursor, 1, one) != 1) return false;
        out = one.at(0);
        return true;
    }

    bool seek(qint64 index) override {
        if (!isOpen() || index < 0 || index > frameCount()) return false;
        m_cursor = index;
        return true;
    }

    qint64 findFrameBySmpte(const SmpteTimecode &tc) override {
        return findFrameByTimecode(timestampUsFromSmpte(tc, m_meta.frameRate));
    }

    qint64 findFrameByTimecode(qint64 timestampUs) override {
        const qint64 total = frameCount();
        if (total <= 0) return -1;

        auto tsAt = [this](qint64 i) -> qint64 {
            QVector<RecordFrame> one;
            if (readFrames(i, 1, one) != 1) return -1;
            return one.at(0).timestampUs;
        };

        const qint64 first = tsAt(0);
        if (first < 0) return -1;
        if (timestampUs <= first) return 0;
        const qint64 last = tsAt(total - 1);
        if (last < 0) return -1;
        if (timestampUs >= last) return total - 1;

        qint64 lo = 0, hi = total - 1;
        while (lo < hi) {
            const qint64 mid = (lo + hi + 1) / 2;
            const qint64 ts = tsAt(mid);
            if (ts < 0) return -1;
            if (ts <= timestampUs) lo = mid;
            else hi = mid - 1;
        }
        return lo;
    }

private:
    ArtRecReader m_reader;
    FileMeta m_meta;
    QList<Endpoint> m_endpoints;
    qint64 m_cursor = 0;
};

// 按文件版本选择 v1 / v2 读取器
class ArtNetReader : public IFrameFileReader {
public:
    bool open(const QString &path) override {
        close();
        QFile probe(path);
        if (!probe.open(QIODevice::ReadOnly)) return false;
        const QByteArray head = probe.read(16);
        probe.close();
        if (readVersion(head) == 0) return false;

        if (readVersion(head) >= FrameFileV2::kVersionV1Threshold)
            m_impl.reset(new ArtNetV2Reader);
        else
            m_impl.reset(new ArtNetV1Reader);

        if (!m_impl->open(path)) {
            m_impl.reset();
            return false;
        }
        return true;
    }

    void close() override {
        if (m_impl) m_impl->close();
        m_impl.reset();
    }

    bool isOpen() const override { return m_impl && m_impl->isOpen(); }
    const FileMeta        &meta() const override { return m_impl->meta(); }
    const QList<Endpoint> &endpoints() const override { return m_impl->endpoints(); }
    qint64 frameCount() const override { return m_impl ? m_impl->frameCount() : 0; }
    qint64 readFrames(qint64 index, qint64 count, QVector<RecordFrame> &out) override {
        out.clear();
        return m_impl ? m_impl->readFrames(index, count, out) : 0;
    }
    bool readNextFrame(RecordFrame &out) override {
        return m_impl && m_impl->readNextFrame(out);
    }
    bool seek(qint64 index) override { return m_impl && m_impl->seek(index); }
    qint64 findFrameBySmpte(const SmpteTimecode &tc) override {
        return m_impl ? m_impl->findFrameBySmpte(tc) : -1;
    }
    qint64 findFrameByTimecode(qint64 timestampUs) override {
        return m_impl ? m_impl->findFrameByTimecode(timestampUs) : -1;
    }
    qint64 readFrame(qint64 index, RecordFrame &out) override {
        return m_impl ? m_impl->readFrame(index, out) : 0;
    }
    bool timecodeAt(qint64 index, SmpteTimecode &out) override {
        return m_impl && m_impl->timecodeAt(index, out);
    }
    qint64 findFirstFrameAtOrAfter(const SmpteTimecode &tc) override {
        return m_impl ? m_impl->findFirstFrameAtOrAfter(tc) : -1;
    }
    qint64 firstFrameWithTimecode(const SmpteTimecode &tc) override {
        return m_impl ? m_impl->firstFrameWithTimecode(tc) : -1;
    }
    qint64 readFramesAtTimecode(const SmpteTimecode &tc, qint64 count,
                                QVector<RecordFrame> &out) override {
        out.clear();
        return m_impl ? m_impl->readFramesAtTimecode(tc, count, out) : 0;
    }

private:
    std::unique_ptr<IFrameFileReader> m_impl;
};

} // namespace

FileCapability ArtNetFrameFormat::capability() const {
    FileCapability c;
    c.readable     = true;
    c.writable     = true;
    c.randomAccess = true;
    c.seekable     = true;
    c.streaming    = true;
    return c;
}

int ArtNetFrameFormat::probeScore(const QByteArray &head) const {
    const quint16 version = readVersion(head);
    if (version == 0) return 0;
    if (version >= FrameFileV2::kVersionV1Threshold) {
        if (head.size() < 15) return 0;
        return quint8(head.at(14)) == FRAME_PROTO_ARTNET ? 100 : 0;
    }
    return 90;   // v1 只读 (Art-Net)
}

IFrameFileReader *ArtNetFrameFormat::createReader() {
    return new ArtNetReader;
}

IFrameFileWriter *ArtNetFrameFormat::createWriter() {
    return new ArtNetV2Writer;
}

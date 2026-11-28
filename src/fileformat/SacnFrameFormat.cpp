// SacnFrameFormat.cpp
#include "SacnFrameFormat.h"

#include <cstring>

namespace {

const char kMagic[8] = {'A', 'R', 'T', 'R', 'E', 'C', '\0', '\0'};
constexpr int kCidLen = 16;

inline quint16 getU16le(const char *p) {
    return quint16(quint8(p[0]) | (quint16(quint8(p[1])) << 8));
}
inline quint16 getU16be(const char *p) {
    return quint16((quint16(quint8(p[0])) << 8) | quint8(p[1]));
}
inline quint32 getU32be(const char *p) {
    return (quint32(quint8(p[0])) << 24) | (quint32(quint8(p[1])) << 16)
         | (quint32(quint8(p[2])) << 8) | quint32(quint8(p[3]));
}
inline quint16 readVersion(const QByteArray &head) {
    if (head.size() < 10) return 0;
    if (std::memcmp(head.constData(), kMagic, 8) != 0) return 0;
    return getU16le(head.constData() + 8);
}

// 校验并替换 E1.31 Data 包的 Sequence
bool prepareSacnPacket(QByteArray &p, quint32 frameIndex) {
    if (p.size() < 126) return false;
    const int acnOff = p.indexOf("ASC-E1.17");
    if (acnOff < 0) return false;
    const int shift = 20 - acnOff;      // 完整包 acnOff=20 → 0; 省略前导 → >0
    if (shift < 0) return false;
    auto off = [shift](int fullOff) { return fullOff - shift; };

    if (off(144) > p.size()) return false;
    if (getU32be(p.constData() + off(34)) != 0x00000004u) return false;  // Root Vector
    if (getU32be(p.constData() + off(56)) != 0x00000002u) return false;  // Framing Vector
    if (quint8(p.at(off(135))) != 0x02) return false;                    // DMP Vector
    if (quint8(p.at(off(143))) != 0x00) return false;                    // Start Code
    const quint16 universe = getU16be(p.constData() + off(131));
    if (universe < 1 || universe > 63999) return false;
    const quint16 count = getU16be(p.constData() + off(141));
    if (count > 513) return false;
    // 包长 ≥ 起始码位置 + (count - 1) 字节
    if (off(144) + int(count) - 1 > p.size()) return false;

    const int seqOff = off(129);
    if (seqOff < 0 || seqOff >= p.size()) return false;
    p[seqOff] = char(frameIndex & 0xFF);
    return true;
}

class SacnReader : public FrameFileReaderBase {
protected:
    quint8 protocolId() const override { return FRAME_PROTO_SACN; }

    bool decodeExtHeader(quint16 version) override {
        Q_UNUSED(version);
        const QByteArray lenBuf = m_file.read(2);
        if (lenBuf.size() != 2) return false;
        const quint16 len = getU16le(lenBuf.constData());
        if (len > 0) {
            const QByteArray name = m_file.read(len);
            if (name.size() != len) return false;
            metaRef().sourceName = QString::fromUtf8(name);
        }
        const QByteArray cid = m_file.read(kCidLen);
        if (cid.size() != kCidLen) return false;
        metaRef().sourceCid = cid;
        return true;
    }
};

class SacnWriter : public FrameFileWriterBase {
protected:
    quint8 protocolId() const override { return FRAME_PROTO_SACN; }

    void encodeExtHeader(QByteArray &out) override {
        const QByteArray name = metaRef().sourceName.toUtf8();
        const quint16 len = quint16(qMin<int>(name.size(), 255));
        out.append(char(len & 0xFF));
        out.append(char((len >> 8) & 0xFF));
        out.append(name.left(len));
        QByteArray cid = metaRef().sourceCid;
        if (cid.size() != kCidLen) cid = QByteArray(kCidLen, '\0');
        out.append(cid);
    }

    bool prepareRawPacket(QByteArray &packet, quint32 frameIndex) override {
        return prepareSacnPacket(packet, frameIndex);
    }
};

} // namespace

FileCapability SacnFrameFormat::capability() const {
    FileCapability c;
    c.readable     = true;
    c.writable     = true;
    c.randomAccess = true;
    c.seekable     = true;
    c.streaming    = true;
    return c;
}

int SacnFrameFormat::probeScore(const QByteArray &head) const {
    const quint16 version = readVersion(head);
    if (version == 0 || version < FrameFileV2::kVersionV1Threshold) return 0;
    if (head.size() < 15) return 0;
    return quint8(head.at(14)) == FRAME_PROTO_SACN ? 100 : 0;
}

IFrameFileReader *SacnFrameFormat::createReader() { return new SacnReader; }
IFrameFileWriter *SacnFrameFormat::createWriter() { return new SacnWriter; }

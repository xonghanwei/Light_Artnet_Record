// Dmx512FrameFormat.cpp
#include "Dmx512FrameFormat.h"

#include <cstring>

namespace {

const char kMagic[8] = {'A', 'R', 'T', 'R', 'E', 'C', '\0', '\0'};

inline quint16 getU16le(const char *p) {
    return quint16(quint8(p[0]) | (quint16(quint8(p[1])) << 8));
}
inline quint16 readVersion(const QByteArray &head) {
    if (head.size() < 10) return 0;
    if (std::memcmp(head.constData(), kMagic, 8) != 0) return 0;
    return getU16le(head.constData() + 8);
}

class Dmx512Reader : public FrameFileReaderBase {
protected:
    quint8 protocolId() const override { return FRAME_PROTO_DMX512; }

    bool decodeExtHeader(quint16 version) override {
        Q_UNUSED(version);
        // deviceNameLen(u16) + deviceName
        const QByteArray lenBuf = m_file.read(2);
        if (lenBuf.size() != 2) return false;
        const quint16 len = getU16le(lenBuf.constData());
        if (len > 0) {
            const QByteArray name = m_file.read(len);
            if (name.size() != len) return false;
            metaRef().sourceName = QString::fromUtf8(name);
        }
        return true;
    }

    bool decodeEndpointTable(quint32 tableBytes, quint16 count) override {
        if (tableBytes == 0) return count == 0;
        const QByteArray table = m_file.read(tableBytes);
        if (table.size() != qint64(tableBytes)) return false;

        QList<Endpoint> &eps = endpointsRef();
        eps.clear();
        int pos = 0;        for (quint16 i = 0; i < count; ++i) {
            if (pos + 3 > table.size()) return false;
            Endpoint ep;
            ep.protocol = FRAME_PROTO_DMX512;
            ep.universe = getU16le(table.constData() + pos);
            const quint8 comLen = quint8(table.at(pos + 2));
            pos += 3;
            if (ep.universe < 1 || ep.universe > 32767 || comLen < 1
                || pos + comLen > table.size()) return false;
            ep.comPort = QString::fromUtf8(table.constData() + pos, comLen);
            pos += comLen;
            eps.append(ep);
        }
        return pos == table.size();
    }
};

class Dmx512Writer : public FrameFileWriterBase {
protected:
    quint8 protocolId() const override { return FRAME_PROTO_DMX512; }

    void encodeExtHeader(QByteArray &out) override {
        const QByteArray name = metaRef().sourceName.toUtf8();
        const quint16 len = quint16(qMin<int>(name.size(), 255));
        out.append(char(len & 0xFF));
        out.append(char((len >> 8) & 0xFF));
        out.append(name.left(len));
    }

    void encodeEndpointTable(const QList<Endpoint> &eps, QByteArray &out) override {
        for (const Endpoint &ep : eps) {
            // create() 已完成 universe/COM 长度校验, 此处不再静默截断
            const QByteArray com = ep.comPort.toUtf8();
            out.append(char(ep.universe & 0xFF));
            out.append(char((ep.universe >> 8) & 0xFF));
            out.append(char(quint8(com.size())));
            out.append(com);
        }
    }
};

} // namespace

FileCapability Dmx512FrameFormat::capability() const {
    FileCapability c;
    c.readable     = true;
    c.writable     = true;
    c.randomAccess = true;
    c.seekable     = true;
    c.streaming    = true;
    return c;
}

int Dmx512FrameFormat::probeScore(const QByteArray &head) const {
    const quint16 version = readVersion(head);
    if (version == 0 || version < FrameFileV2::kVersionV1Threshold) return 0;
    if (head.size() < 15) return 0;
    return quint8(head.at(14)) == FRAME_PROTO_DMX512 ? 100 : 0;
}

IFrameFileReader *Dmx512FrameFormat::createReader() { return new Dmx512Reader; }
IFrameFileWriter *Dmx512FrameFormat::createWriter() { return new Dmx512Writer; }

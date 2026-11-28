// Dmx512FrameFormat.h — DMX512 文件格式 (.artdmx)
//
// 帧负载为 512 通道裸数据 (不含起始码), 端点表记录 universe → COM 映射.
// 扩展头: deviceNameLen(u16) + deviceName(UTF-8).
#ifndef DMX512_FRAME_FORMAT_H
#define DMX512_FRAME_FORMAT_H

#include "FrameFileBase.h"

class Dmx512FrameFormat : public IFrameFileFormat {
public:
    QString formatId() const override { return QStringLiteral("dmx512"); }
    QString displayName() const override { return QStringLiteral("DMX512"); }
    QStringList fileExtensions() const override { return {QStringLiteral("artdmx")}; }
    FileCapability capability() const override;

    int probeScore(const QByteArray &head) const override;
    QString lastError() const override { return m_error; }

    IFrameFileReader *createReader() override;
    IFrameFileWriter *createWriter() override;

private:
    QString m_error;
};

#endif // DMX512_FRAME_FORMAT_H

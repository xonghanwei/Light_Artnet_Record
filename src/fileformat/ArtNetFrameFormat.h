// ArtNetFrameFormat.h — Art-Net 文件格式 (.artrec)
//
// v2 (0x0200+): 冻结版容器, 帧负载为原始 ArtDmx 包, 可读写;
// v1 (0x0100):  旧录制文件, 只读 (委托 ArtRecReader).
#ifndef ARTNET_FRAME_FORMAT_H
#define ARTNET_FRAME_FORMAT_H

#include "FrameFileBase.h"

class ArtNetFrameFormat : public IFrameFileFormat {
public:
    QString formatId() const override { return QStringLiteral("artnet"); }
    QString displayName() const override { return QStringLiteral("Art-Net"); }
    QStringList fileExtensions() const override { return {QStringLiteral("artrec")}; }
    FileCapability capability() const override;

    int probeScore(const QByteArray &head) const override;
    QString lastError() const override { return m_error; }

    IFrameFileReader *createReader() override;
    IFrameFileWriter *createWriter() override;

private:
    QString m_error;
};

#endif // ARTNET_FRAME_FORMAT_H

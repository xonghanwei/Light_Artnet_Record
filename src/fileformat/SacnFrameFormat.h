// SacnFrameFormat.h — sACN 文件格式 (.artsacn)
//
// 帧负载为原始 E1.31 Data 包, 无端点表.
// 扩展头: sourceNameLen(u16) + sourceName(UTF-8) + CID(16B).
#ifndef SACN_FRAME_FORMAT_H
#define SACN_FRAME_FORMAT_H

#include "FrameFileBase.h"

class SacnFrameFormat : public IFrameFileFormat {
public:
    QString formatId() const override { return QStringLiteral("sacn"); }
    QString displayName() const override { return QStringLiteral("sACN E1.31"); }
    QStringList fileExtensions() const override { return {QStringLiteral("artsacn")}; }
    FileCapability capability() const override;

    int probeScore(const QByteArray &head) const override;
    QString lastError() const override { return m_error; }

    IFrameFileReader *createReader() override;
    IFrameFileWriter *createWriter() override;

private:
    QString m_error;
};

#endif // SACN_FRAME_FORMAT_H

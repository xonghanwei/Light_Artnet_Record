// ArtRecPacketRecorder.h - 把原始 ArtDmx 包逐包写入 ArtRec (v2) 文件
#ifndef ARTREC_PACKET_RECORDER_H
#define ARTREC_PACKET_RECORDER_H

#include "../fileformat/IFrameFile.h"
#include <QObject>
#include <QString>

/**
 * @brief 轻量 ArtRec 录制器: 每个收到的原始 ArtDmx 包写一帧
 *
 * 不经 RecorderEngine / 时钟: 帧时码由开始录制起的经过时间按 frameRate 量化,
 * 同一时码的相邻帧由格式层保留最后一帧 (与常规录制行为一致).
 * 输出为 v2 容器 (0x0201), 协议 = Art-Net, 无端点表, 可直接用现有播放/文件页读取.
 *
 * 仅接受 ArtDmx 口径合法的包: 18 字节固定头 + Length 字节数据,
 * Length 偶数 2..512, 整包 = 18 + Length (20..530), 无起始码.
 */
class ArtRecPacketRecorder : public QObject {
    Q_OBJECT
public:
    explicit ArtRecPacketRecorder(QObject *parent = nullptr);
    ~ArtRecPacketRecorder() override;

    bool start(const QString &filePath, int frameRate = 30);
    void stop();                       // finalize + 关闭文件
    bool isRecording() const;

    /** @brief 写入一个完整 ArtDmx 原始包; false = 非法包被跳过或写入失败 */
    bool recordPacket(const QByteArray &rawPacket, qint64 timestampUs);

    qint64 packetsWritten() const { return m_packets; }
    qint64 bytesWritten() const { return m_bytes; }
    qint64 packetsSkipped() const { return m_skipped; }
    QString filePath() const { return m_path; }
    int frameRate() const { return m_frameRate; }

signals:
    void errorOccurred(const QString &message);

private:
    IFrameFileWriter *m_writer = nullptr;
    QString m_path;
    int m_frameRate = 30;
    qint64 m_startUs = -1;   // 首包时间戳 (<0 = 尚未收到首包)
    qint64 m_packets = 0;
    qint64 m_bytes = 0;
    qint64 m_skipped = 0;
};

#endif // ARTREC_PACKET_RECORDER_H

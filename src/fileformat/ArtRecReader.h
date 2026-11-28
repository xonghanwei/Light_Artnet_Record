// ArtRecReader.h - 录制文件读取器 (用于回放和验证)
#ifndef ARTREC_READER_H
#define ARTREC_READER_H

#include "ArtRecTypes.h"
#include <QObject>
#include <QFile>
#include <QByteArray>
#include <QMap>
#include <QHash>
#include <QList>
#include <QVector>

class IFrameFileReader;

class ArtRecReader {
public:
    ArtRecReader();
    ~ArtRecReader();
    
    bool open(const QString &filePath);
    void close();
    
    bool isValid() const { return m_initialized && m_header.isValid(); }
    
    const ArtRecHeader& header() const { return m_header; }
    const QList<UniverseEntry>& universes() const { return m_universes; }
    
    /**
     * @brief 读取下一帧
     * @param frameIndex 输出帧序号
     * @param timestampUs 输出时间戳
     * @param universeData 输出Universe数据 (key=universe index)
     * @return 成功返回true, 文件结束返回false
     */
    bool readNextFrame(qint64 &frameIndex, qint64 &timestampUs,
                       QMap<int, QByteArray> &universeData);
    
    /**
     * @brief 定位到指定帧
     *
     * 注意: frameIndex 是文件内 0 基序号 (跳过前 N 帧), 不是 .artrec 中存储的绝对时码帧号。
     * 仅供 SDK / UI 插件的外部时间码同步回放使用 (其传入值由相对时间码换算而来);
     * 播放器 (ArtRecFileSource) 不使用此接口, loop 回卷通过重新打开文件实现。
     *
     * 定位代价与跨度无关: 定长帧文件 (录制器写出的文件) 直接按帧长算偏移;
     * 变长帧文件 (如含 RDM 块) 在首次跳转时建立一次帧偏移索引, 之后按索引定位。
     */
    bool seekToFrame(qint64 frameIndex);
    
    /**
     * @brief 获取关联的媒体文件路径
     */
    QString mediaFilePath() const;
    
    qint64 currentFrame() const { return m_currentFrame; }
    
private:
    // v2 (冻结版) 容器通过 IFrameFileReader 统一读取, 对外仍暴露 v1 风格 API.
    bool openV2(const QString &filePath);
    bool readNextFrameV2(qint64 &frameIndex, qint64 &timestampUs,
                         QMap<int, QByteArray> &universeData);

    ArtRecHeader m_header;
    QList<UniverseEntry> m_universes;
    mutable QFile m_file;
    bool m_initialized = false;
    qint64 m_currentFrame = -1;

    // v2 读取器与 universe 索引映射 (Art-Net Port-Address → 序号)
    IFrameFileReader *m_v2 = nullptr;
    QHash<quint16, int> m_universeIndex;

    // 帧区起点 (文件头 + Universe 映射表之后) 与文件长度
    qint64 m_dataStart = 0;
    qint64 m_fileSize = 0;
    // 定长帧记录长度; >0 表示可直接用 frameIndex 算偏移 (O(1) 定位)
    qint64 m_fixedFrameSize = 0;
    // 变长帧文件的帧偏移索引 (按记录顺序, 首次大跨度跳转时构建一次)
    QVector<qint64> m_frameOffsets;
    bool m_indexBuilt = false;

    // 探测帧区是否为定长记录, 是则记录单帧长度
    bool detectFixedFrameSize();
    // 构建帧偏移索引; 已构建返回是否可用
    bool buildFrameIndex();
    
    bool readFrameRecord(FrameRecordHeader &frameHeader,
                         QMap<int, QByteArray> &universeData);
};

#endif // ARTREC_READER_H

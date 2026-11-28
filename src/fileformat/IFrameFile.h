// IFrameFile.h — 文件格式抽象接口 (读 / 写角色分离)
//
// 设计要点:
//   * IFileFormat 描述格式身份与能力, 只读格式可返回 nullptr writer;
//   * IFrameFileReader 提供随机读 (readFrames) 与顺序读 (readNextFrame);
//   * IFrameFileWriter 负责创建 / 逐帧写入 / 收尾;
//   * 内容优先探测 (probeScore), 扩展名仅兜底.
#ifndef IFRAME_FILE_H
#define IFRAME_FILE_H

#include "FrameFileTypes.h"
#include <QStringList>
#include <QVector>

class IFileFormat {
public:
    virtual ~IFileFormat() = default;

    virtual QString     formatId() const = 0;        // "artnet" / "dmx512" / "sacn"
    virtual QString     displayName() const = 0;
    virtual QStringList fileExtensions() const = 0;
    virtual FileCapability capability() const = 0;

    // 探测: 只读文件头即可判断; 0=不匹配, 分值越高越可信
    virtual int     probeScore(const QByteArray &head) const = 0;
    virtual QString lastError() const { return QString(); }
};

class IFileReader {
public:
    virtual ~IFileReader() = default;
    virtual bool open(const QString &path) = 0;
    virtual void close() = 0;
    virtual bool isOpen() const = 0;
};

class IFrameFileReader : public IFileReader {
public:
    virtual const FileMeta        &meta() const = 0;
    virtual const QList<Endpoint> &endpoints() const = 0;
    virtual qint64                 frameCount() const = 0;

    // 随机读: index 从 0 开始, count 为本次读取帧数.
    // 返回实际读取帧数 (0 = 无数据/越界), 文件尾不足时返回实际帧数.
    virtual qint64 readFrames(qint64 index, qint64 count,
                              QVector<RecordFrame> &out) = 0;

    virtual bool readNextFrame(RecordFrame &out) = 0;
    virtual bool seek(qint64 index) = 0;

    // 按 hh:mm:ss:ff 时间码定位 (取最近帧, 等距取较前一帧):
    // 早于首帧返回 0, 晚于末帧返回末帧; 无帧或失败返回 -1.
    virtual qint64 findFrameBySmpte(const SmpteTimecode &tc) = 0;

    // 兼容接口: 以时间戳(微秒)定位. 默认实现按标称帧率换算为 SMPTE 后委托
    // findFrameBySmpte; 子类可覆盖.
    virtual qint64 findFrameByTimecode(qint64 timestampUs) {
        if (timestampUs < 0) timestampUs = 0;
        // 调用方文件帧率未知时按 30 处理, 子类应覆盖以使用文件帧率
        return findFrameBySmpte(smpteFromTimestampUs(timestampUs, 30));
    }

    // ---- 预留读取接口 (随机定位 / 时间码查询) ----

    // 读取单帧; 返回 1 成功, 0 失败.
    virtual qint64 readFrame(qint64 index, RecordFrame &out) {
        QVector<RecordFrame> v;
        if (readFrames(index, 1, v) != 1) return 0;
        out = v.at(0);
        return 1;
    }

    // 查询某帧的时间码.
    virtual bool timecodeAt(qint64 index, SmpteTimecode &out) {
        RecordFrame f;
        if (readFrame(index, f) != 1) return false;
        out = f.smpte;
        return true;
    }

    // 第一个时间码 >= 目标 的帧 (下界); 无则 -1.
    virtual qint64 findFirstFrameAtOrAfter(const SmpteTimecode &tc) {
        const qint64 n = frameCount();
        const qint64 target = smpteToTotal(tc, meta().frameRate);
        for (qint64 i = 0; i < n; ++i) {
            SmpteTimecode t;
            if (timecodeAt(i, t) && smpteToTotal(t, meta().frameRate) >= target) return i;
        }
        return -1;
    }

    // 第一个时间码 == 目标 的帧 (重复时取首帧); 无则 -1.
    virtual qint64 firstFrameWithTimecode(const SmpteTimecode &tc) {
        const qint64 i = findFirstFrameAtOrAfter(tc);
        if (i < 0) return -1;
        SmpteTimecode t;
        if (!timecodeAt(i, t)) return -1;
        return smpteToTotal(t, meta().frameRate) == smpteToTotal(tc, meta().frameRate)
                   ? i : -1;
    }

    // 从指定时间码起连续读取 count 帧.
    virtual qint64 readFramesAtTimecode(const SmpteTimecode &tc, qint64 count,
                                        QVector<RecordFrame> &out) {
        out.clear();
        const qint64 i = findFirstFrameAtOrAfter(tc);
        if (i < 0) return 0;
        return readFrames(i, count, out);
    }
};

class IFileWriter {
public:
    virtual ~IFileWriter() = default;
    virtual bool create(const QString &path, const FileMeta &meta,
                        const QList<Endpoint> &endpoints) = 0;
    virtual bool finalize() = 0;
    virtual void close() = 0;
    virtual bool isOpen() const = 0;
};

class IFrameFileWriter : public IFileWriter {
public:
    virtual bool writeFrame(const RecordFrame &frame) = 0;
};

class IFrameFileFormat : public IFileFormat {
public:
    virtual IFrameFileReader *createReader() = 0;   // 只读格式可返回 nullptr
    virtual IFrameFileWriter *createWriter() = 0;
};

#endif // IFRAME_FILE_H

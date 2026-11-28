// FrameFileTypes.h — 文件格式抽象层数据模型 (冻结版 v2.0)
//
// 与具体容器实现无关: 端点 (Endpoint) / 帧 (RecordFrame) / 文件元信息 (FileMeta).
// 三种输入协议 (Art-Net / DMX512 / sACN) 共用同一套模型:
//   * Art-Net / sACN: 帧负载为原始协议包 (rawPackets), 无端点表;
//   * DMX512: 帧负载为 512 通道裸数据, 端点表记录 universe → COM 映射.
//
// 时间码只到 hh:mm:ss:ff, 不含微秒、不含日期 (不存在跨天).
// 文件头字段见 docs/文件格式抽象方案.md.
#ifndef FRAME_FILE_TYPES_H
#define FRAME_FILE_TYPES_H

#include <QtGlobal>
#include <QByteArray>
#include <QList>
#include <QMap>
#include <QString>
#include <QtMath>

// 文件协议类型 (与容器头 protocol 字段一致)
enum FrameProtocol : quint8 {
    FRAME_PROTO_ARTNET = 0,
    FRAME_PROTO_DMX512 = 1,
    FRAME_PROTO_SACN   = 2
};

// 帧标志位 (容器头 flags.bit0..2)
enum FrameFlags : quint8 {
    FRAME_FLAG_DATA_CHANGED = 0x01,  // bit0 本帧数据有变化
    FRAME_FLAG_HAS_RDM      = 0x02,  // bit1 含 RDM (本期不写)
    FRAME_FLAG_TC_LOST      = 0x04   // bit2 时间码丢失
};

// 数据块 dataType (与协议无关)
enum FrameBlockType : quint8 {
    FRAME_BLOCK_DMX    = 0,   // DMX512 通道裸数据
    FRAME_BLOCK_RDM    = 1,   // RDM 原始包 (本期不写)
    FRAME_BLOCK_ARTNET = 2,   // ArtDmx 原始包
    FRAME_BLOCK_SACN   = 3    // sACN E1.31 Data 原始包
};

// 容器头 flags
namespace FrameFileFlags {
constexpr quint8 kHasIndex          = 0x01;  // bit0 有帧偏移索引
constexpr quint8 kHasMedia          = 0x02;  // bit1 有媒体文件名
constexpr quint8 kHasExtHeader      = 0x04;  // bit2 有协议扩展头
constexpr quint8 kTimecodeHasFrames = 0x10;  // bit4 1=帧级 0=秒级
constexpr quint8 kDropFrame         = 0x20;  // bit5 丢帧时间码 (仅 2997/5994)
} // namespace FrameFileFlags

// 每帧显式 SMPTE 时间码 hh:mm:ss:ff
struct SmpteTimecode {
    quint8 hours     = 0;
    quint8 minutes   = 0;
    quint8 seconds   = 0;
    quint8 frames    = 0;
    bool   dropFrame = false;
    bool   valid     = false;
};

// ---- 帧率与时间码换算辅助 ----

// 标称帧率: 2997→30, 5994→60, 其余原值
inline int nominalFpsOf(quint16 frameRate) {
    if (frameRate == 2997) return 30;
    if (frameRate == 5994) return 60;
    if (frameRate == 2397) return 24;
    return frameRate > 0 ? int(frameRate) : 30;
}

// 归一化帧率: 29.97→30, 59.94→60, 23.976→24, 不留小数
inline quint16 normalizeFrameRate(quint16 frameRate) {
    if (frameRate == 2997 || frameRate == 2397 || frameRate == 5994
        || frameRate == 30 || frameRate == 60 || frameRate == 24) {
        return quint16(nominalFpsOf(frameRate));
    }
    return frameRate;
}

// 实际帧率: 统一取整数标称值 (帧率 29.97 四舍五入为 30, 不留小数)
inline double realFpsOf(quint16 frameRate) {
    return double(nominalFpsOf(frameRate));
}

// 时码 → 标称帧计数 (丢帧时按 29.97/59.94 规则扣除)
inline qint64 smpteToTotal(const SmpteTimecode &tc, quint16 frameRate) {
    const int nominal = nominalFpsOf(frameRate);
    const qint64 minutesOfDay = qint64(tc.hours) * 60 + tc.minutes;
    qint64 total = (qint64(tc.hours) * 3600 + qint64(tc.minutes) * 60
                    + tc.seconds) * nominal + tc.frames;
    if (tc.dropFrame) {
        if (frameRate == 2997) total -= 2 * (minutesOfDay - minutesOfDay / 10);
        else if (frameRate == 5994) total -= 4 * (minutesOfDay - minutesOfDay / 10);
    }
    return total < 0 ? 0 : total;
}

// 标称帧计数 → 时码 (按 ff 上限拆分; 不处理丢帧逆变换, 丢帧文件按标称标签存储)
inline SmpteTimecode smpteFromTotal(qint64 total, quint16 frameRate) {
    SmpteTimecode tc;
    const int nominal = nominalFpsOf(frameRate);
    if (total < 0) total = 0;
    tc.frames  = quint8(total % nominal);
    const qint64 secs = total / nominal;
    tc.seconds = quint8(secs % 60);
    tc.minutes = quint8((secs / 60) % 60);
    tc.hours   = quint8((secs / 3600) % 24);
    tc.valid   = true;
    return tc;
}

// 时间戳(微秒) → 时码 (按标称帧率量化)
inline SmpteTimecode smpteFromTimestampUs(qint64 timestampUs, quint16 frameRate) {
    const int nominal = nominalFpsOf(frameRate);
    const qint64 total = (timestampUs > 0)
                             ? qint64(double(timestampUs) * nominal / 1000000.0 + 0.5)
                             : 0;
    return smpteFromTotal(total, frameRate);
}

// 时码 → 时间戳(微秒), 与 smpteFromTimestampUs 互逆 (标称帧率口径)
inline qint64 timestampUsFromSmpte(const SmpteTimecode &tc, quint16 frameRate) {
    const int nominal = nominalFpsOf(frameRate);
    const qint64 total = smpteToTotal(tc, frameRate);
    return total * 1000000LL / (nominal > 0 ? nominal : 30);
}

// 端点: 一帧中承载某一路协议数据的最小单位.
// Art-Net / sACN 不写端点表, universe 仅用于 SDK 展示;
// DMX512 端点表只存 universe (Port-Address) + COM 名.
struct Endpoint {
    quint8  protocol = FRAME_PROTO_ARTNET;
    quint16 universe = 0;       // Art-Net Port-Address (1..32767) / DMX512 同义
    QString comPort;            // 仅 DMX512: 串口名, 如 "COM3" / "/dev/ttyUSB0"

    // 报给 SDK 的地址: 统一为 universe
    int address() const { return int(universe); }

    // 兼容旧接口: 返回 Art-Net 15 位 Port-Address (即 universe)
    quint16 artNetEncoded() const { return universe; }
};

// 一帧记录 (内存模型)
struct RecordFrame {
    quint32 frameIndex = 0;
    SmpteTimecode smpte;                 // 显式时间码; valid=false 时写入按 timestampUs 换算
    quint8  flags = 0;

    // 协议无关的便捷视图 (读写时与文件内数据块互转):
    //   DMX512: endpointData, key = 端点表下标
    //   Art-Net / sACN: rawPackets, 每个元素为一个完整原始协议包
    QMap<int, QByteArray> endpointData;
    QList<QByteArray>     rawPackets;

    // 兼容字段: 仅内存使用, 不落盘. v1 读取保留原值; v2 读取按 smpte 换算.
    qint64 timestampUs = 0;
};

// 文件头元信息
struct FileMeta {
    quint16 version          = 0x0201;
    quint8  protocol         = FRAME_PROTO_ARTNET;
    quint16 frameRate        = 30;
    quint8  timeCodeType     = 0;
    quint8  timeCodeFormat   = 0;
    quint8  flags            = 0;        // 容器头 flags
    quint16 endpointCount    = 0;
    quint32 endpointTableBytes = 0;
    quint32 totalFrames      = 0;
    quint64 createTimestampMs = 0;
    SmpteTimecode startTimecode;
    QString mediaFilePath;
    QString sourceName;      // sACN 扩展头
    QByteArray sourceCid;    // sACN CID (16B)
    // 派生字段 (不落盘): 由首末帧时码换算的总时长
    quint64 totalDurationUs  = 0;
};

// 格式能力声明
struct FileCapability {
    bool readable     = true;
    bool writable     = false;
    bool randomAccess = false;   // 支持 readFrames(index, count)
    bool seekable     = false;   // 支持 seek + readNextFrame
    bool streaming    = false;   // 支持边写边落盘
};

#endif // FRAME_FILE_TYPES_H

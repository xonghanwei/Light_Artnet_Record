// SyncTypes.h — 同步抽象层共用类型
#ifndef SYNC_TYPES_H
#define SYNC_TYPES_H

#include "../core/Common.h"
#include <QString>
#include <QStringList>
#include <QUrl>
#include <QMetaType>

// 前置声明 ISyncClock
class ISyncClock;

// ============ 时间码源类型 ============
enum class SyncClockType : quint8 {
    InternalTimer = 0,   // 内部 QTimer + QElapsedTimer
    VideoFile,            // 视频文件 PTS (FFmpeg video stream)
    AudioFile,            // 音频 PTS / LTC 解码 (FFmpeg audio stream)
    ArtNetTimeCode,       // ArtNet opcode 0x0D TimeCode 包 (Art-Net 3 SMPTE)
    MidiMTC,              // MIDI Time Code (quarter-frame or full-frame)
    TimecodeFile,         // .tc / .lts / .srt 等时间码文件 (按时间戳吐 SMPTE)
    Unknown,              // = 6 (保持既有编号不变)
    UdpTimeCode = 7,      // 约定 UDP 时间码 (JSON / LATCU / SysEx)
    ExternalTimecode = 8  // 外部组件通过信号-槽直接推送时间码
};

inline QString syncClockTypeToString(SyncClockType t) {
    switch(t) {
        case SyncClockType::InternalTimer:  return "Internal Timer";
        case SyncClockType::VideoFile:      return "Video File";
        case SyncClockType::AudioFile:      return "Audio File / LTC";
        case SyncClockType::ArtNetTimeCode: return "ArtNet TimeCode";
        case SyncClockType::MidiMTC:        return "MIDI Time Code";
        case SyncClockType::TimecodeFile:   return "Timecode File (.tc/.lts/.srt)";
        case SyncClockType::Unknown:        return "Unknown";
        case SyncClockType::UdpTimeCode:    return "UDP TimeCode (LATCU)";
        case SyncClockType::ExternalTimecode: return "External Push (signal/slot)";
    }
    return "Unknown";
}

inline SyncClockType syncClockTypeFromString(const QString &s) {
    QString l = s.toLower().trimmed();
    if (l == "internal" || l == "timer" || l == "internalclock")       return SyncClockType::InternalTimer;
    if (l == "video" || l == "videofile")                              return SyncClockType::VideoFile;
    if (l == "audio" || l == "audiofile" || l == "ltc")                return SyncClockType::AudioFile;
    if (l == "artnettc" || l == "artnettimecode" || l == "artnet_tc") return SyncClockType::ArtNetTimeCode;
    if (l == "mtc" || l == "midimt" || l == "midi")                    return SyncClockType::MidiMTC;
    if (l == "tcfile" || l == "timecodefile" || l == "tc" || l == "lts" || l == "srt")
                                                                       return SyncClockType::TimecodeFile;
    if (l == "udptc" || l == "udptimecode" || l == "latcu")            return SyncClockType::UdpTimeCode;
    if (l == "external" || l == "push" || l == "externaltc")           return SyncClockType::ExternalTimecode;
    return SyncClockType::Unknown;
}

// ============ 完整时间码帧 (信号-槽公共消息) ============
/**
 * @brief 时间码源与宿主之间的统一消息结构
 *
 * 对应 UDP JSON / SysEx 报文字段:
 *   role("host") / fps / timecode / material / materialIndex / ptsUs / wallMs / seq
 * 支持 Qt 直接连接、队列连接 (Q_DECLARE_METATYPE + qRegisterMetaType).
 */
struct TimecodeFrame {
    QString role;             // 来源标识, 如 "host"
    double  frameRate = 0.0;  // 29.970
    QString timecode;         // "00:06:51:15"
    QString material;         // 素材名 (UTF-8, 可空)
    int     materialIndex = -1;
    qint64  ptsUs = -1;       // 媒体时间 (微秒)
    qint64  wallMsEpoch = 0;  // 墙钟毫秒
    qint64  sequence = -1;    // 序号 (发送端递增, <0 表示未提供)
};
Q_DECLARE_METATYPE(TimecodeFrame)

// ============ 时钟配置参数 ============
struct SyncClockConfig {
    SyncClockType clockType = SyncClockType::InternalTimer;

    // 通用
    int frameRate = 30;                    // 期望帧率 (有些 clock 用, 有些忽略)
    bool loopOnEnd = false;                // VideoFile/TimecodeFile 到达末尾后循环

    // VideoFile / AudioFile / TimecodeFile
    QString mediaFilePath;                 // 视频/音频/时间码文件路径

    // ArtNet TimeCode
    quint16 artNetPort = 6454;             // ArtNet TimeCode 监听端口 (通常 6454 也可能有专门口)
    QString artNetBindAddress = "0.0.0.0";

    // UDP TimeCode (LATCU 约定协议, 组件专用)
    quint16 udpTimeCodePort = 6461;        // LATCU 监听端口
    QString udpBindAddress = "0.0.0.0";    // LATCU 绑定地址

    // MIDI MTC
    QString midiInputDeviceName;           // MIDI 输入设备名 (空=自动选第一个可用)
    int     midiInputDeviceIndex = -1;     // 或直接指定 index (-1=自动)
    quint8  midiInputChannel = 0;          // MTC quarter-frame channel (0-15), 0 常用

    // MIDI MTC 同步输出 (透传): 把收到的 MTC quarter-frame 原样转发到输出设备
    QString midiOutputDeviceName;          // MIDI 输出设备名 (空=不指定)
    int     midiOutputDeviceIndex = -1;    // MIDI 输出设备 index (-1=不指定)
    bool    midiThruOutput = false;        // true=勾选"同步输出", 开启转发

    // MIDI MTC 信号驱动启停: true=start 后无限等待首帧 (不超时),
    // 收到首帧后 >2s 无消息 → emit syncLost (信号中断)
    bool    midiWaitSignal = false;

    // TimecodeFile
    bool    timecodeFileHasRateHeader = true; // 文件首行是否含 FPS 头

    // 允许一定延迟等待同步源就绪 (毫秒). 0=不等待, <0=无限等待
    int     maxWaitForSyncMs = 5000;
};

#endif // SYNC_TYPES_H

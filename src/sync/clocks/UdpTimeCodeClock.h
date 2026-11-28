// UdpTimeCodeClock.h — 约定 UDP 时间码监听 (LATCU 协议)
//
// 组件专用时间码源之一 (另一个为 MIDI MTC), 不依赖音视频/FFmpeg。
//
// 支持两种报文 (同一端口, 按首字节自动识别):
//
// 1) JSON (推荐, 主机播放器时间码):
//    {
//      "role": "host", "fps": 29.970, "frameIndex": 12345,
//      "ptsUs": 411729, "timecode": "00:06:51:15",
//      "wallMs": 1732600000000, "seq": 12346,
//      "material": "片头_showcase.mp4", "materialIndex": 2
//    }
//    - timecode 优先作为权威时间; 缺省时依次回退 ptsUs / frameIndex
//    - seq 用于去重与乱序丢弃; material/materialIndex 变化时发 materialChanged
//
// 2) MIDI SysEx (0xF0 开头, UDP 承载, 可多条拼接):
//    MTC Full Frame   F0 7F <dev> 01 01 hh mm ss ff F7   (BCD; hh 高 2 位=帧率类型)
//    SyncPlayer 素材  F0 7D 00 53 50 ver len idxHi idxLo <name...> F7
//
// 3) LATCU 二进制 (小端, 固定 16 字节, 兼容旧发送端):
//    偏移 0..7  : char[8] magic = "LATCU001"
//    偏移 8..15 : int64  时间码微秒 tcUs (>=0, 上限 100 小时)
//
// 默认端口 6461; 收到合法包即换算为帧号并 emit frameTick.
#ifndef UDP_TIMECODE_CLOCK_H
#define UDP_TIMECODE_CLOCK_H

#include "../ISyncClock.h"
#include <QUdpSocket>
#include <QTimer>
#include <QElapsedTimer>
#include <atomic>

class UdpTimeCodeClock : public ISyncClock {
    Q_OBJECT
public:
    static constexpr quint16 DEFAULT_PORT = 6461;
    static constexpr int     PACKET_SIZE  = 16;
    static constexpr qint64  MAX_US       = 360000000000LL;  // 100 小时

    explicit UdpTimeCodeClock(QObject *parent = nullptr);
    ~UdpTimeCodeClock() override;

    SyncClockType clockType() const override { return SyncClockType::UdpTimeCode; }
    QString clockName() const override { return "UDP TimeCode (LATCU)"; }

    bool start(const SyncClockConfig &config) override;
    void stop() override;
    bool isRunning() const override { return m_running.load(); }

    qint64 currentTimestampUs() const override { return m_lastTsUs.load(); }
    int frameRate() const override { return m_frameRate; }

    /** 解析 LATCU 包; 成功写入 tcUs 并返回 true */
    static bool parsePacket(const QByteArray &data, qint64 &tcUs);

    /** JSON 时间码报文 */
    struct JsonPacket {
        bool    valid = false;
        double  fps = 0.0;
        qint64  frameIndex = -1;
        qint64  ptsUs = -1;
        qint64  wallMs = 0;
        qint64  seq = -1;
        QString role;            // "host" 等来源标识
        QString timecode;        // "HH:MM:SS:FF"
        QString material;        // 素材名 (可为空)
        int     materialIndex = -1;
    };
    /** 解析 JSON 包; 合法返回 true */
    static bool parseJsonPacket(const QByteArray &data, JsonPacket &out);

    /** MIDI SysEx 报文 (UDP 承载, 0xF0 开头, 可含多条) */
    struct SysExPacket {
        bool    valid = false;
        bool    hasTimecode = false;
        qint64  tsUs = -1;
        qint64  frameIndex = -1;
        int     fps = 0;
        QString timecodeText;    // "HH:MM:SS:FF" (由 BCD 还原)
        QString material;
        int     materialIndex = -1;
    };
    /**
     * 解析 SysEx:
     *   MTC Full Frame  F0 7F <dev> 01 01 hh mm ss ff F7  (BCD, hh 高 2 位为帧率类型)
     *   SyncPlayer 素材 F0 7D 00 'S' 'P' ver len idxHi idxLo <name...> F7
     */
    static bool parseSysExPacket(const QByteArray &data, SysExPacket &out);
    /** 最近一次报文中的素材信息 (materialChanged 信号由 ISyncClock 提供) */
    QString lastMaterial() const { return m_material; }
    int     lastMaterialIndex() const { return m_materialIndex; }
    QString materialName() const override { return m_material; }
    int     materialIndex() const override { return m_materialIndex; }

private slots:
    void onReadyRead();
    void onTimeout();

private:
    void updateMaterial(const QString &material, int index);

private:
    QUdpSocket *m_socket = nullptr;
    QTimer     *m_timeoutTimer = nullptr;

    std::atomic<bool>  m_running{false};
    std::atomic<qint64> m_lastTsUs{-1};
    std::atomic<bool>  m_hasReceived{false};
    int m_frameRate = 30;
    QElapsedTimer m_lastReceive;

    // JSON 报文状态
    qint64  m_lastSeq = -1;
    QString m_material;
    int     m_materialIndex = -1;
};

#endif // UDP_TIMECODE_CLOCK_H

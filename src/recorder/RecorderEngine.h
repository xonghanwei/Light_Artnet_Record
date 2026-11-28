// RecorderEngine.h - 录制引擎核心
#ifndef RECORDER_ENGINE_H
#define RECORDER_ENGINE_H

#include "../core/Common.h"
#include "../fileformat/IFrameFile.h"
#include "../network/ArtNetReceiver.h"
#ifdef ARTNET_WITH_FFMPEG
#include "../media/FFmpegDecoder.h"
#endif
#include "../output/OutputManager.h"
#include "../sync/ISyncClock.h"
#include "../sync/SyncClockFactory.h"
#include <QObject>
#include <QMap>
#include <QList>
#include <QTimer>
#include <QThread>
#include <QMutex>
#include <QQueue>
#include <QWaitCondition>
#include <QElapsedTimer>

class RecorderEngine : public QObject {
    Q_OBJECT
public:
    enum class SyncSource {
        InternalClock,   // 内部时钟 (→ SyncClockType::InternalTimer)
        ArtNetTimeCode,  // ArtNet opcode 0x0D (→ SyncClockType::ArtNetTimeCode)
        MidiMTC,         // MIDI Time Code (→ SyncClockType::MidiMTC)
        TimecodeFile,    // .tc/.lts 文件 (→ SyncClockType::TimecodeFile)
        VideoFile,       // 视频文件 PTS (FFmpeg) (→ SyncClockType::VideoFile, 需 ARTNET_WITH_FFMPEG)
        AudioFile        // 音频文件 LTC (→ SyncClockType::AudioFile, 需 ARTNET_WITH_FFMPEG)
    };
    
    static SyncClockType syncSourceToClockType(SyncSource src) {
        switch (src) {
            case SyncSource::InternalClock:  return SyncClockType::InternalTimer;
            case SyncSource::ArtNetTimeCode: return SyncClockType::ArtNetTimeCode;
            case SyncSource::MidiMTC:        return SyncClockType::MidiMTC;
            case SyncSource::TimecodeFile:   return SyncClockType::TimecodeFile;
            case SyncSource::VideoFile:      return SyncClockType::VideoFile;
            case SyncSource::AudioFile:      return SyncClockType::AudioFile;
        }
        return SyncClockType::InternalTimer;
    }
    
    static QString syncSourceToString(SyncSource src) {
        switch (src) {
            case SyncSource::InternalClock:  return "Internal Clock";
            case SyncSource::ArtNetTimeCode: return "ArtNet TimeCode";
            case SyncSource::MidiMTC:        return "MIDI Time Code";
            case SyncSource::TimecodeFile:   return "Timecode File";
            case SyncSource::VideoFile:      return "Video File";
            case SyncSource::AudioFile:      return "Audio File";
        }
        return "Unknown";
    }
    
    struct Config {
        QString outputFilePath;        // 输出文件路径
        SyncSource syncSource = SyncSource::InternalClock;
        QString mediaFilePath;         // 媒体文件路径 (video/audio模式需要)
        QList<quint16> universes;      // 要录制的 Universe 列表 (encoded)
        int frameRate = 30;            // 目标帧率
        qint64 maxDurationUs = 0;      // 最大录制时长(微秒), 0=不限
        quint16 artNetPort = ArtNet::DEFAULT_PORT;
        // === 时钟参数透传 (UI 时间码源页配置 → 内部 ISyncClock/接收器) ===
        QString artNetBindAddress = "0.0.0.0";         // 接收器/时码时钟绑定地址
        bool    loopOnEnd = false;                     // 媒体/时码文件播完循环
        QString midiInputDeviceName;                   // MIDI MTC: 输入设备名 (空=自动)
        int     midiInputDeviceIndex = -1;             // MIDI MTC: 输入设备索引 (-1=不指定)
        quint8  midiInputChannel = 0;                  // MIDI MTC: 通道 (0=全通道)
        QString midiOutputDeviceName;                  // MIDI MTC: 同步输出端口名 (空=不指定)
        int     midiOutputDeviceIndex = -1;            // MIDI MTC: 同步输出端口索引 (-1=不指定)
        bool    midiThruEnabled = false;               // MIDI MTC: 收到的 MTC 原样转发到输出端口
        bool    midiWaitSignal = false;                // MIDI MTC: 信号驱动 (启动=等待, 首帧=开录, 中断>2s=自动停止)
        bool    timecodeFileHasRateHeader = true;      // 时码文件首行是否含帧率
        // === 外部主时钟 (音视频播放器驱动: 播放器给时间码, 引擎不再自建时钟) ===
        // 所有权归调用方 (建议 parent 设为引擎); 引擎只 start/stop, 不 delete
        ISyncClock *externalClock = nullptr;
        int previewIntervalMs = 1000; // 状态预览间隔
        bool verbose = false;
        
        // === 输出/转发配置 ===
        QList<OutputTargetConfig> outputTargets; // 同时转发到的目标 (可空)
        bool enablePassthrough = false;  // 录制同时开启转发

        // === 外部输入源 (UI 录制统一路径: 仪表盘"输入源"卡选定任意源, 含 Art-Net) ===
        // true=不启动内置 ArtNet 接收器 (内置接收器仅 CLI/生产路径), 数据由 UI 经
        // injectExternalInputFrame() 从"输入数据"页已启动的 IProtocolSource 注入;
        // 默认 false, 内置路径行为完全不变; 外部模式带首帧门控 (首帧到达才开录)
        bool useExternalInput = false;
    };
    
    explicit RecorderEngine(QObject *parent = nullptr);
    ~RecorderEngine();
    
    /**
     * @brief 开始录制
     * @param config 录制配置
     * @return 成功返回true
     *
     * 录制一录到底, 不支持暂停, 只能开始或停止。
     */
    bool start(const Config &config);
    
    /**
     * @brief 停止录制
     *
     * 录制一录到底, 不支持暂停, 只能开始或停止。
     */
    void stop();
    
    /**
     * @brief 当前状态
     */
    RecordState state() const { return m_state; }
    
    /**
     * @brief 已录制帧数
     */
    qint64 recordedFrames() const { return m_recordedFrames; }
    
    /**
     * @brief 当前录制时长 (微秒)
     */
    qint64 currentDurationUs() const;
    
    /**
     * @brief 当前时间码
     */
    TimeCode currentTimeCode() const;
    
    /**
     * @brief 帧率
     */
    int frameRate() const { return m_config.frameRate; }
    /** 已转发的输出包数 (未开启转发时为 0) */
    quint64 forwardedPackets() const { return m_outputManager ? m_outputManager->totalPacketsSent() : 0; }

    /**
     * @brief 黑场 (blank): 向全部已启动的转发目标发送一帧 512 通道全 0
     *
     * 转发未启动时为空操作。
     */
    void blackoutOutputs();

    /**
     * @brief 外部输入帧注入 (Config::useExternalInput=true 时生效)
     *
     * 与内置 ArtNet 接收器同路径: 更新 Universe 缓存, 由每个时钟节拍采样写入。
     * 首帧门控: 因外部输入进入的 WaitingSync (非 MIDI) → 首个数据帧视为同步达成,
     * 开文件并进入 Recording (首帧前不写); MIDI 的 WaitingSync 由时码时钟驱动,
     * 数据帧不触发开录 (等的是外部时码, 不是数据帧)。
     * Idle/Stopped 状态调用被忽略; useExternalInput=false 时同样忽略 (内置路径行为完全不变)。
     */
    void injectExternalInputFrame(quint16 universe, const QByteArray &dmxData);
    
public slots:
    /**
     * @brief 注入 MTC quarter-frame (仅 MidiMTC 模式有效, 其他模式忽略)
     * @param nibble MTC quarter-frame nibble (0-7, 高 4bit 是内容, 低 4bit 是索引)
     */
    void injectMidiMtcQuarterFrame(quint8 nibble);
    
signals:
    void stateChanged(RecordState newState);
    void frameRecorded(qint64 frameIndex, qint64 timestampUs);
    void recordingFinished(qint64 totalFrames, qint64 totalDurationUs);
    void errorOccurred(const QString &error);
    void statusUpdate(const QString &status);
    // UI 联动: 引擎内部时钟节拍与收到的 DMX 帧透传给仪表盘,
    // 录制时无需再单独启动"时间码源"页的时钟/接收器
    void clockTick(qint64 frameIndex, qint64 timestampUs);
    void dmxFrameCaptured(const ArtNetDmxFrame &frame);
    
private slots:
    void onDmxFrameReceived(const ArtNetDmxFrame &frame);
    void onPreviewTick();
    void onSyncFrameTick(qint64 frameIndex, qint64 timestampUs);
    void onSyncClockFinished();
    void onSyncClockLost();      // MIDI 信号驱动模式: 信号中断 → 自动停止录制
    
private:
    void setState(RecordState state);
    void recordingLoop();
    
    // 资源清理 (停止时释放所有子组件)
    void cleanup();
    
    // 创建并打开 v2 容器写入器 (帧率取 m_config.frameRate; 信号驱动模式延后到首帧)
    bool openWriter();

    // 写线程: 接收线程只入队, 独立线程顺序落盘; 队列满丢新帧并限频告警
    void startWriterThread();
    void stopWriterThread();
    void writerLoop();
    bool enqueueFrame(const RecordFrame &frame);
    bool frameLevelTimecode() const;

    // 获取当前时间戳 (微秒) — 委托给 ISyncClock
    qint64 getCurrentTimestampUs();
    
    // 把 RecorderEngine::Config 转换成 SyncClockConfig
    SyncClockConfig buildSyncClockConfig() const;
    
    // 目标帧序号 → 目标时间戳 (保留给需要的场景)
    qint64 frameIndexToUs(qint64 frameIndex) const;
    
    // 检测 DMX 数据是否有变化
    bool dmxDataChanged(quint16 universe) const;
    
    // 检查录制停止条件
    bool shouldStop();
    
    // 把当前帧写入 ArtRecWriter (公共逻辑, frameTick 和其他路径共用)
    void writeCurrentFrame(qint64 frameIndex, qint64 timestampUs);
    
    Config m_config;
    RecordState m_state = RecordState::Idle;
    
    // Sync 层 (统一时间基准, 替代 QDateTime::currentMSecsSinceEpoch + FFmpegDecoder PTS)
    ISyncClock *m_syncClock = nullptr;
    
    // DMX 数据缓存 (key=encoded universe)
    QMap<quint16, QByteArray> m_universeCache;
    // 上一帧的数据快照 (用于变化检测)
    QMap<quint16, QByteArray> m_prevUniverseSnapshot;
    QMutex m_cacheMutex;
    
    // 组件
    IFrameFileWriter *m_writer = nullptr;
    ArtNetReceiver *m_receiver = nullptr;

    // 独立写线程 + 有界队列
    QThread *m_writerThread = nullptr;
    mutable QMutex m_queueMutex;
    QWaitCondition m_queueCond;
    QQueue<RecordFrame> m_writeQueue;
    bool m_writerStop = false;
    qint64 m_lastDropWarnMs = 0;
    static constexpr int kWriteQueueCapacity = 1024;
#ifdef ARTNET_WITH_FFMPEG
    FFmpegDecoder *m_decoder = nullptr;  // 仅 VideoFile/AudioFile 回退时创建
#endif
    OutputManager *m_outputManager = nullptr;  // 输出转发管理 (可选)
    QTimer *m_previewTimer = nullptr;
    
    // 统计
    qint64 m_recordedFrames = 0;
    qint64 m_lastFrameIndex = -1;
    TimeCode m_lastTimeCode;
    // 外部输入首帧门控: true=当前 WaitingSync 是在等外部数据首帧
    // (区别于 MIDI 信号驱动的 WaitingSync——那个等的是时码时钟, 由 frameTick 开录)
    bool m_waitExternalFrame = false;
};

#endif // RECORDER_ENGINE_H

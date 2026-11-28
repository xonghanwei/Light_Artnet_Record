// RecorderEngine.cpp — 录制引擎核心 (v1.3: 接入 ISyncClock 统一时间基准)
#include "RecorderEngine.h"
#include "../core/Logger.h"
#include "../fileformat/FileFormatFactory.h"
#include "../sync/clocks/MidiMTCClock.h"
#include <QDateTime>
#include <QtMath>
#include <cmath>
#include <cstring>

namespace {

// 由 universe(Port-Address) + 512 通道数据构造完整 ArtDmx 包 (ProtVer 14, 531B)
QByteArray buildArtDmx(quint16 universe, const QByteArray &dmx) {
    QByteArray pkt(19 + 512, '\0');
    std::memcpy(pkt.data(), "Art-Net\0", 8);
    pkt[8]  = 0x00; pkt[9] = 0x50;          // OpCode 0x5000
    pkt[10] = 0x00; pkt[11] = 0x0E;         // ProtVer 14
    pkt[12] = 0x00;                          // Sequence (写入时替换)
    pkt[13] = 0x00;                          // Physical
    pkt[14] = char(universe & 0xFF);         // SubUni
    pkt[15] = char((universe >> 8) & 0x7F);  // Net
    pkt[16] = 0x02; pkt[17] = 0x00;         // Length 512 (大端)
    pkt[18] = 0x00;                          // Start Code
    const int n = qMin(dmx.size(), 512);
    if (n > 0) std::memcpy(pkt.data() + 19, dmx.constData(), n);
    return pkt;
}

} // namespace

RecorderEngine::RecorderEngine(QObject *parent)
    : QObject(parent) {
}

RecorderEngine::~RecorderEngine() {
    stop();
}

// ============================================================
// Config → SyncClockConfig 转换
// ============================================================

SyncClockConfig RecorderEngine::buildSyncClockConfig() const {
    SyncClockConfig cfg;
    cfg.clockType = syncSourceToClockType(m_config.syncSource);
    cfg.frameRate = m_config.frameRate;
    cfg.mediaFilePath = m_config.mediaFilePath;
    cfg.loopOnEnd = m_config.loopOnEnd;
    cfg.midiInputDeviceName = m_config.midiInputDeviceName;
    cfg.midiInputDeviceIndex = m_config.midiInputDeviceIndex;
    cfg.midiInputChannel = m_config.midiInputChannel;
    cfg.midiOutputDeviceName = m_config.midiOutputDeviceName;
    cfg.midiOutputDeviceIndex = m_config.midiOutputDeviceIndex;
    cfg.midiThruOutput = m_config.midiThruEnabled;
    cfg.midiWaitSignal = m_config.midiWaitSignal;
    cfg.timecodeFileHasRateHeader = m_config.timecodeFileHasRateHeader;

    switch (m_config.syncSource) {
        case SyncSource::InternalClock:
            // 无额外参数
            break;
        case SyncSource::ArtNetTimeCode:
            cfg.artNetPort = m_config.artNetPort;
            cfg.artNetBindAddress = m_config.artNetBindAddress;
            break;
        case SyncSource::TimecodeFile:
            break;
        case SyncSource::MidiMTC:
            break;
        case SyncSource::VideoFile:
        case SyncSource::AudioFile:
            // mediaFilePath 已设置
            break;
    }
    return cfg;
}

// ============================================================
// start — 接入 SyncClockFactory
// ============================================================

bool RecorderEngine::start(const Config &config) {
    if (m_state == RecordState::Recording) {
        LOG_ERROR("已经在录制中");
        return false;
    }
    
    m_config = config;
    
    LOG_INFO(QString("启动录制器:"));
    LOG_INFO(QString("  输出文件: %1").arg(config.outputFilePath));
    LOG_INFO(QString("  同步源: %1").arg(syncSourceToString(config.syncSource)));
    if (!config.mediaFilePath.isEmpty()) {
        LOG_INFO(QString("  媒体文件: %1").arg(config.mediaFilePath));
    }
    LOG_INFO(QString("  目标帧: %1 fps").arg(config.frameRate));
    LOG_INFO(QString("  Universe: %1").arg([&]{
        QStringList list;
        for (auto u : config.universes) {
            list.append(QString("0x%1").arg(u, 0, 16));
        }
        return list.join(", ");
    }()));
    
    // 1. 创建 ISyncClock — 统一时间基准 (外部主时钟优先, 如播放器驱动)
    SyncClockConfig syncCfg = buildSyncClockConfig();
    if (config.externalClock) {
        m_syncClock = config.externalClock;
    } else {
        m_syncClock = SyncClockFactory::instance().create(syncCfg.clockType);
    }

    if (!m_syncClock) {
        // 工厂返回 nullptr — 可能是 VideoFile/AudioFile 没 FFmpeg 支持
        LOG_ERROR(QString("SyncClockFactory 无法创建时钟类型: %1")
            .arg(syncClockTypeToString(syncCfg.clockType)));
        emit errorOccurred(QString("无法创建同步时钟: %1")
            .arg(syncSourceToString(config.syncSource)));
        return false;
    }

    // 如果 SyncClock 支持外部提供的媒体路径 (VideoFile/AudioFile/TimecodeFile),
    // 且 Config.mediaFilePath 有值, 用它覆盖
    if (!config.mediaFilePath.isEmpty()) {
        syncCfg.mediaFilePath = config.mediaFilePath;
    }

    // 2. 启动时钟
    if (!m_syncClock->start(syncCfg)) {
        LOG_ERROR("同步时钟启动失败");
        emit errorOccurred(QString("同步时钟启动失败: %1")
            .arg(syncSourceToString(config.syncSource)));
        if (m_syncClock != config.externalClock) delete m_syncClock;
        m_syncClock = nullptr;
        return false;
    }

    // 连接时钟信号 → 驱动录制
    connect(m_syncClock, &ISyncClock::frameTick,
            this, &RecorderEngine::onSyncFrameTick);
    connect(m_syncClock, &ISyncClock::clockFinished,
            this, &RecorderEngine::onSyncClockFinished);
    connect(m_syncClock, &ISyncClock::errorOccurred,
            this, [this](const QString &err) {
                LOG_ERROR(QString("SyncClock error: %1").arg(err));
                emit errorOccurred(err);
            });
    // MIDI 信号驱动模式: 时钟检测到 MTC 信号中断 (>2s) → 自动停止录制
    if (auto *mtc = dynamic_cast<MidiMTCClock*>(m_syncClock)) {
        connect(mtc, &MidiMTCClock::syncLost,
                this, &RecorderEngine::onSyncClockLost);
    }

    LOG_INFO(QString("同步时钟已启动: %1 @ %2 fps")
        .arg(m_syncClock->clockName()).arg(m_syncClock->frameRate()));

    // 3. 启动 ArtNet 接收器 (默认输入路径; useExternalInput=true 时不启动,
    //    数据来自"输入数据"页的 IProtocolSource, 由 UI 经 injectExternalInputFrame 注入)
    // 注意: ArtNetTimeCodeClock 也会 bind artNetPort (收 opcode 0x0D),
    // 如果它已经占用了这个端口, ArtNetReceiver 改用 artNetPort + 1
    // (DMX 实际仍发到 artNetPort, 这在 ArtNet 协议层处理; 测试场景里两边 bind 同一端口会失败)
    if (config.useExternalInput) {
        LOG_INFO("外部输入源模式: 不启动内置 ArtNet 接收器");
    } else {
        m_receiver = new ArtNetReceiver(this);
        connect(m_receiver, &ArtNetReceiver::dmxFrameReceived,
                this, &RecorderEngine::onDmxFrameReceived);

        m_receiver->setFilterUniverses(config.universes);

        quint16 receiverPort = config.artNetPort;
        if (config.syncSource == SyncSource::ArtNetTimeCode) {
            // ArtNetTimeCodeClock 先占用了 artNetPort, 让 Receiver 用 artNetPort + 1
            receiverPort = config.artNetPort + 1;
        }

        if (!m_receiver->start(receiverPort)) {
            QString errDetail = m_receiver->lastError();
            LOG_ERROR(QString("ArtNet 接收器启动失败: %1").arg(errDetail));
            emit errorOccurred(errDetail);
            cleanup();
            return false;
        }
    }
    
    // 4. 初始化 ArtRecWriter — MIDI 信号驱动模式延后到时码首帧到达再开文件
    //    (文件头帧率用检测值, 首帧前无法得知实际帧率);
    //    外部输入模式同样延后到数据首帧到达 (首帧门控, openWriter 由
    //    injectExternalInputFrame 触发, 首帧前不写)
    const bool deferWriter = (config.syncSource == SyncSource::MidiMTC
                              && config.midiWaitSignal);
    if (!deferWriter && !config.useExternalInput) {
        if (!openWriter()) {
            cleanup();
            return false;
        }
    }
    
    // 5. 初始化 OutputManager (如果配置了)
    if (config.enablePassthrough && !config.outputTargets.isEmpty()) {
        m_outputManager = new OutputManager(this);
        for (const auto &targetCfg : config.outputTargets) {
            m_outputManager->addTarget(targetCfg);
        }
        if (!m_outputManager->start()) {
            LOG_WARN("OutputManager 启动失败 (不影响录制, 但转发不可用)");
            delete m_outputManager;
            m_outputManager = nullptr;
        } else {
            LOG_INFO(QString("OutputManager 已启动, %1 个目标活跃")
                .arg(m_outputManager->enabledTargetCount()));
        }
    }
    
    // 6. 重置状态
    m_recordedFrames = 0;
    m_lastFrameIndex = -1;
    m_universeCache.clear();
    m_prevUniverseSnapshot.clear();
    
    // 7. 预览定时器 — 现在只做状态输出和 shouldStop 检查
    m_previewTimer = new QTimer(this);
    m_previewTimer->setInterval(config.previewIntervalMs);
    connect(m_previewTimer, &QTimer::timeout,
            this, &RecorderEngine::onPreviewTick);
    m_previewTimer->start();
    
    // 8. 进入录制状态 (MIDI 信号驱动: 先等待 MTC, 时码首帧到达才开录;
    //    外部输入源模式: 先等待数据首帧, 注入首帧到达才开录)
    if (deferWriter) {
        setState(RecordState::WaitingSync);
        LOG_INFO("等待 MTC 信号 (到达自动开录, 中断 >2s 自动停止)");
    } else if (config.useExternalInput) {
        m_waitExternalFrame = true;
        setState(RecordState::WaitingSync);
        LOG_INFO("外部输入源模式: 等待数据首帧 (到达自动开录)");
    } else {
        setState(RecordState::Recording);
        LOG_INFO(QString("录制已开始 (时钟=%1, 起始时间: %2)")
            .arg(m_syncClock->clockName())
            .arg(QDateTime::currentDateTime().toString("hh:mm:ss.zzz")));
    }
    
    return true;
}

// ============================================================
// openWriter — 创建并打开 ArtRecWriter (帧率取 m_config.frameRate)
// ============================================================

bool RecorderEngine::openWriter() {
    IFrameFileFormat *fmt = FileFormatFactory::instance().createByFormatId(QStringLiteral("artnet"));
    m_writer = fmt ? fmt->createWriter() : nullptr;
    delete fmt;
    if (!m_writer) {
        LOG_ERROR("无法创建 Art-Net 文件写入器");
        emit errorOccurred("无法创建录制写入器");
        return false;
    }

    FileMeta meta;
    meta.protocol      = FRAME_PROTO_ARTNET;
    meta.frameRate     = normalizeFrameRate(quint16(m_config.frameRate));  // 29.97→30
    const int normFps  = nominalFpsOf(meta.frameRate);
    meta.timeCodeType  = quint8([&]{
        switch(m_syncClock ? m_syncClock->clockType() : SyncClockType::InternalTimer) {
            case SyncClockType::InternalTimer:  return 0;
            case SyncClockType::ArtNetTimeCode: return 1;
            case SyncClockType::VideoFile:      return 2;
            case SyncClockType::AudioFile:      return 3;
            case SyncClockType::MidiMTC:        return 4;
            case SyncClockType::TimecodeFile:   return 5;
            default: return 0;
        }
    }());
    meta.timeCodeFormat = quint8([&]{
        switch (normFps) {
            case 24:   return 0;
            case 25:   return 1;
            case 30:   return 3;
            case 60:   return 5;
            default:   return 3;
        }
    }());
    meta.createTimestampMs = quint64(QDateTime::currentMSecsSinceEpoch());
    meta.mediaFilePath     = m_config.mediaFilePath;
    meta.flags = FrameFileFlags::kTimecodeHasFrames;   // 内部/外部时间码统一按 SMPTE 帧级记录

    // Art-Net v2 容器不写端点表
    if (!m_writer->create(m_config.outputFilePath, meta, {})) {
        LOG_ERROR("录制文件创建失败");
        emit errorOccurred("录制文件创建失败");
        delete m_writer;
        m_writer = nullptr;
        return false;
    }
    startWriterThread();
    return true;
}

bool RecorderEngine::frameLevelTimecode() const {
    switch (m_config.syncSource) {
        case SyncSource::ArtNetTimeCode:
        case SyncSource::MidiMTC:
        case SyncSource::TimecodeFile:
        case SyncSource::VideoFile:
        case SyncSource::AudioFile:
            return true;
        case SyncSource::InternalClock:
        default:
            return false;
    }
}

void RecorderEngine::startWriterThread() {
    stopWriterThread();
    {
        QMutexLocker locker(&m_queueMutex);
        m_writerStop = false;
        m_writeQueue.clear();
    }
    m_writerThread = QThread::create([this] { writerLoop(); });
    m_writerThread->start();
}

void RecorderEngine::writerLoop() {
    for (;;) {
        RecordFrame frame;
        bool have = false;
        {
            QMutexLocker locker(&m_queueMutex);
            while (!m_writerStop && m_writeQueue.isEmpty())
                m_queueCond.wait(&m_queueMutex);
            if (!m_writeQueue.isEmpty()) {
                frame = m_writeQueue.dequeue();
                have = true;
            } else if (m_writerStop) {
                break;
            }
        }
        if (have && m_writer && !m_writer->writeFrame(frame))
            LOG_WARN(QStringLiteral("写入第 %1 帧失败").arg(frame.frameIndex));
    }
}

void RecorderEngine::stopWriterThread() {
    if (!m_writerThread) return;
    {
        QMutexLocker locker(&m_queueMutex);
        m_writerStop = true;
        m_queueCond.wakeAll();
    }
    m_writerThread->wait();
    delete m_writerThread;
    m_writerThread = nullptr;
    QMutexLocker locker(&m_queueMutex);
    m_writeQueue.clear();
}

bool RecorderEngine::enqueueFrame(const RecordFrame &frame) {
    QMutexLocker locker(&m_queueMutex);
    if (m_writeQueue.size() >= kWriteQueueCapacity) {
        const qint64 now = QDateTime::currentMSecsSinceEpoch();
        if (now - m_lastDropWarnMs > 1000) {
            m_lastDropWarnMs = now;
            LOG_WARN(QStringLiteral("写入队列已满 (%1), 丢弃新帧")
                         .arg(kWriteQueueCapacity));
        }
        return false;
    }
    m_writeQueue.enqueue(frame);
    m_queueCond.wakeOne();
    return true;
}

// ============================================================
// stop / cleanup
// ============================================================

void RecorderEngine::stop() {
    if (m_state == RecordState::Idle || m_state == RecordState::Stopped) return;
    
    qint64 totalDurationUs = currentDurationUs();
    qint64 totalFrames = m_recordedFrames;
    
    stopWriterThread();   // 排空写队列, 保证 finalize 前所有帧已落盘
    if (m_writer && m_writer->isOpen()) {
        m_writer->finalize();
    }
    
    LOG_INFO(QString("录制已停止: %1 帧, %2 ms (时钟=%3)")
        .arg(totalFrames)
        .arg(totalDurationUs / 1000)
        .arg(m_syncClock ? m_syncClock->clockName() : "null"));
    
    cleanup();
    
    setState(RecordState::Stopped);
    emit recordingFinished(totalFrames, totalDurationUs);
}

void RecorderEngine::blackoutOutputs() {
    if (m_outputManager) m_outputManager->blackout();
}

void RecorderEngine::cleanup() {
    if (m_syncClock) {
        m_syncClock->stop();
        if (m_syncClock != m_config.externalClock) delete m_syncClock;
        m_syncClock = nullptr;
    }
    
    if (m_outputManager) {
        m_outputManager->stop();
        delete m_outputManager;
        m_outputManager = nullptr;
    }
    
    if (m_previewTimer) {
        m_previewTimer->stop();
        delete m_previewTimer;
        m_previewTimer = nullptr;
    }
    
    if (m_receiver) {
        m_receiver->stop();
        delete m_receiver;
        m_receiver = nullptr;
    }
    
    stopWriterThread();
    if (m_writer) {
        m_writer->close();
        delete m_writer;
        m_writer = nullptr;
    }

    m_waitExternalFrame = false;
    
#ifdef ARTNET_WITH_FFMPEG
    if (m_decoder) {
        m_decoder->close();
        delete m_decoder;
        m_decoder = nullptr;
    }
#endif
    
    m_universeCache.clear();
    m_prevUniverseSnapshot.clear();
    m_state = RecordState::Idle;
}

void RecorderEngine::injectMidiMtcQuarterFrame(quint8 nibble) {
    if (!m_syncClock) return;
    auto *mtc = dynamic_cast<MidiMTCClock*>(m_syncClock);
    if (mtc) {
        mtc->onMtcQuarterFrame(nibble);
    }
}

void RecorderEngine::setState(RecordState state) {
    m_state = state;
    emit stateChanged(state);
}

// ============================================================
// 时间查询 — 全部委托给 ISyncClock
// ============================================================

qint64 RecorderEngine::currentDurationUs() const {
    if (!m_syncClock) return 0;
    qint64 ts = m_syncClock->currentTimestampUs();
    return qMax(0LL, ts);
}

TimeCode RecorderEngine::currentTimeCode() const {
    if (!m_syncClock) return TimeCode();
    return m_syncClock->currentTimeCode();
}

qint64 RecorderEngine::getCurrentTimestampUs() {
    if (!m_syncClock) return -1;
    return m_syncClock->currentTimestampUs();
}

// ============================================================
// ISyncClock frameTick → 写帧
// ============================================================

void RecorderEngine::onSyncFrameTick(qint64 frameIndex, qint64 timestampUs) {
    // UI 显示透传 (含等待同步阶段, 时间戳有效才发)
    if (timestampUs >= 0) emit clockTick(frameIndex, timestampUs);

    // MIDI 信号驱动: 时码首帧到达 → 采用检测到的实际帧率开文件, 进入录制
    // (外部输入首帧门控的 WaitingSync 不在此开录: 等的是数据帧, 由
    //  injectExternalInputFrame 触发, 时钟节拍只透传显示)
    if (m_state == RecordState::WaitingSync && !m_waitExternalFrame) {
        const int detected = m_syncClock ? m_syncClock->frameRate() : 0;
        if (detected > 0) m_config.frameRate = detected;
        if (!openWriter()) { stop(); return; }
        setState(RecordState::Recording);
        LOG_INFO(QString("MTC 信号到达, 自动开始录制 (检测帧率=%1 fps)")
                     .arg(m_config.frameRate));
    }

    if (m_state != RecordState::Recording) return;
    if (!m_writer || !m_writer->isOpen()) return;

    // 时间戳异常 — 跳过 (某些时钟可能 emit ts=-1)
    if (timestampUs < 0) return;

    // 帧回退 — 跳过 (时钟循环时 frameIndex 会回 0)
    if (frameIndex <= m_lastFrameIndex) return;

    writeCurrentFrame(frameIndex, timestampUs);
    m_lastFrameIndex = frameIndex;
}

void RecorderEngine::writeCurrentFrame(qint64 frameIndex, qint64 timestampUs) {
    QMap<quint16, QByteArray> frameData;
    bool dataChanged = false;
    {
        QMutexLocker locker(&m_cacheMutex);
        for (auto universe : m_config.universes) {
            auto it = m_universeCache.find(universe);
            if (it != m_universeCache.end()) {
                frameData[universe] = it.value();
                if (dmxDataChanged(universe)) dataChanged = true;
            } else {
                // 尚未收到该 universe 的 DMX 也必须落一帧全零,
                // 否则文件里缺通道块, 回放时与帧序号对不上
                frameData[universe] = QByteArray(ArtNet::DMX_CHANNEL_COUNT, char(0));
            }
        }
    }

    RecordFrame f;
    f.flags = dataChanged ? quint8(FRAME_FLAG_DATA_CHANGED) : quint8(0);
    for (auto it = frameData.constBegin(); it != frameData.constEnd(); ++it)
        f.rawPackets.append(buildArtDmx(it.key(), it.value()));

    // 内部与外部时间码统一按 SMPTE hh:mm:ss:ff 记录, 换算误差内部吸收
    const TimeCode tc = m_syncClock ? m_syncClock->currentTimeCode() : TimeCode();
    if (m_syncClock && m_syncClock->currentTimestampUs() >= 0) {
        f.smpte.hours    = quint8(qBound(0, tc.hours, 23));
        f.smpte.minutes  = quint8(qBound(0, tc.minutes, 59));
        f.smpte.seconds  = quint8(qBound(0, tc.seconds, 59));
        f.smpte.frames   = quint8(qBound(0, tc.frames, 59));
    } else {
        f.smpte = smpteFromTimestampUs(timestampUs, quint16(m_config.frameRate));
    }
    f.smpte.dropFrame = false;   // 帧率已归一化为整数 (29.97→30), 不启用丢帧
    f.smpte.valid = true;
    f.timestampUs = timestampUs;

    if (enqueueFrame(f)) {
        m_recordedFrames++;
        emit frameRecorded(frameIndex, timestampUs);
    }

    // 边录边转发
    if (m_outputManager && !frameData.isEmpty()) {
        m_outputManager->sendMultipleUniverses(frameData);
    }

    {
        QMutexLocker locker(&m_cacheMutex);
        m_prevUniverseSnapshot = m_universeCache;
    }

    m_lastTimeCode = m_syncClock ? m_syncClock->currentTimeCode() : TimeCode();
}

void RecorderEngine::onSyncClockFinished() {
    LOG_INFO("同步时钟已到达末尾 (clockFinished)");
    stop();
}

// MIDI 信号驱动模式: MTC 信号中断 (>2s 无 quarter-frame) → 正常收尾停止录制
void RecorderEngine::onSyncClockLost() {
    LOG_WARN("MIDI TimeCode 信号中断 (>2s 未收到 quarter-frame)");
    const qint64 frames = m_recordedFrames;
    stop();
    // stop() 之后再发状态: UI 在引擎已释放时用它覆盖"已停止"回显
    emit statusUpdate(QString("MIDI 信号中断, 已停止录制 (%1 帧)").arg(frames));
}

// ============================================================
// DMX 数据接收 (不变)
// ============================================================

void RecorderEngine::onDmxFrameReceived(const ArtNetDmxFrame &frame) {
    {
        QMutexLocker locker(&m_cacheMutex);
        m_universeCache[frame.universe] = QByteArray(
            reinterpret_cast<const char*>(frame.dmxData),
            frame.length);
    }
    emit dmxFrameCaptured(frame);
}

// 外部输入帧注入 (仪表盘"输入源"卡选定的"输入数据"页源由 UI 桥接调用):
// 与内置接收器同路径更新 Universe 缓存, 由每个时钟节拍采样写入
void RecorderEngine::injectExternalInputFrame(quint16 universe, const QByteArray &dmxData) {
    if (!m_config.useExternalInput) return;
    if (m_state == RecordState::Idle || m_state == RecordState::Stopped) return;
    {
        QMutexLocker locker(&m_cacheMutex);
        m_universeCache[universe] = dmxData.left(ArtNet::DMX_CHANNEL_COUNT);
    }
    // 首帧门控: 因外部输入进入的 WaitingSync → 首个数据帧 = 同步达成, 开文件进入录制。
    // MIDI 信号驱动的 WaitingSync 不在此触发 (m_waitExternalFrame=false,
    // 等的是外部时码不是数据帧, 由 onSyncFrameTick 开录, 语义不变)
    if (m_state == RecordState::WaitingSync && m_waitExternalFrame) {
        m_waitExternalFrame = false;
        if (!openWriter()) { stop(); return; }
        setState(RecordState::Recording);
        LOG_INFO(QString("外部输入源首帧到达, 自动开始录制 (时钟=%1)")
                     .arg(m_syncClock ? m_syncClock->clockName() : "null"));
    }
}

// ============================================================
// 预览定时器 — 现在只做状态输出 + shouldStop
// ============================================================

void RecorderEngine::onPreviewTick() {
    if (m_state != RecordState::Recording) return;

    // 检查停止条件
    if (shouldStop()) {
        stop();
        return;
    }

    // 定期输出状态
    qint64 durMs = currentDurationUs() / 1000;
    qint64 h = durMs / 3600000;
    qint64 m = (durMs % 3600000) / 60000;
    qint64 s = (durMs % 60000) / 1000;

    QString status = QString("REC %1 帧 | %2:%3:%4 | 时钟=%5")
        .arg(m_recordedFrames)
        .arg(h, 2, 10, QChar('0'))
        .arg(m, 2, 10, QChar('0'))
        .arg(s, 2, 10, QChar('0'))
        .arg(m_syncClock ? m_syncClock->clockName() : "null");

    emit statusUpdate(status);

    if (m_config.verbose) {
        LOG_INFO(status);
    }
}

// ============================================================
// 辅助方法 (不变)
// ============================================================

qint64 RecorderEngine::frameIndexToUs(qint64 frameIndex) const {
    if (m_config.frameRate <= 0) return 0;
    double d = frameIndex / double(m_config.frameRate);
    return qint64(d * 1000000.0 + 0.5);
}

bool RecorderEngine::dmxDataChanged(quint16 universe) const {
    auto currentIt = m_universeCache.find(universe);
    auto prevIt = m_prevUniverseSnapshot.find(universe);
    
    if (currentIt == m_universeCache.end()) return false;
    if (prevIt == m_prevUniverseSnapshot.end()) return true;
    
    const QByteArray &cur = currentIt.value();
    const QByteArray &prev = prevIt.value();
    
    int cmpLen = qMin(cur.size(), prev.size());
    if (cur.size() != prev.size()) return true;
    
    return std::memcmp(cur.constData(), prev.constData(), cmpLen) != 0;
}

bool RecorderEngine::shouldStop() {
    if (m_config.maxDurationUs > 0) {
        if (currentDurationUs() >= m_config.maxDurationUs) {
            LOG_INFO("达到最大录制时长");
            return true;
        }
    }
    return false;
}

// MidiMTCClock.cpp
//
// 真实 MIDI 绑定 (Windows / WinMM):
//   midiInOpen(设备, CALLBACK_FUNCTION) → midiInStart
//   回调里只做 QMetaObject::invokeMethod 排队, 解析在本对象线程执行
//   MTC Quarter-Frame = 状态字节 0xF1 + 1 字节 nibble
//
// 若 config 未指定设备 (index<0 且 name 为空) → stub 模式:
//   start() 直接返回 true, 由外部调用 onMtcQuarterFrame 手动喂数据 (单元测试用)
#include "MidiMTCClock.h"
#include "../../core/Logger.h"
#include "../midi/MidiInputFactory.h"
#include "../midi/IMidiInput.h"
#include <cstring>
#include <QMetaObject>

#ifdef Q_OS_WIN
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#  include <mmsystem.h>
#endif

// m_midiInHandle 现承载平台无关的 IMidiInput* (WinMM / ALSA)。
// 说明: 头文件曾被 IDE 索引进程占用无法改写成员类型, 故沿用不透明指针。
static IMidiInput *asMidiInput(void *h) {
    return reinterpret_cast<IMidiInput *>(h);
}

MidiMTCClock::MidiMTCClock(QObject *parent)
    : ISyncClock(parent) {
    m_timeoutTimer = new QTimer(this);
    m_timeoutTimer->setSingleShot(false);
    m_timeoutTimer->setInterval(2000);
    connect(m_timeoutTimer, &QTimer::timeout, this, &MidiMTCClock::onTimeout);
}

MidiMTCClock::~MidiMTCClock() { stop(); }

bool MidiMTCClock::start(const SyncClockConfig &config) {
    m_config = config;
    m_frameRate = config.frameRate > 0 ? config.frameRate : 30;
    m_lastTsUs.store(-1);
    m_qf = QFAccum();
    m_qf.fps = m_frameRate;
    m_qf.waitingRestart = false;
    m_hasFrame = false;

    const bool explicitDevice = (config.midiInputDeviceIndex >= 0)
                                || !config.midiInputDeviceName.trimmed().isEmpty();
    if (explicitDevice) {
        if (!openMidiInput(config))
            return false;
    } else {
        LOG_WARN("[MidiMTCClock] 未指定 MIDI 设备, 使用 stub 模式 (由外部喂 quarter-frame)");
    }

    // 勾选"同步输出": 打开所选 MIDI 输出端口, 收到的 MTC 原样转发 (失败则整体启动失败)
    if (config.midiThruOutput) {
        if (!openMidiOutput(config)) {
            closeMidiInput();
            return false;
        }
    }

    m_running.store(true);
    m_timeoutTimer->start();
    emit statusChanged(explicitDevice
        ? tr("MIDI TimeCode 监听中")
        : tr("MIDI TimeCode 监听中 (stub, 未绑定设备)"));
    return true;
}

// ============================================================
// 打开 WinMM MIDI 输入设备
// ============================================================
bool MidiMTCClock::openMidiInput(const SyncClockConfig &config) {
    if (!MidiInputFactory::isSupported()) {
        emit errorOccurred(tr("当前平台未实现 MIDI 输入绑定"));
        return false;
    }
    IMidiInput *input = MidiInputFactory::create();
    if (!input) {
        emit errorOccurred(tr("当前平台未实现 MIDI 输入绑定"));
        return false;
    }

    // 回调可能在平台线程 (WinMM 回调 / ALSA 轮询) 执行:
    // 仅解析 MTC Quarter Frame, 其余排队回本对象线程处理
    const bool ok = input->open(
        config.midiInputDeviceIndex, config.midiInputDeviceName,
        [this](quint32 raw) {
            const quint8 status = quint8(raw & 0xFF);
            if (status != 0xF1) return;              // 仅 MTC Quarter Frame
            forwardMtcShortMsg(raw);                 // "同步输出" 透传
            const quint8 nibble = quint8((raw >> 8) & 0xFF);
            QMetaObject::invokeMethod(this, [this, nibble] {
                onMtcQuarterFrame(nibble);
            }, Qt::QueuedConnection);
        });

    if (!ok) {
        emit errorOccurred(input->lastError());
        delete input;
        return false;
    }

    m_midiInHandle = input;
    const QString deviceName = input->deviceName();
    LOG_INFO(QString("[MidiMTCClock] 已绑定 MIDI 输入: %1").arg(deviceName));
    emit statusChanged(tr("MIDI TimeCode 监听中 — 设备: %1").arg(deviceName));
    return true;
}

// ============================================================
void MidiMTCClock::closeMidiInput() {
    if (IMidiInput *input = asMidiInput(m_midiInHandle)) {
        m_midiInHandle = nullptr;   // 先置空, 避免重入
        delete input;               // 析构内停止平台线程并释放句柄
        LOG_INFO("[MidiMTCClock] MIDI 输入已关闭");
    }
}


// ============================================================
// 打开 WinMM MIDI 输出设备 ("同步输出"透传目标)
// ============================================================
bool MidiMTCClock::openMidiOutput(const SyncClockConfig &config) {
#ifdef Q_OS_WIN
    const UINT count = midiOutGetNumDevs();
    if (count == 0) {
        emit errorOccurred(tr("未找到本机 MIDI 输出设备"));
        return false;
    }

    UINT deviceId = 0;
    QString deviceName;
    if (config.midiOutputDeviceIndex >= 0) {
        if (UINT(config.midiOutputDeviceIndex) >= count) {
            emit errorOccurred(tr("MIDI 输出设备索引 %1 超出范围 (共 %2 个)")
                                   .arg(config.midiOutputDeviceIndex).arg(count));
            return false;
        }
        deviceId = UINT(config.midiOutputDeviceIndex);
    } else {
        // 按名称匹配, 找不到则报错 (输出端口必须明确, 不静默改设备)
        const QString wanted = config.midiOutputDeviceName.trimmed();
        bool matched = false;
        for (UINT i = 0; i < count; ++i) {
            MIDIOUTCAPS caps;
            std::memset(&caps, 0, sizeof(caps));
            if (midiOutGetDevCaps(i, &caps, sizeof(caps)) != MMSYSERR_NOERROR) continue;
            if (QString::fromWCharArray(caps.szPname).trimmed() == wanted) {
                deviceId = i;
                matched = true;
                break;
            }
        }
        if (!matched) {
            emit errorOccurred(tr("找不到 MIDI 输出设备 \"%1\"").arg(wanted));
            return false;
        }
    }

    MIDIOUTCAPS caps;
    std::memset(&caps, 0, sizeof(caps));
    if (midiOutGetDevCaps(deviceId, &caps, sizeof(caps)) == MMSYSERR_NOERROR)
        deviceName = QString::fromWCharArray(caps.szPname).trimmed();

    HMIDIOUT handle = nullptr;
    const MMRESULT r = midiOutOpen(&handle, deviceId, 0, 0, CALLBACK_NULL);
    if (r != MMSYSERR_NOERROR) {
        emit errorOccurred(tr("midiOutOpen 失败 (code=%1)").arg(int(r)));
        return false;
    }
    m_midiOutHandle = handle;

    LOG_INFO(QString("[MidiMTCClock] 同步输出已绑定 MIDI 输出: %1").arg(deviceName));
    return true;
#else
    Q_UNUSED(config);
    emit errorOccurred(tr("当前平台未实现 MIDI 输出绑定"));
    return false;
#endif
}

void MidiMTCClock::closeMidiOutput() {
#ifdef Q_OS_WIN
    if (m_midiOutHandle) {
        auto handle = reinterpret_cast<HMIDIOUT>(m_midiOutHandle);
        m_midiOutHandle = nullptr;   // 先置空, 回调线程不再转发
        midiOutReset(handle);
        midiOutClose(handle);
        LOG_INFO("[MidiMTCClock] MIDI 同步输出已关闭");
    }
#endif
}

// WinMM 回调线程直接调用: 原样转发 MTC 短消息 (0xF1 xx) 到输出端口
void MidiMTCClock::forwardMtcShortMsg(quint32 rawMsg) {
#ifdef Q_OS_WIN
    if (!m_midiOutHandle) return;
    midiOutShortMsg(reinterpret_cast<HMIDIOUT>(m_midiOutHandle), DWORD(rawMsg));
#else
    Q_UNUSED(rawMsg);
#endif
}


void MidiMTCClock::stop() {
    m_timeoutTimer->stop();
    m_running.store(false);
    m_lastTsUs.store(-1);
    closeMidiInput();    // 先关输入 (停止回调), 再关输出
    closeMidiOutput();
    LOG_INFO("[MidiMTCClock] stop");
}

qint64 MidiMTCClock::currentTimestampUs() const {
    return m_lastTsUs.load();
}

void MidiMTCClock::onMtcQuarterFrame(quint8 nibble) {
    // 收到 quarter-frame index 0 → 说明新一轮开始, 重置累积器
    int idx = nibble & 0x0F;
    quint8 val = nibble >> 4;

    if (idx == 0) m_qf.waitingRestart = false;
    if (m_qf.waitingRestart) return;  // 跳过断裂帧

    switch (idx) {
        case 0: m_qf.frame_ls = val; break;
        case 1: m_qf.frame_ms = val; break;
        case 2: m_qf.sec_ls   = val; break;
        case 3: m_qf.sec_ms   = val; break;
        case 4: m_qf.min_ls   = val; break;
        case 5: m_qf.min_ms   = val; break;
        case 6: m_qf.hour_ls  = val; break;
        case 7:
            m_qf.hour_ms = val & 0x01;
            // MTC quarter-frame fps type: 0=24, 1=25, 2=29.97, 3=30
            switch ((val >> 1) & 0x03) {
                case 0: m_qf.fps = 24; break;
                case 1: m_qf.fps = 25; break;
                case 2: m_qf.fps = 29; break;  // 29.97 近似
                case 3: m_qf.fps = 30; break;
            }
            m_qf.dropFrame = bool(val & 0x80);
            break;
    }

    m_qf.lastIndex = idx;
    m_timeoutTimer->start();  // 收到任何 qf 重置超时

    // 收到 index 7 → 一帧完整, emit
    if (idx == 7) {
        m_hasFrame = true;
        m_frameRate = m_qf.fps;   // 检测到的实际帧率 (文件头/显示用)
        qint64 ts = m_qf.toUs();
        m_lastTsUs.store(ts);
        qint64 frameIdx = ts * m_qf.fps / 1000000;
        emit frameTick(frameIdx, ts);
    }
}

void MidiMTCClock::onMtcFullFrame(quint8 hours, quint8 minutes, quint8 seconds,
                                  quint8 frames, quint8 smpteType) {
    int fps;
    switch (smpteType) {
        case 0: fps = 24; break;
        case 1: fps = 25; break;
        case 2: fps = 29; break;
        case 3: fps = 30; break;
        default: fps = 30;
    }
    qint64 total = ((hours*3600LL + minutes*60 + seconds) * fps + frames);
    qint64 ts = total * 1000000LL / fps;
    m_lastTsUs.store(ts);
    m_qf.fps = fps;
    m_hasFrame = true;
    m_frameRate = fps;   // 检测到的实际帧率
    m_timeoutTimer->start();
    emit frameTick(total, ts);
}

void MidiMTCClock::onTimeout() {
    if (!m_running.load()) return;
    if (m_config.midiWaitSignal && !m_hasFrame) {
        // 信号驱动模式: 首帧到达前无限等待, 不判超时 (定时器周期自行复检)
        return;
    }
    stop();   // 关闭 MIDI 句柄, 置 running=false
    if (m_config.midiWaitSignal) {
        // 已开始收帧后 >2s 无消息 → 信号中断 (由 RecorderEngine 停止录制并收尾)
        emit syncLost();
    } else {
        emit errorOccurred(tr("MIDI TimeCode 超时 (2s 没收到新 quarter-frame)"));
        emit clockFinished();
    }
}

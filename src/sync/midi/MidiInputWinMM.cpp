// MidiInputWinMM.cpp — Windows WinMM MIDI 输入实现
#include "MidiInputWinMM.h"

#ifdef Q_OS_WIN
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#  include <mmsystem.h>
#  include <cstring>
#  include "../../core/Logger.h"

namespace {
// WinMM 回调 (系统线程): 只做转交, 不碰 Qt 状态
void CALLBACK winmmInputProc(HMIDIIN, UINT wMsg, DWORD_PTR dwInstance,
                             DWORD_PTR d1, DWORD_PTR /*d2*/) {
    if (wMsg != MIM_DATA) return;
    auto *self = reinterpret_cast<MidiInputWinMM *>(dwInstance);
    if (self) self->dispatch(quint32(d1));
}

QString capsName(UINT id) {
    MIDIINCAPS caps;
    std::memset(&caps, 0, sizeof(caps));
    if (midiInGetDevCaps(id, &caps, sizeof(caps)) != MMSYSERR_NOERROR) return QString();
    return QString::fromWCharArray(caps.szPname).trimmed();
}
} // namespace

MidiInputWinMM::~MidiInputWinMM() { close(); }

int MidiInputWinMM::deviceCount() { return int(midiInGetNumDevs()); }

QStringList MidiInputWinMM::deviceNames() {
    QStringList out;
    const UINT n = midiInGetNumDevs();
    for (UINT i = 0; i < n; ++i) out << capsName(i);
    return out;
}

bool MidiInputWinMM::open(int deviceIndex, const QString &deviceName,
                          RawMsgHandler handler) {
    close();
    m_error.clear();

    const UINT count = midiInGetNumDevs();
    if (count == 0) {
        m_error = QStringLiteral("未找到本机 MIDI 输入设备");
        return false;
    }

    UINT deviceId = 0;
    if (deviceIndex >= 0) {
        if (UINT(deviceIndex) >= count) {
            m_error = QStringLiteral("MIDI 设备索引 %1 超出范围 (共 %2 个)")
                          .arg(deviceIndex).arg(count);
            return false;
        }
        deviceId = UINT(deviceIndex);
    } else if (!deviceName.trimmed().isEmpty()) {
        // 按名称匹配; 找不到则退回第一个 (保持原有容错行为)
        const QString wanted = deviceName.trimmed();
        bool matched = false;
        for (UINT i = 0; i < count; ++i) {
            if (capsName(i) == wanted) { deviceId = i; matched = true; break; }
        }
        if (!matched) {
            LOG_WARN(QString("[MidiInputWinMM] 找不到设备 \"%1\", 改用第一个").arg(wanted));
        }
    }

    {
        QMutexLocker lk(&m_mutex);
        m_handler = std::move(handler);
    }

    HMIDIIN handle = nullptr;
    const MMRESULT r = midiInOpen(&handle, deviceId,
                                  reinterpret_cast<DWORD_PTR>(&winmmInputProc),
                                  reinterpret_cast<DWORD_PTR>(this),
                                  CALLBACK_FUNCTION);
    if (r != MMSYSERR_NOERROR) {
        QMutexLocker lk(&m_mutex);
        m_handler = nullptr;
        m_error = QStringLiteral("midiInOpen 失败 (code=%1)").arg(int(r));
        return false;
    }
    midiInStart(handle);
    m_handle = handle;
    m_deviceName = capsName(deviceId);
    LOG_INFO(QString("[MidiInputWinMM] 已绑定 MIDI 输入: %1").arg(m_deviceName));
    return true;
}

void MidiInputWinMM::close() {
    if (m_handle) {
        auto handle = reinterpret_cast<HMIDIIN>(m_handle);
        m_handle = nullptr;             // 先置空, 回调不再进入 dispatch 后续逻辑
        midiInStop(handle);
        midiInReset(handle);
        midiInClose(handle);
        QMutexLocker lk(&m_mutex);
        m_handler = nullptr;
        LOG_INFO("[MidiInputWinMM] MIDI 输入已关闭");
    }
    m_deviceName.clear();
}

void MidiInputWinMM::dispatch(quint32 rawMsg) {
    RawMsgHandler h;
    {
        QMutexLocker lk(&m_mutex);
        h = m_handler;
    }
    if (h) h(rawMsg);
}

#endif // Q_OS_WIN

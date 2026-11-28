// MidiInputWinMM.h — Windows WinMM MIDI 输入实现
#ifndef MIDI_INPUT_WINMM_H
#define MIDI_INPUT_WINMM_H

#include "IMidiInput.h"

#ifdef Q_OS_WIN
#include <QMutex>

class MidiInputWinMM : public IMidiInput {
public:
    MidiInputWinMM() = default;
    ~MidiInputWinMM() override;

    bool open(int deviceIndex, const QString &deviceName, RawMsgHandler handler) override;
    void close() override;
    bool isOpen() const override { return m_handle != nullptr; }
    QString deviceName() const override { return m_deviceName; }
    QString lastError() const override { return m_error; }

    static int deviceCount();
    static QStringList deviceNames();

    /** WinMM 回调线程调用: 转交当前 handler (handler 由 mutex 保护) */
    void dispatch(quint32 rawMsg);

private:
    void *m_handle = nullptr;          // HMIDIIN
    QString m_deviceName;
    QString m_error;
    RawMsgHandler m_handler;
    mutable QMutex m_mutex;
};

#endif // Q_OS_WIN

#endif // MIDI_INPUT_WINMM_H

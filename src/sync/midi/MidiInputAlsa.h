// MidiInputAlsa.h — Linux ALSA sequencer MIDI 输入实现
#ifndef MIDI_INPUT_ALSA_H
#define MIDI_INPUT_ALSA_H

#include "IMidiInput.h"

#ifdef ARTNET_WITH_ALSA
#include <alsa/asoundlib.h>
#include <atomic>
#include <thread>

class MidiInputAlsa : public IMidiInput {
public:
    MidiInputAlsa() = default;
    ~MidiInputAlsa() override;

    bool open(int deviceIndex, const QString &deviceName, RawMsgHandler handler) override;
    void close() override;
    bool isOpen() const override { return m_open.load(); }
    QString deviceName() const override { return m_deviceName; }
    QString lastError() const override { return m_error; }

    static int deviceCount();
    static QStringList deviceNames();

private:
    void run();                                  // 轮询线程主体
    void handleEvent(snd_seq_event_t *ev);       // 解码一个 sequencer 事件

    snd_seq_t        *m_seq = nullptr;
    snd_midi_event_t *m_parser = nullptr;
    int  m_port = -1;
    int  m_ownClient = -1;
    std::thread m_thread;
    std::atomic<bool> m_run{false};
    std::atomic<bool> m_open{false};
    RawMsgHandler m_handler;
    QString m_deviceName;
    QString m_error;
};

#endif // ARTNET_WITH_ALSA

#endif // MIDI_INPUT_ALSA_H

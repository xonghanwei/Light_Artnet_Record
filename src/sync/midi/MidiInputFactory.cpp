// MidiInputFactory.cpp — MIDI 输入平台工厂实现
#include "MidiInputFactory.h"
#include "IMidiInput.h"

#if defined(Q_OS_WIN)
#  include "MidiInputWinMM.h"
#elif defined(ARTNET_WITH_ALSA)
#  include "MidiInputAlsa.h"
#endif

bool MidiInputFactory::isSupported() {
#if defined(Q_OS_WIN) || defined(ARTNET_WITH_ALSA)
    return true;
#else
    return false;
#endif
}

int MidiInputFactory::deviceCount() {
#if defined(Q_OS_WIN)
    return MidiInputWinMM::deviceCount();
#elif defined(ARTNET_WITH_ALSA)
    return MidiInputAlsa::deviceCount();
#else
    return 0;
#endif
}

QStringList MidiInputFactory::deviceNames() {
#if defined(Q_OS_WIN)
    return MidiInputWinMM::deviceNames();
#elif defined(ARTNET_WITH_ALSA)
    return MidiInputAlsa::deviceNames();
#else
    return QStringList();
#endif
}

IMidiInput *MidiInputFactory::create() {
#if defined(Q_OS_WIN)
    return new MidiInputWinMM;
#elif defined(ARTNET_WITH_ALSA)
    return new MidiInputAlsa;
#else
    return nullptr;
#endif
}

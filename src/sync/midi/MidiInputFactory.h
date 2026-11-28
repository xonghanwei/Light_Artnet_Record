// MidiInputFactory.h — MIDI 输入平台工厂
//
//   Windows → WinMM (midiInOpen / CALLBACK_FUNCTION)
//   Linux   → ALSA sequencer (snd_seq, 需编译期找到 libasound)
//   其它    → 不支持 (create 返回 nullptr)
#ifndef MIDI_INPUT_FACTORY_H
#define MIDI_INPUT_FACTORY_H

#include <QString>
#include <QStringList>

class IMidiInput;

class MidiInputFactory {
public:
    /** 当前平台是否具备 MIDI 输入能力 */
    static bool isSupported();

    /** 可用输入设备数量 */
    static int deviceCount();

    /** 输入设备显示名列表 (顺序与 deviceCount 的索引一致) */
    static QStringList deviceNames();

    /** 创建平台实现 (调用方负责 delete); 不支持返回 nullptr */
    static IMidiInput *create();
};

#endif // MIDI_INPUT_FACTORY_H

// IMidiInput.h — MIDI 输入平台抽象
//
// 目的: 时间码 (MTC) 与协议触发 (Program Change) 共用同一输入通道,
//       屏蔽 Windows WinMM 与 Linux ALSA sequencer 的差异。
//
// 回调 rawMsg 布局与 WinMM 的 dwParam1 完全一致, 便于两平台共用解析代码:
//   bit 0..7   = status 字节 (含通道, 如 0xF1 / 0xC0|ch)
//   bit 8..15  = data1
//   bit 16..23 = data2
//
// 注意: 回调可能运行在平台驱动线程 (WinMM 回调线程 / ALSA 轮询线程),
//       实现方不要在其中直接操作 Qt 对象状态, 应自行投递回 Qt 线程。
#ifndef IMIDI_INPUT_H
#define IMIDI_INPUT_H

#include <QtGlobal>
#include <QString>
#include <QStringList>
#include <functional>

class IMidiInput {
public:
    using RawMsgHandler = std::function<void(quint32 rawMsg)>;

    virtual ~IMidiInput() = default;

    /**
     * @brief 打开输入并注册原始消息回调
     * @param deviceIndex 设备索引 (>=0 优先); -1 表示按名称匹配或自动选第一个
     * @param deviceName  设备名关键字 (空 = 不按名称匹配)
     * @return true 打开成功
     */
    virtual bool open(int deviceIndex, const QString &deviceName,
                      RawMsgHandler handler) = 0;

    virtual void close() = 0;
    virtual bool isOpen() const = 0;

    /** 实际绑定的设备显示名 (打开失败时为空) */
    virtual QString deviceName() const = 0;

    /** 最近一次失败原因 (中文, 供 UI/日志直接展示) */
    virtual QString lastError() const = 0;
};

#endif // IMIDI_INPUT_H

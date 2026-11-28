// DmxMultiSink.h — DMX512 多串口复合输出 (域段分割: 每口负责 1 个 Universe)
#ifndef DMX_MULTI_SINK_H
#define DMX_MULTI_SINK_H

#include "protocol/IProtocolSink.h"
#include <QList>
#include <QString>

class Dmx512Sink;

/**
 * 一行输出配置: 串口名 + 该行负责的 Universe (域编号) + 启用开关
 * 由 UI 侧 buildOutputTabDmx512 的行容器收集后, 在 start 前通过 setEntries 注入。
 */
struct DmxPortEntry {
    QString  port;       // 串口名 "COM3" (已 trim)
    quint16  universe = 0;   // 该行负责输出的 Universe (域段分割键)
    bool     enabled  = true;
};

/**
 * DMX512 多串口复合 Sink (UI 本地实现, 与 SacnSinkImpl 同目录/同注册方式)
 *
 * 设计:
 *   - start 前由 UI 调用 setEntries 注入行配置 (启用 + 串口 + Universe)
 *   - start() 为每个 enabled 且 port 非空的 entry 创建一个 Dmx512Sink 子实例,
 *     各自打开对应串口; 部分失败记 warn 继续, 全部失败返回 false
 *   - sendFrame(f) 按 f.universe 路由到匹配的子 Sink (域段分割); 无匹配则丢弃返回 false
 *   - blackout() 向全部运行中子 Sink 独立发送黑场
 *   - framesSent() 汇总子 Sink 的发送计数
 *   - 转发子 Sink 的 frameSent / sendError / errorOccurred 信号;
 *     started 在整体成功时由本复合 Sink 统一发一次 (info 文本列出各口);
 *     stopped 由本复合 Sink 在 stop() 中统一发一次 (不逐子转发, 避免 N 次日志)
 */
class DmxMultiSink : public IProtocolSink {
    Q_OBJECT
public:
    explicit DmxMultiSink(QObject *parent = nullptr);
    ~DmxMultiSink() override;

    ProtocolType protocolType() const override { return ProtocolType::Dmx512; }
    QString protocolName() const override { return "DMX512 (multi-port)"; }

    /** start 前调用: 注入行配置 (UI 侧去重后的有效行) */
    void setEntries(const QList<DmxPortEntry> &entries) { m_entries = entries; }
    QList<DmxPortEntry> entries() const { return m_entries; }

    bool start(const ConnectionParams &params) override;
    void stop() override;
    bool isRunning() const override;

    bool sendFrame(const LightFrame &frame) override;
    /** 黑场: 向全部运行中子 Sink 发送一帧 (不论 universe) */
    void blackout() override;
    quint64 framesSent() const override;

    /** 运行态路由摘要: "COM3→u0 COM4→u1" (仪表盘 lblTarget 用) */
    QString routingSummary() const;

    /** 纯逻辑: 返回 entries 中第一个匹配 universe 且启用+端口非空的行索引, 无匹配返回 -1 */
    static int findRouteIndex(const QList<DmxPortEntry> &entries, quint16 universe);

private:
    struct Sub {
        Dmx512Sink *sink = nullptr;
        quint16 universe = 0;
        QString  port;       // 串口名 (routingSummary 用)
    };
    QList<DmxPortEntry> m_entries;
    QList<Sub> m_subs;
    bool m_running = false;
};

#endif // DMX_MULTI_SINK_H

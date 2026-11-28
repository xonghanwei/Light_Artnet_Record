// OutputManager.h - 统一输出管理 (ArtNet 转发 + DMX512 输出)
#ifndef OUTPUT_MANAGER_H
#define OUTPUT_MANAGER_H

#include "../core/Common.h"
#include "../protocol/ProtocolTypes.h"
#include "ArtNetSender.h"
#include "Dmx512Sender.h"
#include <QObject>
#include <QMap>
#include <QList>
#include <QVector>
#include <QSet>
#include <QMutex>

// 前置声明
class NpuSink;

/**
 * @brief 输出类型枚举
 */
enum class OutputType {
    ArtNet,   // ArtNet 网络转发 (UDP 6454)
    Npu,      // MA NPU / Ma-Net2 (UDP 9999)
    DMX512    // 串口 DMX512 输出
};

/**
 * @brief 单个输出目标的配置
 */
struct OutputTargetConfig {
    OutputType type;
    
    // ArtNet 目标
    QString artNetIp;
    quint16 artNetPort = ArtNet::DEFAULT_PORT;
    
    // DMX512 目标
    QString dmxPortName;
    qint32 dmxBaudRate = Dmx512Sender::defaultBaudRate();
    
    // 过滤 (空=全部 Universe)
    QList<quint16> filterUniverses;
    
    // 启用/停用
    bool enabled = true;
};

/**
 * @brief 统一输出管理器
 * 
 * 设计思路 (参考 CommX 转发模块经验):
 *   - 一源多目标 fan-out: 同一帧数据同时发给 ArtNet 转发和 DMX512 输出
 *   - 每个目标独立 filter + 独立启停: 可以灵活路由 Universe
 *   - 抽象层上统一接口: 调用者只需要 sendDmxFrame(), 不用关心底层是 ArtNet 还是串口
 *   - 自动生命周期管理: start/stop 时自动管理所有子目标
 * 
 * 使用示例:
 *   OutputManager mgr;
 *   mgr.addArtNetTarget("192.168.1.100", 6454, {0, 1});
 *   mgr.addDmx512Target("COM3", 250000, {0, 1, 2});
 *   mgr.start();
 *   // 录制循环中...
 *   mgr.sendMultipleUniverses(universeData);
 */
class OutputManager : public QObject {
    Q_OBJECT
public:
    explicit OutputManager(QObject *parent = nullptr);
    ~OutputManager();
    
    /**
     * @brief 启动所有已启用的输出目标
     */
    bool start();
    
    /**
     * @brief 停止所有输出目标
     */
    void stop();
    
    bool isRunning() const { return m_running; }
    
    // ============ 目标管理 ============
    
    /**
     * @brief 添加 ArtNet 网络转发目标
     * @return 目标 ID (从 1 开始)
     */
    int addArtNetTarget(const QString &ip, quint16 port = ArtNet::DEFAULT_PORT,
                        const QList<quint16> &filterUniverses = {});
    
    /**
     * @brief 添加 DMX512 串口输出目标
     * @return 目标 ID
     */
    int addDmx512Target(const QString &portName, qint32 baudRate = 250000,
                       const QList<quint16> &filterUniverses = {});
    
    /**
     * @brief 添加任意配置的目标
     * @return 目标 ID
     */
    int addTarget(const OutputTargetConfig &config);
    
    bool removeTarget(int targetId);
    void enableTarget(int targetId, bool enable);
    void clearAll();
    
    int targetCount() const { return m_targets.size(); }
    int enabledTargetCount() const;
    
    // ============ 数据发送 ============
    
    /**
     * @brief 发送单个 Universe 的 DMX 数据到所有匹配目标
     */
    void sendDmxFrame(quint16 universe, const QByteArray &dmxData);
    
    /**
     * @brief 发送多个 Universe 到所有目标 (fan-out)
     */
    void sendMultipleUniverses(const QMap<quint16, QByteArray> &universeData);

    /**
     * @brief 黑场: 全部已启动协议按各自格式发送 512 通道全 0
     *        (网络覆盖全部目标与已配置/已输出 Universe, 串口覆盖全部端口)
     */
    void blackout();

    // ============ DMX512 多端口状态 ============

    /// 是否有至少一个 DMX512 端口成功打开
    bool hasOpenDmxPort() const;
    /// 打开失败的端口名（start 时记录）
    QStringList failedDmxPorts() const { return m_dmxFailedPorts; }
    /// 已配置的 DMX512 端口数
    int dmxPortCount() const { return m_dmxFilters.size(); }

    /// 1.1: 单端口输出状态 (供 SDK 查询)
    struct DmxPortStatus {
        QString port;
        bool open = false;
        quint64 framesSent = 0;
        int boundUniverse = -1;
    };
    /// 返回当前所有 DMX512 端口的输出状态 (未启动/无 DMX 目标时返回空列表)
    QList<DmxPortStatus> dmxPortStatuses() const;

    // ============ DMX512 硬件不足降级 (1.4) ============

    /**
     * @brief DMX512 输出降级策略
     *
     * - 有 DMX512 目标配置，但没有任何串口打开成功 → 自动改用 Art-Net 输出
     *   (fallbackIp:fallbackPort，默认广播 255.255.255.255:8000，发送全部 Universe)；
     * - 只打开部分串口 → 仅已映射的 Universe 输出到串口，其余 Universe 丢弃；
     * - dropUnmapped=false 可恢复旧行为（未绑定端口的 Universe 轮转输出）。
     */
    struct DmxDegradePolicy {
        bool enabled = true;
        QString fallbackIp = QStringLiteral("255.255.255.255");
        quint16 fallbackPort = 8000;
        bool dropUnmapped = true;
    };
    void setDmxDegradePolicy(const DmxDegradePolicy &policy);
    DmxDegradePolicy dmxDegradePolicy() const { return m_dmxDegrade; }

    /**
     * @brief 设置备用输出端口 (Art-Net), 默认 8000
     * 无可用串口时输出到该端口; port<=0 恢复默认 8000.
     */
    void setDmxBackupPort(quint16 port);
    quint16 dmxBackupPort() const { return m_dmxDegrade.fallbackPort; }

    /// 当前是否处于"无串口 → Art-Net 回退"降级状态
    bool isDmxDegraded() const { return m_dmxDegraded; }
    /// 成功打开的 DMX512 端口数
    int openDmxPortCount() const;
    /// 最近一帧因端口不足被丢弃的 Universe（dropUnmapped=true 时有效）
    QList<quint16> lastDroppedUniverses() const;

    /**
     * @brief 纯逻辑: 计算端口槽位 → Universe 分配
     * @param filters      每个槽位的 Universe 过滤（空 = 未绑定）
     * @param universeData 本帧数据
     * @param dropped      输出: 未被任何槽位分配的 Universe
     * @param dropUnmapped true=未绑定槽位按 Universe 升序领取剩余域, 多余丢弃
     * @return 与 filters 等长的分配结果 (-1 = 本帧无数据)
     */
    static QList<int> planDmxAssignment(const QList<QList<quint16>> &filters,
                                        const QMap<quint16, QByteArray> &universeData,
                                        QList<quint16> *dropped = nullptr,
                                        bool dropUnmapped = true);

    // ============ 统计 ============
    
    quint64 totalPacketsSent() const { return m_totalPacketsSent; }
    
    // ============ 子组件访问 (供高级用法) ============
    
    ArtNetSender *artNetSender() const { return m_artNetSender; }
    /// 单端口模式下的串口发送器；多端口模式请使用 hasOpenDmxPort()/failedDmxPorts()。
    Dmx512Sender *dmx512Sender() const { return m_dmxSender; }
    
signals:
    void allStarted();
    void allStopped();
    void targetStatusChanged(int id, OutputType type, bool enabled, const QString &info);
    void errorOccurred(int id, OutputType type, const QString &error);

    /// 无串口导致的 Art-Net 回退状态变化
    void dmxDegradeChanged(bool degraded, const QString &ip, quint16 port);
    
private:
    // 目标内部结构
    struct Target {
        int id;
        OutputTargetConfig config;
        bool active = false; // 当前是否实际启动了底层组件
    };
    
    bool matchUniverse(const Target &t, quint16 universe) const;
    // 多端口模式：按每路绑定的 Universe 更新缓存并一次性同相位提交。
    void commitDmxMulti(const QMap<quint16, QByteArray> &universeData);
    void rebuildDmxSlots();
    
    ArtNetSender *m_artNetSender = nullptr;
    Dmx512Sender *m_dmxSender = nullptr;
    QList<NpuSink*> m_npuSinks;   // NPU 协议输出 (可多实例, 对应不同目标集)

    // 多端口 DMX512：>=2 路时启用 DmxSyncGroup（每路一个独立线程）
    DmxSyncGroup m_dmxGroup;
    bool m_dmxMulti = false;
    QList<int> m_dmxTargetIds;          // 槽位 -> targetId
    QList<QList<quint16>> m_dmxFilters; // 槽位 -> Universe 过滤
    QVector<QByteArray> m_dmxCache;     // 槽位 -> 最近一帧（保持未匹配端口不闪断）
    // 未绑定 Universe（-1 不过滤）的轮转游标：串口一帧只能承载一个 Universe，
    // 每个节拍推进一格，使节目中的全部 Universe 都能依次输出到该端口
    QVector<int> m_dmxCursor;           // 槽位 -> 下一个 Universe 序号
    int m_dmxSingleCursor = 0;          // 单端口模式游标
    QStringList m_dmxFailedPorts;

    // 硬件不足降级
    DmxDegradePolicy m_dmxDegrade;
    bool m_dmxDegraded = false;
    int m_dmxFallbackTargetId = -1;
    QList<quint16> m_dmxDropped;                 // 最近一帧被丢弃的 Universe
    
    QList<Target> m_targets;
    mutable QMutex m_mutex;
    bool m_running = false;
    int m_nextTargetId = 1;
    quint64 m_totalPacketsSent = 0;
};

#endif // OUTPUT_MANAGER_H

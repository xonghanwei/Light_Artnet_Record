// OutputManager.cpp
#include "OutputManager.h"
#include "../core/Logger.h"
#include "../protocol/sinks/NpuSink.h"
#include <QSet>
#include <iterator>

// 未绑定 Universe（encodedUniverse=-1，即不过滤）的 DMX 端口取数：
// 物理串口一帧只能承载一个 Universe，因此不能像 Art-Net 那样整帧扇出；
// 按 Universe 升序轮转，每个节拍推进一格，保证节目中的全部 Universe
// 都会依次输出到该端口，而不是固定只发其中一个。
static quint16 rotateUnboundUniverse(const QMap<quint16, QByteArray> &universeData,
                                      int &cursor) {
    const int count = universeData.size();
    if (count <= 0) return 0;
    if (cursor < 0 || cursor >= count) cursor = 0;
    auto it = universeData.constBegin();
    std::advance(it, cursor);
    const quint16 chosen = it.key();
    cursor = (cursor + 1) % count;
    return chosen;
}

QList<int> OutputManager::planDmxAssignment(const QList<QList<quint16>> &filters,
                                            const QMap<quint16, QByteArray> &universeData,
                                            QList<quint16> *dropped, bool dropUnmapped)
{
    QList<int> plan;
    plan.reserve(filters.size());
    for (int i = 0; i < filters.size(); ++i) plan.append(-1);

    QSet<quint16> used;
    // 已绑定端口优先领取自己的 Universe
    for (int i = 0; i < filters.size(); ++i) {
        if (filters.at(i).isEmpty()) continue;
        for (const quint16 u : filters.at(i)) {
            if (universeData.contains(u)) {
                plan[i] = int(u);
                used.insert(u);
                break;
            }
        }
    }
    // 未绑定端口按 Universe 升序领取剩余；不足的部分丢弃（不轮转）
    if (dropUnmapped) {
        for (int i = 0; i < filters.size(); ++i) {
            if (!filters.at(i).isEmpty()) continue;
            for (auto it = universeData.constBegin(); it != universeData.constEnd(); ++it) {
                if (!used.contains(it.key())) {
                    plan[i] = int(it.key());
                    used.insert(it.key());
                    break;
                }
            }
        }
    }
    if (dropped) {
        dropped->clear();
        if (dropUnmapped) {
            for (auto it = universeData.constBegin(); it != universeData.constEnd(); ++it) {
                if (!used.contains(it.key())) dropped->append(it.key());
            }
        }
    }
    return plan;
}

OutputManager::OutputManager(QObject *parent)
    : QObject(parent) {
    m_artNetSender = new ArtNetSender(this);
    m_dmxSender = new Dmx512Sender(this);
}

OutputManager::~OutputManager() {
    stop();
}

bool OutputManager::start() {
    if (m_running) return true;

    m_dmxDegraded = false;
    m_dmxFallbackTargetId = -1;
    m_dmxDropped.clear();
    
    bool anyArtNet = false;
    bool anyDmx = false;
    bool anyNpu = false;
    
    for (const auto &t : m_targets) {
        if (!t.config.enabled) continue;
        switch (t.config.type) {
            case OutputType::ArtNet:  anyArtNet = true; break;
            case OutputType::DMX512:  anyDmx = true; break;
            case OutputType::Npu:     anyNpu = true; break;
        }
    }
    
    // 启动 ArtNetSender (只需启动一次, 它管理多个 target)
    if (anyArtNet) {
        if (!m_artNetSender->start()) {
            LOG_ERROR("ArtNetSender 启动失败");
            return false;
        }
        
        // 注册 ArtNet targets
        for (auto &t : m_targets) {
            if (!t.config.enabled || t.config.type != OutputType::ArtNet) continue;
            m_artNetSender->addTarget(t.config.artNetIp, t.config.artNetPort, 
                                      t.config.filterUniverses);
            t.active = true;
        }
    }
    
    // 启动 DMX512：1 路走兼容的 Dmx512Sender；>=2 路走 DmxSyncGroup（每路独立线程同相位提交）
    if (anyDmx) {
        rebuildDmxSlots();
        if (m_dmxFilters.size() <= 1) {
            m_dmxMulti = false;
            m_dmxSingleCursor = 0;
            for (auto &t : m_targets) {
                if (!t.config.enabled || t.config.type != OutputType::DMX512) continue;
                if (!m_dmxSender->open(t.config.dmxPortName, t.config.dmxBaudRate)) {
                    LOG_ERROR(QString("DMX512 串口打开失败: %1").arg(t.config.dmxPortName));
                    emit errorOccurred(t.id, OutputType::DMX512,
                        QString("无法打开串口 %1").arg(t.config.dmxPortName));
                } else {
                    t.active = true;
                }
                break;
            }
        } else {
            m_dmxMulti = true;
            QStringList names;
            qint32 baud = 250000;
            bool baudSet = false;
            for (const auto &t : m_targets) {
                if (!t.config.enabled || t.config.type != OutputType::DMX512) continue;
                names.append(t.config.dmxPortName);
                if (!baudSet) { baud = t.config.dmxBaudRate; baudSet = true; }
            }
            m_dmxFailedPorts = m_dmxGroup.start(names, baud, 0);
            for (int slot = 0; slot < m_dmxTargetIds.size(); ++slot) {
                for (auto &t : m_targets) {
                    if (t.id == m_dmxTargetIds.at(slot)) {
                        t.active = m_dmxGroup.isOpen(slot);
                        if (!t.active) {
                            emit errorOccurred(t.id, OutputType::DMX512,
                                QString("无法打开串口 %1").arg(t.config.dmxPortName));
                        }
                        break;
                    }
                }
            }
        }
    }

    // ===== DMX512 硬件不足降级 =====
    if (anyDmx) {
        const int openPorts = openDmxPortCount();
        if (openPorts == 0 && m_dmxDegrade.enabled) {
            // 没有任何串口可用: 自动改用 Art-Net 输出 (默认 255.255.255.255:8000)
            if (!m_artNetSender->isRunning() && !m_artNetSender->start()) {
                LOG_ERROR(QStringLiteral("DMX512 无可用串口, Art-Net 回退启动失败"));
            } else {
                m_dmxFallbackTargetId = m_artNetSender->addTarget(
                    m_dmxDegrade.fallbackIp, m_dmxDegrade.fallbackPort, {});
                m_dmxDegraded = (m_dmxFallbackTargetId > 0);
                if (m_dmxDegraded) {
                    LOG_WARN(QString("DMX512 无可用串口, 已降级为 Art-Net 输出 %1:%2")
                                 .arg(m_dmxDegrade.fallbackIp)
                                 .arg(m_dmxDegrade.fallbackPort));
                    emit dmxDegradeChanged(true, m_dmxDegrade.fallbackIp,
                                           m_dmxDegrade.fallbackPort);
                }
            }
        } else if (openPorts > 0 && openPorts < m_dmxFilters.size()) {
            LOG_WARN(QString("DMX512 串口不足 (%1/%2), 未映射 Universe 将不输出")
                         .arg(openPorts).arg(m_dmxFilters.size()));
        }
    }

    // 启动 NPU Sink (和 ArtNet 一样: 一个实例, 多个 target)
    if (anyNpu) {
        NpuSink *npuSink = new NpuSink();
        ConnectionParams npuParams;
        for (const auto &t : m_targets) {
            if (!t.config.enabled || t.config.type != OutputType::Npu) continue;
            for (const quint16 universe : t.config.filterUniverses) {
                if (!npuParams.filterUniverses.contains(universe))
                    npuParams.filterUniverses.append(universe);
            }
        }
        if (!npuSink->start(npuParams)) {
            LOG_ERROR("NPU Sink 启动失败");
            delete npuSink;
        } else {
            for (auto &t : m_targets) {
                if (!t.config.enabled || t.config.type != OutputType::Npu) continue;
                npuSink->addTarget(t.config.artNetIp, t.config.artNetPort);
                t.active = true;
            }
            m_npuSinks.append(npuSink);
        }
    }
    
    m_running = true;
    LOG_INFO(QString("OutputManager 已启动 (%1 个目标活跃)")
        .arg(enabledTargetCount()));
    emit allStarted();
    
    return true;
}

void OutputManager::stop() {
    if (!m_running) return;
    
    m_running = false;
    
    m_artNetSender->clearTargets();
    m_artNetSender->stop();
    
    m_dmxSender->close();
    if (m_dmxGroup.isRunning()) {
        m_dmxGroup.stop();
    }
    m_dmxMulti = false;
    m_dmxTargetIds.clear();
    m_dmxFilters.clear();
    m_dmxCache.clear();
    m_dmxCursor.clear();
    m_dmxSingleCursor = 0;
    m_dmxDegraded = false;
    m_dmxFallbackTargetId = -1;
    m_dmxDropped.clear();
    m_dmxFailedPorts.clear();
    
    for (auto *sink : m_npuSinks) {
        sink->stop();
        delete sink;
    }
    m_npuSinks.clear();
    
    for (auto &t : m_targets) t.active = false;
    
    LOG_INFO("OutputManager 已停止");
    emit allStopped();
}

int OutputManager::enabledTargetCount() const {
    int count = 0;
    for (const auto &t : m_targets) {
        if (t.config.enabled) count++;
    }
    return count;
}

int OutputManager::addArtNetTarget(const QString &ip, quint16 port,
                                    const QList<quint16> &filterUniverses) {
    OutputTargetConfig cfg;
    cfg.type = OutputType::ArtNet;
    cfg.artNetIp = ip;
    cfg.artNetPort = port;
    cfg.filterUniverses = filterUniverses;
    return addTarget(cfg);
}

int OutputManager::addDmx512Target(const QString &portName, qint32 baudRate,
                                   const QList<quint16> &filterUniverses) {
    OutputTargetConfig cfg;
    cfg.type = OutputType::DMX512;
    cfg.dmxPortName = portName;
    cfg.dmxBaudRate = baudRate;
    cfg.filterUniverses = filterUniverses;
    return addTarget(cfg);
}

int OutputManager::addTarget(const OutputTargetConfig &config) {
    QMutexLocker locker(&m_mutex);
    
    Target t;
    t.id = m_nextTargetId++;
    t.config = config;
    t.active = false;
    
    m_targets.append(t);
    
    LOG_INFO(QString("输出目标已添加 [#%1] type=%2 %3")
        .arg(t.id)
        .arg(config.type == OutputType::ArtNet ? "ArtNet" : "DMX512")
        .arg(config.type == OutputType::ArtNet 
             ? QString("%1:%2").arg(config.artNetIp).arg(config.artNetPort)
             : config.dmxPortName));
    
    return t.id;
}

bool OutputManager::removeTarget(int targetId) {
    QMutexLocker locker(&m_mutex);
    for (int i = 0; i < m_targets.size(); ++i) {
        if (m_targets[i].id == targetId) {
            m_targets.removeAt(i);
            return true;
        }
    }
    return false;
}

void OutputManager::enableTarget(int targetId, bool enable) {
    QMutexLocker locker(&m_mutex);
    for (auto &t : m_targets) {
        if (t.id == targetId) {
            t.config.enabled = enable;
            break;
        }
    }
}

void OutputManager::clearAll() {
    QMutexLocker locker(&m_mutex);
    m_targets.clear();
}

bool OutputManager::matchUniverse(const Target &t, quint16 universe) const {
    if (!t.config.enabled) return false;
    if (t.config.filterUniverses.isEmpty()) return true;
    return t.config.filterUniverses.contains(universe);
}

void OutputManager::sendDmxFrame(quint16 universe, const QByteArray &dmxData) {
    if (!m_running) return;
    
    // ArtNet 转发
    if (m_artNetSender && m_artNetSender->isRunning()) {
        // 降级模式下由 Art-Net 承接全部 DMX 数据; 否则只发匹配的 target
        bool needArtNet = m_dmxDegraded;
        if (!needArtNet) {
            for (const auto &t : m_targets) {
                if (t.config.type == OutputType::ArtNet && matchUniverse(t, universe)) {
                    needArtNet = true;
                    break;
                }
            }
        }
        if (needArtNet) {
            m_artNetSender->sendDmxFrame(universe, dmxData);
            m_totalPacketsSent++;
        }
    }
    
    // DMX512 输出
    if (m_dmxMulti) {
        QMap<quint16, QByteArray> single;
        single.insert(universe, dmxData);
        commitDmxMulti(single);
    } else if (m_dmxSender && m_dmxSender->isOpen()) {
        bool needDmx = false;
        Target *dmxTarget = nullptr;
        for (auto &t : m_targets) {
            if (t.config.type == OutputType::DMX512 && matchUniverse(t, universe)) {
                needDmx = true;
                dmxTarget = &t;
                break;
            }
        }
        if (needDmx && dmxTarget && dmxTarget->active) {
            // DMX512 是一帧 = 一个 Universe 的 512 通道
            m_dmxSender->sendFrame(dmxData);
        }
    }
}

void OutputManager::sendMultipleUniverses(const QMap<quint16, QByteArray> &universeData) {
    if (!m_running) return;

    // ArtNet: 直接 fan-out 全部 (内部有自己的 target filter)
    if (m_artNetSender && m_artNetSender->isRunning()) {
        m_artNetSender->sendMultipleUniverses(universeData);
        m_totalPacketsSent += universeData.size();
    }
    
    // NPU: 逐个 universe 构 LightFrame 发给 NpuSink
    if (!m_npuSinks.isEmpty()) {
        for (auto *sink : m_npuSinks) {
            if (!sink->isRunning()) continue;
            for (auto it = universeData.constBegin(); it != universeData.constEnd(); ++it) {
                LightFrame lf;
                lf.sourceProtocol = ProtocolType::Npu;
                lf.universe = it.key();
                lf.universeRaw = quint8(it.key() & 0xFF);
                lf.dmxData = it.value();
                sink->sendFrame(lf);
                m_totalPacketsSent++;
            }
        }
    }
    
    // DMX512：多端口按各端口绑定的 Universe 取数，一次性同相位提交
    if (m_dmxMulti) {
        commitDmxMulti(universeData);
        return;
    }
    if (m_dmxSender && m_dmxSender->isOpen()) {
        Target *dmxTarget = nullptr;
        for (auto &t : m_targets) {
            if (t.config.type == OutputType::DMX512 && t.active) {
                dmxTarget = &t;
                break;
            }
        }
        if (dmxTarget) {
            // 已绑定(filter 非空): 取 filter 中本帧存在的第一个 Universe
            // 未绑定(-1): 严格模式取升序第一个, 其余丢弃; 兼容模式轮转
            quint16 targetUniverse = 0;
            bool found = false;
            
            if (!dmxTarget->config.filterUniverses.isEmpty()) {
                // 按 filter 顺序找
                for (auto u : dmxTarget->config.filterUniverses) {
                    if (universeData.contains(u)) {
                        targetUniverse = u;
                        found = true;
                        break;
                    }
                }
            } else if (m_dmxDegrade.dropUnmapped) {
                if (!universeData.isEmpty()) {
                    targetUniverse = universeData.firstKey();
                    found = true;
                }
            } else {
                // 未绑定（-1 不过滤）：轮转输出本帧的每一个 Universe
                if (!universeData.isEmpty()) {
                    targetUniverse = rotateUnboundUniverse(universeData, m_dmxSingleCursor);
                    found = true;
                }
            }

            if (m_dmxDegrade.dropUnmapped) {
                // 单口只能承载一个 Universe, 其余域丢弃
                QMutexLocker locker(&m_mutex);
                m_dmxDropped.clear();
                for (auto it = universeData.constBegin(); it != universeData.constEnd(); ++it) {
                    if (!found || it.key() != targetUniverse)
                        m_dmxDropped.append(it.key());
                }
            }
            
            if (found) {
                m_dmxSender->sendFrame(universeData.value(targetUniverse));
            }
        }
    }
}

void OutputManager::rebuildDmxSlots()
{
    m_dmxTargetIds.clear();
    m_dmxFilters.clear();
    m_dmxCache.clear();
    m_dmxCursor.clear();
    m_dmxFailedPorts.clear();
    for (const auto &t : m_targets) {
        if (!t.config.enabled || t.config.type != OutputType::DMX512) continue;
        m_dmxTargetIds.append(t.id);
        m_dmxFilters.append(t.config.filterUniverses);
        m_dmxCache.append(QByteArray(512, '\0'));
        m_dmxCursor.append(0);
    }
}

void OutputManager::commitDmxMulti(const QMap<quint16, QByteArray> &universeData)
{
    if (!m_dmxMulti || !m_dmxGroup.isRunning()) return;

    QMutexLocker locker(&m_mutex);
    if (m_dmxDegrade.dropUnmapped) {
        // 严格映射: 已绑定端口取自己的域; 未绑定端口按升序领取剩余;
        // 端口不足导致的剩余 Universe 直接丢弃, 不再轮转。
        QList<quint16> dropped;
        const QList<int> plan = planDmxAssignment(m_dmxFilters, universeData, &dropped, true);
        m_dmxDropped = dropped;
        for (int slot = 0; slot < plan.size() && slot < m_dmxCache.size(); ++slot) {
            if (plan.at(slot) >= 0)
                m_dmxCache[slot] = universeData.value(quint16(plan.at(slot)));
        }
    } else {
        m_dmxDropped.clear();
        for (int slot = 0; slot < m_dmxFilters.size(); ++slot) {
            const QList<quint16> &filter = m_dmxFilters.at(slot);
            quint16 chosen = 0;
            bool found = false;
            if (!filter.isEmpty()) {
                // 每路只取自己绑定的 Universe
                for (const quint16 universe : filter) {
                    if (universeData.contains(universe)) {
                        chosen = universe;
                        found = true;
                        break;
                    }
                }
            } else if (!universeData.isEmpty()) {
                // 未绑定（-1 不过滤）：轮转输出本帧的每一个 Universe
                chosen = rotateUnboundUniverse(universeData, m_dmxCursor[slot]);
                found = true;
            }
            if (found) {
                m_dmxCache[slot] = universeData.value(chosen);
            }
        }
    }
    // 未匹配到新数据的端口重发上一帧，避免被同一节拍清空
    m_dmxGroup.commit(m_dmxCache, DmxSyncGroup::nowUs() + 1500);
}

bool OutputManager::hasOpenDmxPort() const
{
    return openDmxPortCount() > 0;
}

int OutputManager::openDmxPortCount() const
{
    if (m_dmxMulti) {
        int open = 0;
        for (int slot = 0; slot < m_dmxTargetIds.size(); ++slot) {
            if (m_dmxGroup.isOpen(slot)) ++open;
        }
        return open;
    }
    return (m_dmxSender && m_dmxSender->isOpen()) ? 1 : 0;
}

void OutputManager::setDmxDegradePolicy(const DmxDegradePolicy &policy)
{
    m_dmxDegrade = policy;
    if (m_dmxDegrade.fallbackPort == 0) m_dmxDegrade.fallbackPort = 8000;
    if (m_dmxDegrade.fallbackIp.isEmpty())
        m_dmxDegrade.fallbackIp = QStringLiteral("255.255.255.255");
}

QList<quint16> OutputManager::lastDroppedUniverses() const
{
    QMutexLocker locker(&m_mutex);
    return m_dmxDropped;
}

void OutputManager::setDmxBackupPort(quint16 port)
{
    m_dmxDegrade.fallbackPort = port > 0 ? port : 8000;
}


QList<OutputManager::DmxPortStatus> OutputManager::dmxPortStatuses() const
{
    QList<DmxPortStatus> result;
    if (!m_running) return result;

    QMutexLocker locker(&m_mutex);
    if (m_dmxMulti) {
        // 多端口模式: 每槽位对应一个 worker 线程与串口
        for (int slot = 0; slot < m_dmxTargetIds.size(); ++slot) {
            DmxPortStatus st;
            for (const auto &t : m_targets) {
                if (t.id == m_dmxTargetIds.at(slot)) {
                    st.port = t.config.dmxPortName;
                    break;
                }
            }
            st.open = m_dmxGroup.isOpen(slot);
            st.framesSent = m_dmxGroup.framesSent(slot);
            const QList<quint16> filter = m_dmxFilters.value(slot);
            st.boundUniverse = filter.isEmpty() ? -1 : int(filter.first());
            result.append(st);
        }
        return result;
    }

    // 单端口模式: 仅在配置了 DMX512 目标时返回 1 条
    for (const auto &t : m_targets) {
        if (!t.config.enabled || t.config.type != OutputType::DMX512) continue;
        DmxPortStatus st;
        st.port = (m_dmxSender && m_dmxSender->isOpen())
                      ? m_dmxSender->portName() : t.config.dmxPortName;
        st.open = m_dmxSender && m_dmxSender->isOpen();
        st.framesSent = m_dmxSender ? m_dmxSender->totalSentFrames() : 0;
        st.boundUniverse = t.config.filterUniverses.isEmpty()
                               ? -1 : int(t.config.filterUniverses.first());
        result.append(st);
        break;
    }
    return result;
}

void OutputManager::blackout()
{
    if (!m_running) return;

    // 各协议自己组包并负责目标/Universe 扇出
    if (m_artNetSender && m_artNetSender->isRunning())
        m_artNetSender->blackout();

    for (auto *sink : m_npuSinks) {
        if (sink && sink->isRunning()) sink->blackout();
    }







    // DMX512 覆盖全部串口; 清空缓存, 避免下一帧未匹配端口恢复旧值
    if (m_dmxMulti) {
        QMutexLocker locker(&m_mutex);
        for (auto &cache : m_dmxCache)
            cache = QByteArray(ArtNet::DMX_CHANNEL_COUNT, '\0');
        m_dmxGroup.blackout();
    } else if (m_dmxSender && m_dmxSender->isOpen()) {
        m_dmxSender->blackout();
    }
}

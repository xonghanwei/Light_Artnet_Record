// ArtNetSdk.cpp — 第三方 SDK 实现 (无 Qt Widgets 依赖)
#include "ArtNetSdk.h"

#include "core/Common.h"
#include "core/Logger.h"
#include "fileformat/FileFormatFactory.h"
#include "fileformat/ArtRecWriter.h"
#include "fileformat/FileFormatFactory.h"
#include "fileformat/IFrameFile.h"
#include "output/OutputManager.h"
#include "sync/ISyncClock.h"
#include "sync/SyncClockFactory.h"
#include "sync/SyncTypes.h"
#include "sync/clocks/ExternalTimecodeClock.h"
#include "sync/midi/IMidiInput.h"
#include "sync/midi/MidiInputFactory.h"

#include <QString>
#include <QStringList>
#include <QByteArray>
#include <QMap>
#include <QList>
#include <QFile>
#include <QFileInfo>
#include <QDir>
#include <QObject>
#include <QMetaObject>
#include <QUdpSocket>
#include <QTimer>
#include <QElapsedTimer>
#include <QHostAddress>
#include <QThread>
#include <QSet>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
#include <cmath>
#include <cstring>
#include <limits>

// 播放列表条目的素材关联 (与 playlist 一一对应)
// 时间码报文中的 material / materialIndex 指的是素材, 必须经关联表映射到灯光文件
struct MaterialSlot {
    QString material;       // 素材名 (UTF-8, 可空)
    int materialIndex = -1; // 素材库顺序索引 (-1 = 未提供)
};

struct ArtNetSdk {
    OutputManager *out = nullptr;

    // 回放
    IFrameFileReader *reader = nullptr;
    bool playbackOpen = false;
    bool playbackPaused = false;    // 1.1: 暂停帧输出
    qint64 currentFrame = -1;
    quint64 framesSent = 0;
    qint64 tcOffsetUs = 0;          // 外部时间码基准偏移
    ISyncClock *listener = nullptr;  // 内建时间码监听
    QSet<quint16> playbackUniverseFilter;  // 1.5: 回放输出过滤; 空 = 全部 Universe

    // 1.2 传输控制
    int transport = 0;              // 0=停止 1=播放 2=暂停
    qint64 mediaUs = 0;             // 当前媒体位置 (微秒, 不含偏移)
    qint64 playStartUs = 0;         // 本次起播位置
    QTimer *playTimer = nullptr;    // 内部时钟播放 (无外部时间码时)
    QElapsedTimer playElapsed;

    // 录制
    ArtRecWriter writer;
    bool recording = false;
    bool hasDmxTarget = false;      // 是否配置过 DMX512 目标
    qint64 recordIndex = 0;
    qint64 firstTsUs = 0;
    qint64 lastTsUs = 0;
    int recordFps = 30;
    QList<UniverseEntry> recordUniverses;

    // 冻结版 (v2) 录制
    IFrameFileWriter *v2Writer = nullptr;
    bool recordingV2 = false;
    bool v2TimecodeHasFrames = false;

    // 1.2 多节目播放列表
    QList<QString> playlist;
    int playlistCurrent = -1;
    // 1.3 灯光文件 ↔ 素材文件关联表 (与 playlist 同序一一对应)
    QList<MaterialSlot> materials;
    QString materialMapPath;        // 关联表文件; 非空时播放列表变动自动保存

    // 1.2 协议触发 (LATRIG UDP / MIDI Program Change)
    QMap<int, int> triggerMap;          // code -> playlist index
    QUdpSocket *triggerUdp = nullptr;
    IMidiInput *triggerMidiIn = nullptr; // 跨平台 MIDI 输入 (WinMM / ALSA)
    QObject *triggerMidiBridge = nullptr; // 回调投递载体 (Qt 线程, 销毁后丢弃挂起投递)

    QString error;

    // 1.6 统一错误回调
    AnsErrorCallback errorCb = nullptr;
    void *errorCbUser = nullptr;
    // 1.7 统一消息回调 (含 WARNING)
    AnsMessageCallback msgCb = nullptr;
    void *msgCbUser = nullptr;
};

static QString g_selftestText;

// 统一消息上报: ERROR 写 ans_last_error + 旧错误回调; WARNING 仅日志 + 消息回调
static void reportMessage(ArtNetSdk *s, int level, int code, const QString &e) {
    if (!s) return;
    const QByteArray utf8 = e.toUtf8();
    if (level == ANS_SEV_ERROR) {
        s->error = e;
        if (s->errorCb) s->errorCb(code, utf8.constData(), s->errorCbUser);
    } else {
        LOG_WARN(e);
    }
    if (s->msgCb) s->msgCb(level, code, utf8.constData(), s->msgCbUser);
}

// 统一错误上报: 写 ans_last_error, 并回调宿主 (若已注册)
static void reportError(ArtNetSdk *s, int code, const QString &e) {
    reportMessage(s, ANS_SEV_ERROR, code, e);
}

// 边界回退 / 忽略非法项的警告 (不返回 -1, 不写 ans_last_error)
static void reportWarning(ArtNetSdk *s, int code, const QString &e) {
    reportMessage(s, ANS_SEV_WARNING, code, e);
}

static void setErr(ArtNetSdk *s, const QString &e) {
    reportError(s, ANS_ERR_GENERIC, e);
}

// ---- 边界校验辅助 ----
static bool validIpv4(const QString &ip) {
    QHostAddress addr;
    return addr.setAddress(ip) && addr.protocol() == QAbstractSocket::IPv4Protocol;
}

// 端口: >65535 警告并回退默认; <=0 按既有约定取默认 (不警告)
static int sanitizePort(ArtNetSdk *sdk, int port, int def, const QString &what) {
    if (port > 65535) {
        reportWarning(sdk, ANS_ERR_UDP_ADDRESS,
                      QStringLiteral("%1 端口 %2 越界, 回退默认 %3")
                          .arg(what).arg(port).arg(def));
        return def;
    }
    return port > 0 ? port : def;
}

static QString qs(const char *utf8) {
    return utf8 ? QString::fromUtf8(utf8) : QString();
}

// 回放文件访问辅助 (抽象 reader 为空时回退默认值)
static quint16 playbackFrameRate(const ArtNetSdk *sdk) {
    return (sdk && sdk->reader) ? sdk->reader->meta().frameRate : quint16(30);
}

static qint64 playbackFrameCount(const ArtNetSdk *sdk) {
    return (sdk && sdk->reader) ? sdk->reader->frameCount() : 0;
}

// 有效帧率: 0=文件帧率, 2997=29.97, 5994=59.94
static double effectiveFps(ArtNetSdk *sdk, int fps) {
    double f = double(fps);
    if (f == 2997.0) f = 29.97;
    else if (f == 5994.0) f = 59.94;
    if (f <= 0) {
        const int hf = int(playbackFrameRate(sdk));
        f = (hf == 2997) ? 29.97 : (hf == 5994 ? 59.94 : double(hf));
    }
    if (f <= 0) f = 30.0;
    return f;
}

// 读取指定帧并回填时间戳 / 端点数据
static bool readPlaybackFrame(ArtNetSdk *sdk, qint64 frame,
                              qint64 *timestampUs,
                              QMap<int, QByteArray> *endpointData) {
    if (!sdk || !sdk->reader) return false;
    QVector<RecordFrame> frames;
    if (sdk->reader->readFrames(frame, 1, frames) != 1) return false;
    if (timestampUs) *timestampUs = frames.at(0).timestampUs;
    if (endpointData) *endpointData = frames.at(0).endpointData;
    return true;
}

// 把一帧的 Universe 数据写入所有匹配输出
// 整帧一次性提交: 多端口只需一次 commitDmxMulti, 各端口按同一 targetUs 对齐起发
static void emitUniverseMap(ArtNetSdk *sdk, const QMap<int, QByteArray> &universeData) {
    if (!sdk || !sdk->reader) return;
    const QList<Endpoint> &eps = sdk->reader->endpoints();
    QMap<quint16, QByteArray> encoded;
    for (auto it = universeData.constBegin(); it != universeData.constEnd(); ++it) {
        quint16 uni = 0;
        if (it.key() >= 0 && it.key() < eps.size())
            uni = eps.at(it.key()).artNetEncoded();
        // 1.5: 回放输出按 Universe 过滤; 空集合保持全输出行为
        if (!sdk->playbackUniverseFilter.isEmpty()
            && !sdk->playbackUniverseFilter.contains(uni)) {
            continue;
        }
        encoded.insert(uni, it.value());
    }
    sdk->out->sendMultipleUniverses(encoded);
}

// 按绝对时间码定位并输出对应帧
// 返回: 0 已发送; 1 忽略 (偏移前/重复帧); -1 失败
static int sendFrameAt(ArtNetSdk *sdk, qint64 timestampUs, int fps) {
    if (!sdk || !sdk->playbackOpen) {
        setErr(sdk, QStringLiteral("尚未打开录制文件"));
        return -1;
    }
    if (sdk->playbackPaused) return 1;   // 暂停: 抑制发帧, 当前位置不变
    const qint64 rel = timestampUs - sdk->tcOffsetUs;
    if (rel < 0) return 1;   // 时间码还没进入文件范围
    sdk->mediaUs = rel;

    const double f = effectiveFps(sdk, fps);
    qint64 frame = qint64(std::floor(double(rel) * f / 1000000.0 + 0.5));
    const qint64 total = playbackFrameCount(sdk);
    if (total > 0) frame = qBound<qint64>(0, frame, total - 1);
    // v2 文件按逐帧显式时间码定位; v1 保持原有帧号换算行为不变
    if (sdk->reader && sdk->reader->meta().version >= 0x0200) {
        const qint64 byTc = sdk->reader->findFrameByTimecode(rel);
        if (byTc >= 0) frame = byTc;
    }
    if (frame == sdk->currentFrame) return 1;

    qint64 tsUs = 0;
    QMap<int, QByteArray> universeData;
    if (!readPlaybackFrame(sdk, frame, &tsUs, &universeData)) {
        setErr(sdk, QStringLiteral("读取帧 %1 失败").arg(frame));
        return -1;
    }

    emitUniverseMap(sdk, universeData);
    sdk->currentFrame = frame;
    ++sdk->framesSent;
    return 0;
}

// 顺序推进: 目标帧前进且跨度有限时只读不提交中间帧, 只提交最后一帧
// 返回: 0 已发送; 1 忽略; -1 失败
static int advanceTo(ArtNetSdk *sdk, qint64 timestampUs, int fps) {
    if (!sdk || !sdk->playbackOpen) {
        setErr(sdk, QStringLiteral("尚未打开录制文件"));
        return -1;
    }
    if (sdk->playbackPaused) return 1;   // 暂停: 抑制发帧, 当前位置不变
    const qint64 rel = timestampUs - sdk->tcOffsetUs;
    if (rel < 0) return 1;
    sdk->mediaUs = rel;

    const double f = effectiveFps(sdk, fps);
    qint64 frame = qint64(std::floor(double(rel) * f / 1000000.0 + 0.5));
    const qint64 total = playbackFrameCount(sdk);
    if (total > 0) frame = qBound<qint64>(0, frame, total - 1);
    // v2 文件按逐帧显式时间码定位; v1 保持原有帧号换算行为不变
    if (sdk->reader && sdk->reader->meta().version >= 0x0200) {
        const qint64 byTc = sdk->reader->findFrameByTimecode(rel);
        if (byTc >= 0) frame = byTc;
    }
    if (frame == sdk->currentFrame) return 1;

    // 未起播、回退或跨度过大: 走一次定位
    constexpr qint64 kMaxSequential = 120;
    if (sdk->currentFrame < 0 || frame < sdk->currentFrame
        || frame - sdk->currentFrame > kMaxSequential) {
        return sendFrameAt(sdk, timestampUs, fps);
    }

    // 顺序推进: 一次批量读从当前位置到目标帧, 只提交最后一帧
    QVector<RecordFrame> frames;
    const qint64 from = sdk->currentFrame + 1;
    if (sdk->reader->readFrames(from, frame - from + 1, frames) <= 0 || frames.isEmpty()) {
        setErr(sdk, QStringLiteral("顺序读取帧 %1 失败").arg(frame));
        return -1;
    }

    emitUniverseMap(sdk, frames.last().endpointData);
    sdk->currentFrame = frame;
    ++sdk->framesSent;
    return 0;
}

extern "C" {

ANS_API const char* ans_version(void) { return "1.9.0"; }
ANS_API const char* ans_qt_version(void) { return qVersion(); }

ANS_API ArtNetSdk* ans_create(void) {
    auto *s = new ArtNetSdk;
    s->out = new OutputManager;
    // 输出目标运行期错误 → 统一错误回调
    QObject::connect(s->out, &OutputManager::errorOccurred, s->out,
                     [s](int id, OutputType type, const QString &error) {
        reportError(s, ANS_ERR_OUTPUT,
                    QStringLiteral("输出目标 %1 (类型 %2): %3")
                        .arg(id).arg(int(type)).arg(error));
    });
    return s;
}

ANS_API void ans_destroy(ArtNetSdk* sdk) {
    if (!sdk) return;
    ans_stop_timecode_listener(sdk);
    ans_stop_trigger_listener(sdk);   // 关闭 UDP/MIDI 触发监听, 释放投递载体
    if (sdk->recording) {
        sdk->writer.finalize(sdk->recordIndex,
                             sdk->lastTsUs > sdk->firstTsUs
                                 ? sdk->lastTsUs - sdk->firstTsUs : 0);
    }
    if (sdk->recordingV2) {
        if (sdk->v2Writer) {
            sdk->v2Writer->finalize();
            sdk->v2Writer->close();
            delete sdk->v2Writer;
            sdk->v2Writer = nullptr;
        }
        sdk->recordingV2 = false;
    }
    if (sdk->playTimer) {
        sdk->playTimer->stop();
        delete sdk->playTimer;
        sdk->playTimer = nullptr;
    }
    if (sdk->reader) {
        sdk->reader->close();
        delete sdk->reader;
        sdk->reader = nullptr;
    }
    if (sdk->out) {
        sdk->out->stop();
        delete sdk->out;
    }
    delete sdk;
}

ANS_API const char* ans_last_error(ArtNetSdk* sdk) {
    static QByteArray buf;
    buf = sdk ? sdk->error.toUtf8() : QByteArray("invalid sdk handle");
    return buf.constData();
}

ANS_API int ans_set_error_callback(ArtNetSdk* sdk, AnsErrorCallback cb, void* user) {
    if (!sdk) return -1;
    sdk->errorCb = cb;
    sdk->errorCbUser = user;
    return 0;
}

ANS_API int ans_set_message_callback(ArtNetSdk* sdk, AnsMessageCallback cb, void* user) {
    if (!sdk) return -1;
    sdk->msgCb = cb;
    sdk->msgCbUser = user;
    return 0;
}

/* ================= 输出 ================= */

ANS_API int ans_add_artnet_target(ArtNetSdk* sdk, const char* ip, int port) {
    if (!sdk || !sdk->out) return -1;
    if (!ip || !*ip) {
        reportError(sdk, ANS_ERR_UDP_ADDRESS, QStringLiteral("Art-Net 目标 IP 为空"));
        return -1;
    }
    QString addr = qs(ip);
    if (!validIpv4(addr)) {
        reportWarning(sdk, ANS_ERR_UDP_ADDRESS,
                      QStringLiteral("非法 Art-Net 目标 IP: %1, 回退广播 255.255.255.255")
                          .arg(addr));
        addr = QStringLiteral("255.255.255.255");
    }
    const int prt = sanitizePort(sdk, port, 6454, QStringLiteral("Art-Net"));
    const int id = sdk->out->addArtNetTarget(addr, quint16(prt));
    if (id <= 0) setErr(sdk, QStringLiteral("添加 Art-Net 目标失败"));
    return id;
}

ANS_API int ans_add_dmx512_target(ArtNetSdk* sdk, const char* portName, int baudRate) {
    if (!sdk || !sdk->out) return -1;
    if (!portName || !*portName) {
        reportError(sdk, ANS_ERR_DMX_PORT, QStringLiteral("DMX 串口名为空"));
        return -1;
    }
    const int id = sdk->out->addDmx512Target(qs(portName), baudRate > 0 ? baudRate : 250000);
    if (id <= 0) setErr(sdk, QStringLiteral("添加 DMX512 目标失败: %1").arg(qs(portName)));
    else sdk->hasDmxTarget = true;
    return id;
}

ANS_API int ans_add_dmx512_target_ex(ArtNetSdk* sdk, const char* portName, int baudRate,
                                     int encodedUniverse) {
    if (!sdk || !sdk->out) return -1;
    if (!portName || !*portName) {
        reportError(sdk, ANS_ERR_DMX_PORT, QStringLiteral("DMX 串口名为空"));
        return -1;
    }
    if (encodedUniverse < -1 || encodedUniverse > 32767) {
        reportError(sdk, ANS_ERR_UNIVERSE,
                    QStringLiteral("Universe 超出 15 位范围: %1").arg(encodedUniverse));
        return -1;
    }
    QList<quint16> filter;
    if (encodedUniverse >= 0) filter.append(quint16(encodedUniverse));
    const int id = sdk->out->addDmx512Target(qs(portName), baudRate > 0 ? baudRate : 250000,
                                             filter);
    if (id <= 0) setErr(sdk, QStringLiteral("添加 DMX512 目标失败: %1").arg(qs(portName)));
    else sdk->hasDmxTarget = true;
    return id;
}

ANS_API int ans_has_capability(const char* name) {
    const QByteArray cap = name ? QByteArray(name) : QByteArray();
    if (cap == "dmx-multi-port" || cap == "dmx-universe-binding"
        || cap == "advance-timecode" || cap == "blackout"
        || cap == "playback-universes" || cap == "playback-pause"
        || cap == "playback-universe-filter"
        || cap == "dmx-port-status"
        || cap == "playlist" || cap == "protocol-trigger"
        || cap == "udp-timecode" || cap == "midi-timecode"
        || cap == "trigger-by-name"
        || cap == "transport-playback" || cap == "seek"
        || cap == "playlist-nav" || cap == "playlist-select-name"
        || cap == "playlist-edit" || cap == "external-input"
        || cap == "material-map" || cap == "dmx-degrade"
        || cap == "error-callback" || cap == "message-callback") {
        return 1;
    }
    return 0;
}

ANS_API void ans_clear_targets(ArtNetSdk* sdk) {
    if (!sdk || !sdk->out) return;
    sdk->out->stop();
    sdk->out->clearAll();
    sdk->hasDmxTarget = false;
}

ANS_API int ans_start_outputs(ArtNetSdk* sdk) {
    if (!sdk || !sdk->out) return -1;
    if (!sdk->out->start()) {
        setErr(sdk, QStringLiteral("输出启动失败"));
        return -1;
    }
    // 串口打开失败不会让 OutputManager::start() 返回 false。
    // 降级策略生效时 (无串口 → Art-Net) 不算启动失败。
    if (sdk->hasDmxTarget && !sdk->out->hasOpenDmxPort()) {
        if (sdk->out->isDmxDegraded()) {
            reportError(sdk, ANS_ERR_DMX_DEGRADED,
                        QStringLiteral("无可用 DMX512 串口, 已切换到 Art-Net 备用端口 %1")
                            .arg(sdk->out->dmxBackupPort()));
            return 0;
        }
        const QString failed = sdk->out->failedDmxPorts().join(QStringLiteral(", "));
        setErr(sdk, failed.isEmpty()
                        ? QStringLiteral("DMX512 串口打开失败 (端口不存在或被占用?)")
                        : QStringLiteral("DMX512 串口打开失败: %1").arg(failed));
        return -1;
    }
    return 0;
}

ANS_API void ans_stop_outputs(ArtNetSdk* sdk) {
    if (sdk && sdk->out) sdk->out->stop();
}

ANS_API int ans_send_dmx(ArtNetSdk* sdk, int universe, const unsigned char* data, int length) {
    if (!sdk || !sdk->out || !data) return -1;
    const int n = qBound(0, length, 512);
    sdk->out->sendDmxFrame(quint16(universe & 0x7FFF),
                           QByteArray(reinterpret_cast<const char*>(data), n));
    return 0;
}

ANS_API unsigned long long ans_packets_sent(ArtNetSdk* sdk) {
    return (sdk && sdk->out) ? sdk->out->totalPacketsSent() : 0ULL;
}

ANS_API int ans_dmx_port_status(ArtNetSdk* sdk, int index, AnsDmxPortStatus* out) {
    if (!sdk || !sdk->out) return -1;
    const QList<OutputManager::DmxPortStatus> list = sdk->out->dmxPortStatuses();
    if (!out) return int(list.size());
    if (index < 0 || index >= list.size()) return -1;
    const OutputManager::DmxPortStatus &st = list.at(index);
    const QByteArray name = st.port.toUtf8();
    std::strncpy(out->port, name.constData(), sizeof(out->port) - 1);
    out->port[sizeof(out->port) - 1] = '\0';
    out->open = st.open ? 1 : 0;
    out->framesSent = (long long)st.framesSent;
    out->boundUniverse = st.boundUniverse;
    return 0;
}

ANS_API int ans_dmx_output_mode(ArtNetSdk* sdk) {
    if (!sdk || !sdk->out) return -1;
    if (!sdk->out->isRunning()) return ANS_DMX_MODE_NORMAL;
    if (sdk->out->isDmxDegraded()) return ANS_DMX_MODE_ARTNET_FALLBACK;
    const int total = sdk->out->dmxPortCount();
    if (total > 0 && sdk->out->openDmxPortCount() < total) return ANS_DMX_MODE_PARTIAL;
    return ANS_DMX_MODE_NORMAL;
}

ANS_API int ans_set_dmx_degrade(ArtNetSdk* sdk, const char* fallbackIp,
                                int fallbackPort, int enabled) {
    if (!sdk || !sdk->out) return -1;
    OutputManager::DmxDegradePolicy p = sdk->out->dmxDegradePolicy();
    p.enabled = (enabled != 0);
    p.fallbackIp = (fallbackIp && *fallbackIp)
                       ? qs(fallbackIp)
                       : QStringLiteral("255.255.255.255");
    if (!validIpv4(p.fallbackIp)) {
        reportWarning(sdk, ANS_ERR_UDP_ADDRESS,
                      QStringLiteral("非法降级 IP: %1, 回退广播 255.255.255.255")
                          .arg(p.fallbackIp));
        p.fallbackIp = QStringLiteral("255.255.255.255");
    }
    p.fallbackPort = quint16(sanitizePort(sdk, fallbackPort,
                                          int(sdk->out->dmxBackupPort()),
                                          QStringLiteral("DMX 降级")));
    sdk->out->setDmxDegradePolicy(p);
    return 0;
}

ANS_API int ans_set_dmx_backup_port(ArtNetSdk* sdk, int port) {
    if (!sdk || !sdk->out) return -1;
    sdk->out->setDmxBackupPort(quint16(sanitizePort(sdk, port, 8000,
                                                    QStringLiteral("DMX 备用"))));
    return 0;
}

ANS_API int ans_dmx_backup_port(ArtNetSdk* sdk) {
    if (!sdk || !sdk->out) return -1;
    return int(sdk->out->dmxBackupPort());
}

ANS_API int ans_dmx_degraded_universes(ArtNetSdk* sdk, int* out, int capacity) {
    if (!sdk || !sdk->out) return -1;
    const QList<quint16> list = sdk->out->lastDroppedUniverses();
    if (out && capacity > 0) {
        const int n = qMin(capacity, int(list.size()));
        for (int i = 0; i < n; ++i) out[i] = int(list.at(i));
    }
    return int(list.size());
}

/* ================= 回放 ================= */

// 切换文件/复位时清理传输状态
static void resetTransport(ArtNetSdk *sdk) {
    if (!sdk) return;
    if (sdk->playTimer) sdk->playTimer->stop();
    sdk->transport = ANS_TRANSPORT_STOPPED;
    sdk->mediaUs = 0;
    sdk->playStartUs = 0;
    sdk->playbackPaused = false;
}

ANS_API int ans_open_recording(ArtNetSdk* sdk, const char* path) {
    if (!sdk) return -1;
    if (!path || !*path) {
        reportError(sdk, ANS_ERR_FILE, QStringLiteral("录制文件路径为空"));
        return -1;
    }
    ans_stop_timecode_listener(sdk);
    if (sdk->reader) {
        sdk->reader->close();
        delete sdk->reader;
        sdk->reader = nullptr;
    }
    sdk->playbackOpen = false;

    QString openError;
    IFrameFileReader *reader = FileFormatFactory::instance().openReader(qs(path), &openError);
    if (!reader) {
        reportError(sdk, ANS_ERR_FILE,
                    QStringLiteral("打开录制文件失败: %1 (%2)").arg(qs(path), openError));
        return -1;
    }
    sdk->reader = reader;
    sdk->playbackOpen = true;
    sdk->currentFrame = -1;
    sdk->framesSent = 0;
    resetTransport(sdk);
    sdk->error.clear();
    return 0;
}

ANS_API int ans_set_timecode(ArtNetSdk* sdk, long long timestampUs, int fps) {
    if (!sdk || !sdk->playbackOpen) {
        setErr(sdk, QStringLiteral("尚未打开录制文件"));
        return -1;
    }
    if (timestampUs < 0) { setErr(sdk, QStringLiteral("时间码为负")); return -1; }
    return sendFrameAt(sdk, timestampUs, fps);
}

ANS_API int ans_advance_timecode(ArtNetSdk* sdk, long long timestampUs, int fps) {
    if (!sdk || !sdk->playbackOpen) {
        setErr(sdk, QStringLiteral("尚未打开录制文件"));
        return -1;
    }
    if (timestampUs < 0) { setErr(sdk, QStringLiteral("时间码为负")); return -1; }
    return advanceTo(sdk, qint64(timestampUs), fps);
}

ANS_API int ans_blackout(ArtNetSdk* sdk) {
    if (!sdk || !sdk->out) return -1;
    sdk->out->blackout();
    return 0;
}

ANS_API void ans_set_timecode_offset(ArtNetSdk* sdk, long long offsetUs) {
    if (sdk) sdk->tcOffsetUs = offsetUs;
}

ANS_API int ans_set_timecode_string(ArtNetSdk* sdk, const char* smpte, int fps) {
    if (!sdk || !sdk->playbackOpen) {
        setErr(sdk, QStringLiteral("尚未打开录制文件"));
        return -1;
    }
    if (!smpte || !*smpte) { setErr(sdk, QStringLiteral("时间码字符串为空")); return -1; }

    const QString text = QString::fromLatin1(smpte).trimmed();
    const bool semi = text.contains(';');
    if (!text.contains(':') && !semi) {
        setErr(sdk, QStringLiteral("SMPTE 格式应为 HH:MM:SS:FF"));
        return -1;
    }
    // 丢帧用最后一段的分号标记: "01:00:00;00" → 统一按冒号切分
    QString normalized = text;
    normalized.replace(';', ':');
    const QStringList parts = normalized.split(':');
    if (parts.size() != 4) { setErr(sdk, QStringLiteral("SMPTE 格式应为 HH:MM:SS:FF")); return -1; }

    int v[4] = {0, 0, 0, 0};
    for (int i = 0; i < 4; ++i) {
        bool ok = false;
        v[i] = parts.at(i).toInt(&ok);
        if (!ok) { setErr(sdk, QStringLiteral("SMPTE 字段不是数字: %1").arg(parts.at(i))); return -1; }
    }
    const int hh = v[0], mm = v[1], ss = v[2], ff = v[3];
    const double f = effectiveFps(sdk, fps);
    const int nominal = int(std::lround(f));
    if (hh < 0 || hh > 23 || mm < 0 || mm > 59 || ss < 0 || ss > 59
        || ff < 0 || ff >= nominal) {
        setErr(sdk, QStringLiteral("SMPTE 数值越界: %1").arg(text));
        return -1;
    }

    const bool dropFrame = semi && (qAbs(f - 29.97) < 0.01 || qAbs(f - 59.94) < 0.01);
    qint64 tsUs = 0;
    if (dropFrame) {
        // 29.97/59.94 丢帧计数: 每分钟丢 2/4 帧, 整十分钟不丢
        const int dropPerMin = (nominal >= 60) ? 4 : 2;
        const int totalMinutes = hh * 60 + mm;
        const qint64 frameNumber = qint64(nominal) * (hh * 3600 + mm * 60 + ss) + ff
                                   - dropPerMin * (totalMinutes - totalMinutes / 10);
        tsUs = qint64(std::llround(double(frameNumber) * 1001000000.0 / (nominal * 1000.0)));
    } else {
        const qint64 totalFrames = qint64(hh * 3600 + mm * 60 + ss) * nominal + ff;
        tsUs = qint64(std::llround(double(totalFrames) * 1000000.0 / f));
    }
    return sendFrameAt(sdk, tsUs, fps);
}

ANS_API int ans_set_timecode_frame(ArtNetSdk* sdk, long long frameIndex, int fps) {
    if (!sdk || !sdk->playbackOpen) {
        setErr(sdk, QStringLiteral("尚未打开录制文件"));
        return -1;
    }
    if (frameIndex < 0) { setErr(sdk, QStringLiteral("帧号为负")); return -1; }
    const double f = effectiveFps(sdk, fps);
    const qint64 tsUs = qint64(std::llround(double(frameIndex) * 1000000.0 / f)) + sdk->tcOffsetUs;
    return sendFrameAt(sdk, tsUs, fps);
}

ANS_API int ans_playback_state(ArtNetSdk* sdk) {
    if (!sdk || !sdk->playbackOpen) return 0;
    return (sdk->framesSent > 0 || sdk->listener) ? 2 : 1;
}

ANS_API int ans_playback_info(ArtNetSdk* sdk, AnsPlaybackInfo* info) {
    if (!sdk || !sdk->playbackOpen || !info) {
        setErr(sdk, QStringLiteral("回放未打开或参数为空"));
        return -1;
    }
    const FileMeta &h = sdk->reader->meta();
    info->frameRateX100 = (h.frameRate == 2997) ? 2997
                        : (h.frameRate == 5994) ? 5994 : int(h.frameRate) * 100;
    info->totalFrames = int(h.totalFrames > 0 ? h.totalFrames : sdk->reader->frameCount());
    info->totalDurationUs = qint64(h.totalDurationUs);
    info->universeCount = int(sdk->reader->endpoints().size());
    return 0;
}

ANS_API int ans_playback_universes(ArtNetSdk* sdk, int* encodedOut, int capacity) {
    if (!sdk || !sdk->playbackOpen) {
        setErr(sdk, QStringLiteral("尚未打开录制文件"));
        return -1;
    }
    const QList<Endpoint> &unis = sdk->reader->endpoints();
    const int total = unis.size();
    if (encodedOut != nullptr && capacity > 0) {
        const int count = qMin(total, capacity);
        for (int i = 0; i < count; ++i) {
            encodedOut[i] = int(unis.at(i).artNetEncoded());
        }
    }
    return total;
}

ANS_API int ans_set_playback_universe_filter(ArtNetSdk* sdk,
                                             const int* encodedUniverses, int count) {
    if (!sdk) return -1;
    sdk->playbackUniverseFilter.clear();
    if (encodedUniverses != nullptr && count > 0) {
        for (int i = 0; i < count; ++i) {
            const int encoded = encodedUniverses[i];
            if (encoded < 0 || encoded > 32767) {
                reportWarning(sdk, ANS_ERR_UNIVERSE,
                              QStringLiteral("回放过滤 Universe %1 越界, 已忽略 (合法 0..32767)")
                                  .arg(encoded));
                continue;
            }
            sdk->playbackUniverseFilter.insert(quint16(encoded));
        }
    }
    return 0;
}

ANS_API int ans_clear_playback_universe_filter(ArtNetSdk* sdk) {
    if (!sdk) return -1;
    sdk->playbackUniverseFilter.clear();
    return 0;
}

// 前向声明 (实际定义在文件后部)
static int switchPlaylist(ArtNetSdk *sdk, int index);
static int findPlaylistIndex(ArtNetSdk *sdk, const QString &name);
static int resolveMaterialPlaylistIndex(ArtNetSdk *sdk, const QString &material,
                                        int materialIndex);
static void autoSaveMaterialMap(ArtNetSdk *sdk);

ANS_API int ans_start_timecode_listener(ArtNetSdk* sdk, int source, int param, int fps) {
    if (!sdk || !sdk->playbackOpen) {
        setErr(sdk, QStringLiteral("尚未打开录制文件"));
        return -1;
    }
    if (!sdk->out || !sdk->out->isRunning()) {
        setErr(sdk, QStringLiteral("输出未启动, 请先 ans_start_outputs"));
        return -1;
    }

    ans_stop_timecode_listener(sdk);

    SyncClockConfig cfg;
    cfg.frameRate = fps > 0 ? fps : int(std::lround(effectiveFps(sdk, 0)));
    if (source == ANS_TC_SOURCE_ARTNET) {
        cfg.clockType = SyncClockType::ArtNetTimeCode;
        cfg.artNetPort = quint16(sanitizePort(sdk, param, 6454,
                                              QStringLiteral("Art-Net 时间码")));
    } else if (source == ANS_TC_SOURCE_MTC) {
        cfg.clockType = SyncClockType::MidiMTC;
        cfg.midiInputDeviceIndex = param;
    } else if (source == ANS_TC_SOURCE_UDP) {
        cfg.clockType = SyncClockType::UdpTimeCode;
        cfg.udpTimeCodePort = quint16(sanitizePort(sdk, param, 6461,
                                                   QStringLiteral("UDP 时间码")));
    } else if (source == ANS_TC_SOURCE_EXTERNAL) {
        cfg.clockType = SyncClockType::ExternalTimecode;
    } else {
        setErr(sdk, QStringLiteral("未知时间码源: %1").arg(source));
        return -1;
    }

    ISyncClock *clk = SyncClockFactory::instance().create(cfg.clockType);
    if (!clk) { setErr(sdk, QStringLiteral("创建时间码时钟失败")); return -1; }

    // 收到外部时间码即按文件帧率定位并输出
    QObject::connect(clk, &ISyncClock::frameTick, clk,
                     [sdk](qint64, qint64 ts) { sendFrameAt(sdk, ts, 0); });
    QObject::connect(clk, &ISyncClock::errorOccurred, clk,
                     [sdk](const QString &e) { reportError(sdk, ANS_ERR_TIMECODE, e); });

    // 素材上下文 (material/materialIndex) → 关联表匹配并切换灯光文件
    QObject::connect(clk, &ISyncClock::materialChanged, clk,
                     [sdk](const QString &material, int materialIndex) {
        if (sdk->playlist.isEmpty()) return;
        const int target = resolveMaterialPlaylistIndex(sdk, material, materialIndex);
        if (target >= 0 && target != sdk->playlistCurrent)
            switchPlaylist(sdk, target);
    });

    if (!clk->start(cfg)) {
        setErr(sdk, QStringLiteral("时间码监听启动失败 (端口/设备不可用?)"));
        delete clk;
        return -1;
    }
    sdk->listener = clk;
    sdk->error.clear();
    return 0;
}

ANS_API void ans_stop_timecode_listener(ArtNetSdk* sdk) {
    if (!sdk || !sdk->listener) return;
    sdk->listener->stop();
    delete sdk->listener;
    sdk->listener = nullptr;
}

ANS_API int ans_submit_timecode_frame(ArtNetSdk* sdk, const char* role, double frameRate,
                                      const char* timecode, const char* material,
                                      int materialIndex, long long ptsUs,
                                      long long wallMsEpoch, long long sequence) {
    if (!sdk || !sdk->listener) {
        if (sdk) setErr(sdk, QStringLiteral("未启动时间码监听 (需 ANS_TC_SOURCE_EXTERNAL)"));
        return -1;
    }
    auto *ext = qobject_cast<ExternalTimecodeClock *>(sdk->listener);
    if (!ext) {
        setErr(sdk, QStringLiteral("当前监听源不是外部推送 (ANS_TC_SOURCE_EXTERNAL)"));
        return -1;
    }
    const QString tc = qs(timecode).trimmed();
    if (tc.isEmpty() && ptsUs < 0) {
        setErr(sdk, QStringLiteral("timecode 与 ptsUs 至少提供一个"));
        return -1;
    }
    ext->submit(qs(role), frameRate, tc, qs(material), materialIndex,
                ptsUs, wallMsEpoch, sequence);
    sdk->error.clear();
    return 0;
}

ANS_API int ans_set_timecode_smpte(ArtNetSdk* sdk, int hh, int mm, int ss, int ff, int fps) {
    if (!sdk || !sdk->playbackOpen) {
        setErr(sdk, QStringLiteral("尚未打开录制文件"));
        return -1;
    }
    const double f = effectiveFps(sdk, fps);
    const int nominal = int(std::lround(f));
    if (hh < 0 || hh > 23 || mm < 0 || mm > 59 || ss < 0 || ss > 59
        || ff < 0 || ff >= nominal) {
        setErr(sdk, QStringLiteral("SMPTE 数值越界: %1:%2:%3:%4")
                        .arg(hh).arg(mm).arg(ss).arg(ff));
        return -1;
    }
    // 非丢帧: 按名义帧率计数后换算为真实时间
    const qint64 totalFrames = qint64(hh * 3600 + mm * 60 + ss) * nominal + ff;
    const qint64 tsUs = qint64(std::llround(double(totalFrames) * 1000000.0 / f));
    return sendFrameAt(sdk, tsUs, fps);
}

ANS_API void ans_reset_playback(ArtNetSdk* sdk) {
    if (sdk) {
        sdk->currentFrame = -1;
        resetTransport(sdk);           // 复位同时清除暂停态与传输状态
    }
}

ANS_API int ans_set_playback_paused(ArtNetSdk* sdk, int paused) {
    if (!sdk) return -1;
    sdk->playbackPaused = (paused != 0);
    return 0;
}

ANS_API long long ans_current_frame(ArtNetSdk* sdk) { return sdk ? sdk->currentFrame : -1; }
ANS_API int ans_total_frames(ArtNetSdk* sdk) {
    return (sdk && sdk->playbackOpen) ? int(playbackFrameCount(sdk)) : 0;
}
ANS_API int ans_frames_sent(ArtNetSdk* sdk) { return sdk ? int(sdk->framesSent) : 0; }

/* ================= 直接读取文件帧 (1.8) ================= */

static quint16 sdkReadBe16(const char *p) {
    return quint16((quint16(quint8(p[0])) << 8) | quint8(p[1]));
}

static quint32 sdkReadBe32(const char *p) {
    return (quint32(quint8(p[0])) << 24) | (quint32(quint8(p[1])) << 16)
         | (quint32(quint8(p[2])) << 8) | quint32(quint8(p[3]));
}

// 从 E1.31 Data 原始包提取 universe 与通道槽位 (不含 Start Code).
static bool decodeSacnDataPacket(const QByteArray &p, int &universe, QByteArray &slotData) {
    const int acnOff = p.indexOf("ASC-E1.17");
    if (acnOff < 0) return false;
    const int shift = 20 - acnOff;
    if (shift < 0) return false;
    auto off = [shift](int fullOff) { return fullOff - shift; };

    const int dataOff = off(144);
    if (dataOff < 0 || dataOff > p.size()) return false;
    const char *raw = p.constData();
    if (sdkReadBe32(raw + off(34)) != 0x00000004u) return false;
    if (sdkReadBe32(raw + off(56)) != 0x00000002u) return false;
    if (quint8(p.at(off(135))) != 0x02) return false;
    if (quint8(p.at(off(143))) != 0x00) return false;

    const quint16 uni = sdkReadBe16(raw + off(131));
    if (uni < 1 || uni > 63999) return false;
    const quint16 count = sdkReadBe16(raw + off(141));
    if (count < 1 || count > 513) return false;

    const int slotCount = int(count) - 1;
    if (slotCount > p.size() - dataOff) return false;
    universe = int(uni);
    slotData = p.mid(dataOff, slotCount);
    return true;
}

ANS_API int ans_read_frames(ArtNetSdk* sdk, long long startFrame, int count,
                            AnsFrameInfo* infos, int infoCapacity,
                            unsigned char* data, int dataCapacity,
                            int* outDataLength) {
    if (outDataLength) *outDataLength = 0;
    if (!sdk || !sdk->reader || !sdk->playbackOpen) {
        reportError(sdk, ANS_ERR_FILE, QStringLiteral("尚未打开录制文件"));
        return -1;
    }
    const qint64 total = sdk->reader->frameCount();
    if (total <= 0) {
        reportError(sdk, ANS_ERR_FILE, QStringLiteral("文件中没有可读帧"));
        return -1;
    }
    if (count <= 0) return 0;

    qint64 start = qint64(startFrame);
    if (start < 0) start = total - 1;          // -1 = 末帧
    if (start < 0 || start >= total) return 0; // 越界: 无数据

    const qint64 want = qMin<qint64>(qint64(count), total - start);

    QVector<RecordFrame> frames;
    const qint64 got = sdk->reader->readFrames(start, want, frames);
    if (got <= 0) {
        reportError(sdk, ANS_ERR_FILE, QStringLiteral("读取帧失败"));
        return -1;
    }

    const QList<Endpoint> &eps = sdk->reader->endpoints();
    const int frameCount = int(got);
    const int fileProtocol = int(sdk->reader->meta().protocol);

    // 逐帧展开为 (地址, 数据) 列表; v2 Art-Net/sACN 从原始包解码
    QVector<QVector<int>>       fAddr(frameCount);
    QVector<QVector<QByteArray>> fData(frameCount);
    QVector<int>                frameBytes(frameCount, 0);
    qint64 totalBytes = 0;
    for (int i = 0; i < frameCount; ++i) {
        const RecordFrame &fr = frames.at(i);
        if (!fr.endpointData.isEmpty()) {
            for (auto it = fr.endpointData.constBegin(); it != fr.endpointData.constEnd(); ++it) {
                const int epIndex = it.key();
                const Endpoint ep = (epIndex >= 0 && epIndex < eps.size())
                                        ? eps.at(epIndex) : Endpoint();
                fAddr[i].append(ep.address());
                fData[i].append(it.value());
                frameBytes[i] += int(sizeof(AnsEndpointHeader)) + it.value().size();
            }
        } else if (fileProtocol == FRAME_PROTO_SACN) {
            for (const QByteArray &p : fr.rawPackets) {
                int universe = 0;
                QByteArray slotData;
                if (!decodeSacnDataPacket(p, universe, slotData)) continue;
                fAddr[i].append(universe);
                fData[i].append(slotData);
                frameBytes[i] += int(sizeof(AnsEndpointHeader)) + slotData.size();
            }
        } else if (fileProtocol == FRAME_PROTO_ARTNET) {
            for (const QByteArray &p : fr.rawPackets) {
                if (p.size() < 19) continue;
                const quint16 protVer = quint16((quint16(quint8(p.at(10))) << 8)
                                                | quint8(p.at(11)));
                const quint16 port = quint16((quint16(quint8(p.at(15))) & 0x7F) << 8)
                                     | quint8(p.at(14));
                const int dataOff = (protVer >= 14) ? 19 : 18;
                const int len = qBound(0, p.size() - dataOff, 512);
                fAddr[i].append(int(port));
                fData[i].append(p.mid(dataOff, len));
                frameBytes[i] += int(sizeof(AnsEndpointHeader)) + len;
            }
        }
        totalBytes += frameBytes[i];
    }

    auto fillInfo = [&](AnsFrameInfo &dst, int idx) {
        const RecordFrame &fr = frames.at(idx);
        dst.timestampUs   = fr.timestampUs;
        dst.protocol      = fileProtocol;
        dst.endpointCount = fAddr.at(idx).size();
        dst.dataLength    = frameBytes.at(idx);
        dst.hours         = fr.smpte.hours;
        dst.minutes       = fr.smpte.minutes;
        dst.seconds       = fr.smpte.seconds;
        dst.frames        = fr.smpte.frames;
        dst.dropFrame     = fr.smpte.dropFrame ? 1 : 0;
    };

    // C API 长度为 int, 无法表达时明确失败, 禁止截断成伪所需长度
    if (totalBytes > qint64(std::numeric_limits<int>::max())) {
        if (outDataLength) *outDataLength = 0;
        reportError(sdk, ANS_ERR_PARAMETER,
                    QStringLiteral("读取所需数据长度超过 int 上限"));
        return -1;
    }
    const int requiredBytes = int(totalBytes);

    if (infos && infoCapacity < frameCount) {
        if (outDataLength) *outDataLength = requiredBytes;
        reportError(sdk, ANS_ERR_PARAMETER,
                    QStringLiteral("infoCapacity 不足: 需要 %1, 实际 %2")
                        .arg(frameCount).arg(infoCapacity));
        return -1;
    }

    // 两阶段: 只查询帧信息及所需总字节数
    if (data == nullptr || dataCapacity <= 0) {
        if (infos) {
            for (int i = 0; i < frameCount; ++i)
                fillInfo(infos[i], i);
        }
        if (outDataLength) *outDataLength = requiredBytes;
        return frameCount;
    }

    // 数据缓冲不足: 不写部分帧, 返回完整所需容量
    if (qint64(dataCapacity) < totalBytes) {
        if (outDataLength) *outDataLength = requiredBytes;
        reportError(sdk, ANS_ERR_PARAMETER,
                    QStringLiteral("dataCapacity 不足: 需要 %1, 实际 %2")
                        .arg(requiredBytes).arg(dataCapacity));
        return -1;
    }

    qint64 offset = 0;
    for (int i = 0; i < frameCount; ++i) {
        if (infos) fillInfo(infos[i], i);

        unsigned char *p = data + offset;
        for (int k = 0; k < fAddr.at(i).size(); ++k) {
            const QByteArray &payload = fData.at(i).at(k);
            AnsEndpointHeader h;
            h.endpointIndex = k;
            h.protocol      = fileProtocol;
            h.address       = fAddr.at(i).at(k);
            h.length        = payload.size();
            std::memcpy(p, &h, sizeof(h));
            p += sizeof(h);
            if (!payload.isEmpty()) {
                std::memcpy(p, payload.constData(), size_t(payload.size()));
                p += payload.size();
            }
        }
        offset += frameBytes[i];
    }

    if (outDataLength) *outDataLength = requiredBytes;
    return frameCount;
}

/* ================= 时间码定位 (冻结版) ================= */

ANS_API int ans_find_frame_by_timecode(ArtNetSdk* sdk, int hours, int minutes,
                                       int seconds, int frames, int dropFrame,
                                       long long* outIndex) {
    if (outIndex) *outIndex = -1;
    if (!sdk || !sdk->reader || !sdk->playbackOpen) {
        reportError(sdk, ANS_ERR_FILE, QStringLiteral("尚未打开录制文件"));
        return -1;
    }
    SmpteTimecode tc;
    tc.hours   = quint8(qBound(0, hours, 23));
    tc.minutes = quint8(qBound(0, minutes, 59));
    tc.seconds = quint8(qBound(0, seconds, 59));
    tc.frames  = quint8(qBound(0, frames, 59));
    tc.dropFrame = dropFrame != 0;
    tc.valid = true;
    const qint64 idx = sdk->reader->findFrameBySmpte(tc);
    if (idx < 0) {
        reportError(sdk, ANS_ERR_FILE, QStringLiteral("文件中没有可定位的帧"));
        return -1;
    }
    if (outIndex) *outIndex = idx;
    return 0;
}

ANS_API int ans_read_frames_at_timecode(ArtNetSdk* sdk, int hours, int minutes,
                                        int seconds, int frames, int dropFrame,
                                        int count, AnsFrameInfo* infos,
                                        int infoCapacity, unsigned char* data,
                                        int dataCapacity, int* outDataLength) {
    long long idx = 0;
    if (ans_find_frame_by_timecode(sdk, hours, minutes, seconds, frames,
                                   dropFrame, &idx) != 0) {
        if (outDataLength) *outDataLength = 0;
        return -1;
    }
    return ans_read_frames(sdk, idx, count, infos, infoCapacity, data,
                           dataCapacity, outDataLength);
}

/* ================= 传输控制 (1.2) ================= */

// 定位并立即输出指定帧 (不受暂停态影响: seek 语义需显示目标帧)
static int emitFrameAt(ArtNetSdk *sdk, qint64 frame) {
    if (!sdk || !sdk->playbackOpen) {
        setErr(sdk, QStringLiteral("尚未打开录制文件"));
        return -1;
    }
    const qint64 total = playbackFrameCount(sdk);
    if (total > 0) frame = qBound<qint64>(0, frame, total - 1);
    qint64 tsUs = 0;
    QMap<int, QByteArray> universeData;
    if (!readPlaybackFrame(sdk, frame, &tsUs, &universeData)) {
        setErr(sdk, QStringLiteral("读取帧 %1 失败").arg(frame));
        return -1;
    }
    emitUniverseMap(sdk, universeData);
    sdk->currentFrame = frame;
    sdk->mediaUs = tsUs;
    ++sdk->framesSent;
    return 0;
}

// 内部时钟回调: 按经过时间推进并输出
static void transportTick(ArtNetSdk *sdk) {
    if (!sdk || sdk->transport != ANS_TRANSPORT_PLAYING) return;
    const qint64 us = sdk->playStartUs + sdk->playElapsed.elapsed() * 1000;
    sdk->mediaUs = us;
    advanceTo(sdk, us + sdk->tcOffsetUs, 0);

    // 到达末帧 → 自动暂停
    const qint64 total = playbackFrameCount(sdk);
    if (total > 0 && sdk->currentFrame >= total - 1) {
        if (sdk->playTimer) sdk->playTimer->stop();
        sdk->transport = ANS_TRANSPORT_PAUSED;
    }
}

ANS_API int ans_play(ArtNetSdk* sdk) {
    if (!sdk) return -1;
    if (!sdk->playbackOpen) { setErr(sdk, QStringLiteral("尚未打开录制文件")); return -1; }

    // 外部时间码监听运行中: 仅解除暂停, 由时间码驱动
    if (sdk->listener) {
        sdk->playbackPaused = false;
        sdk->transport = ANS_TRANSPORT_PLAYING;
        return 0;
    }

    if (!sdk->playTimer) {
        sdk->playTimer = new QTimer;
        sdk->playTimer->setTimerType(Qt::PreciseTimer);
        QObject::connect(sdk->playTimer, &QTimer::timeout, sdk->playTimer,
                         [sdk] { transportTick(sdk); });
    }

    if (sdk->transport != ANS_TRANSPORT_PAUSED && sdk->currentFrame < 0)
        sdk->mediaUs = 0;                 // 停止态起播 → 从 0 开始
    sdk->playbackPaused = false;
    sdk->transport = ANS_TRANSPORT_PLAYING;
    sdk->playStartUs = sdk->mediaUs;
    sdk->playElapsed.start();

    const int fps = qMax(1, int(std::lround(effectiveFps(sdk, 0))));
    sdk->playTimer->start(qMax(1, 1000 / fps));

    // 立即输出当前位置对应帧
    const double f = effectiveFps(sdk, 0);
    const qint64 frame = qint64(std::floor(double(sdk->mediaUs) * f / 1000000.0 + 0.5));
    emitFrameAt(sdk, frame);
    sdk->error.clear();
    return 0;
}

ANS_API int ans_pause(ArtNetSdk* sdk) {
    if (!sdk) return -1;
    if (sdk->playTimer) sdk->playTimer->stop();
    if (sdk->transport == ANS_TRANSPORT_PLAYING && !sdk->listener)
        sdk->mediaUs = sdk->playStartUs + sdk->playElapsed.elapsed() * 1000;
    sdk->playbackPaused = true;
    sdk->transport = ANS_TRANSPORT_PAUSED;
    return 0;
}

ANS_API int ans_stop(ArtNetSdk* sdk) {
    if (!sdk) return -1;
    if (sdk->playTimer) sdk->playTimer->stop();
    sdk->playbackPaused = false;
    sdk->transport = ANS_TRANSPORT_STOPPED;
    sdk->mediaUs = 0;
    sdk->currentFrame = -1;
    return 0;
}

ANS_API int ans_seek_frame(ArtNetSdk* sdk, long long frameIndex) {
    if (!sdk) return -1;
    if (frameIndex < 0) { setErr(sdk, QStringLiteral("帧号为负")); return -1; }
    const int r = emitFrameAt(sdk, frameIndex);
    if (r == 0 && sdk->transport == ANS_TRANSPORT_PLAYING && !sdk->listener) {
        // 播放中 seek: 以新位置为新基准继续推进
        sdk->playStartUs = sdk->mediaUs;
        sdk->playElapsed.restart();
    }
    return r;
}

ANS_API int ans_seek_us(ArtNetSdk* sdk, long long mediaUs) {
    if (!sdk) return -1;
    if (mediaUs < 0) { setErr(sdk, QStringLiteral("定位时间为负")); return -1; }
    // 优先按文件逐帧时间码定位; 无 reader 时退回按帧率换算
    qint64 frame = sdk->reader ? sdk->reader->findFrameByTimecode(mediaUs) : -1;
    if (frame < 0) {
        const double f = effectiveFps(sdk, 0);
        frame = qint64(std::floor(double(mediaUs) * f / 1000000.0 + 0.5));
    }
    return ans_seek_frame(sdk, frame);
}

ANS_API int ans_transport_state(ArtNetSdk* sdk) { return sdk ? sdk->transport : -1; }

ANS_API long long ans_transport_position_us(ArtNetSdk* sdk) {
    if (!sdk) return -1;
    if (sdk->transport == ANS_TRANSPORT_PLAYING && !sdk->listener)
        return sdk->playStartUs + sdk->playElapsed.elapsed() * 1000;
    return sdk->mediaUs;
}

ANS_API int ans_player_event(ArtNetSdk* sdk, int event, long long value) {
    if (!sdk) return -1;
    switch (event) {
        case ANS_PLAYER_PLAY:  return ans_play(sdk);
        case ANS_PLAYER_PAUSE: return ans_pause(sdk);
        case ANS_PLAYER_STOP:  return ans_stop(sdk);
        case ANS_PLAYER_SEEK:  return ans_seek_us(sdk, value);
        default:
            setErr(sdk, QStringLiteral("未知播放器事件: %1").arg(event));
            return -1;
    }
}

/* ================= 多节目播放列表 / 协议触发 (1.2) ================= */

ANS_API void ans_playlist_clear(ArtNetSdk* sdk) {
    if (!sdk) return;
    if (sdk->reader) {
        sdk->reader->close();
        delete sdk->reader;
        sdk->reader = nullptr;
    }
    sdk->playbackOpen = false;
    sdk->playlistCurrent = -1;
    sdk->currentFrame = -1;
    resetTransport(sdk);
    sdk->playlist.clear();
    sdk->materials.clear();
    autoSaveMaterialMap(sdk);
}

// 追加播放列表条目 (同步关联项并按需保存关联表)
static int addPlaylistEntry(ArtNetSdk *sdk, const QString &path, const MaterialSlot &slot) {
    sdk->playlist.append(path);
    sdk->materials.append(slot);
    autoSaveMaterialMap(sdk);
    return sdk->playlist.size() - 1;
}

// 在 index 处插入播放列表条目 (同步关联项并按需保存关联表)
static int insertPlaylistEntry(ArtNetSdk *sdk, int index, const QString &path,
                               const MaterialSlot &slot) {
    if (index < 0) index = 0;
    if (index > sdk->playlist.size()) index = sdk->playlist.size();
    sdk->playlist.insert(index, path);
    sdk->materials.insert(index, slot);
    // 插在当前项之前/当前位置: 当前索引后移, 保持正在播放的文件不变
    if (sdk->playlistCurrent >= index) ++sdk->playlistCurrent;
    autoSaveMaterialMap(sdk);
    return index;
}

ANS_API int ans_playlist_add(ArtNetSdk* sdk, const char* path) {
    if (!sdk) return -1;
    if (!path || !*path) {
        reportError(sdk, ANS_ERR_FILE, QStringLiteral("节目路径为空"));
        return -1;
    }
    const QString p = qs(path);
    if (!QFile::exists(p)) {
        reportError(sdk, ANS_ERR_FILE, QStringLiteral("节目文件不存在: %1").arg(p));
        return -1;
    }
    return addPlaylistEntry(sdk, p, MaterialSlot());
}

ANS_API int ans_playlist_count(ArtNetSdk* sdk) {
    return sdk ? sdk->playlist.size() : -1;
}

ANS_API int ans_playlist_current(ArtNetSdk* sdk) {
    return sdk ? sdk->playlistCurrent : -1;
}

ANS_API int ans_playlist_select(ArtNetSdk* sdk, int index) {
    if (!sdk) return -1;
    if (sdk->recording) {
        setErr(sdk, QStringLiteral("录制中不能切换节目"));
        return -1;
    }
    if (index < 0 || index >= sdk->playlist.size()) {
        setErr(sdk, QStringLiteral("节目索引越界: %1").arg(index));
        return -1;
    }
    if (sdk->reader) {
        sdk->reader->close();
        delete sdk->reader;
        sdk->reader = nullptr;
    }
    sdk->playbackOpen = false;

    QString openError;
    IFrameFileReader *reader =
        FileFormatFactory::instance().openReader(sdk->playlist.at(index), &openError);
    if (!reader) {
        setErr(sdk, QStringLiteral("打开节目失败: %1 (%2)")
                       .arg(sdk->playlist.at(index), openError));
        sdk->playlistCurrent = -1;
        return -1;
    }
    sdk->reader = reader;
    sdk->playbackOpen = true;
    sdk->playlistCurrent = index;
    sdk->currentFrame = -1;
    sdk->framesSent = 0;     // 复位发送计数基线
    resetTransport(sdk);
    sdk->error.clear();
    return 0;
}

// 切换节目; 若切换前在播放, 切换成功后自动从新文件头开始播放
static int switchPlaylist(ArtNetSdk *sdk, int index) {
    if (!sdk || sdk->playlist.isEmpty()) return -1;
    const bool wasPlaying = (sdk->transport == ANS_TRANSPORT_PLAYING);
    if (ans_playlist_select(sdk, index) != 0) return -1;
    if (wasPlaying) ans_play(sdk);
    return index;
}

ANS_API int ans_playlist_next(ArtNetSdk* sdk) {
    if (!sdk || sdk->playlist.isEmpty()) {
        if (sdk) setErr(sdk, QStringLiteral("播放列表为空"));
        return -1;
    }
    const int n = sdk->playlist.size();
    const int cur = (sdk->playlistCurrent < 0) ? -1 : sdk->playlistCurrent;
    return switchPlaylist(sdk, (cur + 1) % n);
}

ANS_API int ans_playlist_prev(ArtNetSdk* sdk) {
    if (!sdk || sdk->playlist.isEmpty()) {
        if (sdk) setErr(sdk, QStringLiteral("播放列表为空"));
        return -1;
    }
    const int n = sdk->playlist.size();
    const int cur = (sdk->playlistCurrent < 0) ? 0 : sdk->playlistCurrent;
    return switchPlaylist(sdk, (cur - 1 + n) % n);
}

ANS_API int ans_playlist_insert(ArtNetSdk* sdk, int index, const char* path) {
    if (!sdk) return -1;
    if (!path || !*path) {
        reportError(sdk, ANS_ERR_FILE, QStringLiteral("节目路径为空"));
        return -1;
    }
    const QString p = qs(path);
    if (!QFile::exists(p)) {
        reportError(sdk, ANS_ERR_FILE, QStringLiteral("节目文件不存在: %1").arg(p));
        return -1;
    }
    if (index < 0) index = 0;
    if (index > sdk->playlist.size()) index = sdk->playlist.size();
    return insertPlaylistEntry(sdk, index, p, MaterialSlot());
}

ANS_API int ans_playlist_remove(ArtNetSdk* sdk, int index) {
    if (!sdk) return -1;
    if (sdk->recording) { setErr(sdk, QStringLiteral("录制中不能删除节目")); return -1; }
    if (index < 0 || index >= sdk->playlist.size()) {
        setErr(sdk, QStringLiteral("节目索引越界: %1").arg(index));
        return -1;
    }

    if (index == sdk->playlistCurrent) {
        // 删除当前节目: 停止播放并复位
        if (sdk->reader) {
            sdk->reader->close();
            delete sdk->reader;
            sdk->reader = nullptr;
        }
        sdk->playbackOpen = false;
        sdk->playlistCurrent = -1;
        sdk->currentFrame = -1;
        resetTransport(sdk);
    } else if (index < sdk->playlistCurrent) {
        --sdk->playlistCurrent;   // 前移索引, 当前文件不变
    }
    sdk->playlist.removeAt(index);
    if (index < sdk->materials.size()) sdk->materials.removeAt(index);
    autoSaveMaterialMap(sdk);
    return 0;
}

ANS_API int ans_playlist_path(ArtNetSdk* sdk, int index, const char** outPath) {
    static QByteArray buf;
    if (!sdk) return -1;
    if (index < 0 || index >= sdk->playlist.size()) return -1;
    if (outPath) {
        buf = sdk->playlist.at(index).toUtf8();
        *outPath = buf.constData();
    }
    return 0;
}

ANS_API int ans_bind_trigger(ArtNetSdk* sdk, int code, int playlistIndex) {
    if (!sdk) return -1;
    if (playlistIndex < 0 || playlistIndex >= sdk->playlist.size()) {
        setErr(sdk, QStringLiteral("绑定节目索引越界: %1").arg(playlistIndex));
        return -1;
    }
    sdk->triggerMap.insert(code, playlistIndex);   // 同 code 覆盖
    return 0;
}

ANS_API void ans_clear_triggers(ArtNetSdk* sdk) {
    if (sdk) sdk->triggerMap.clear();
}

ANS_API int ans_trigger_count(ArtNetSdk* sdk) {
    return sdk ? sdk->triggerMap.size() : -1;
}

ANS_API int ans_trigger_at(ArtNetSdk* sdk, int i, int* outCode, int* outIndex) {
    if (!sdk) return -1;
    if (i < 0 || i >= sdk->triggerMap.size()) return -1;
    // QMap 按键升序遍历, 下标与 insert 顺序无关但稳定
    auto it = sdk->triggerMap.constBegin();
    for (int k = 0; k < i; ++k) ++it;
    if (outCode) *outCode = it.key();
    if (outIndex) *outIndex = it.value();
    return 0;
}

// 名称归一化: 去首尾空白 + Unicode NFC + 统一路径分隔符
// (保证中文/全角字符、'/' 与 '\' 混用都能正确匹配)
static QString normalizeNameKey(const QString &s) {
    QString t = s.trimmed().normalized(QString::NormalizationForm_C);
    t.replace(QLatin1Char('\\'), QLatin1Char('/'));
    return t;
}

// 按完整路径 / 文件名 / 不含扩展名的文件名匹配节目 (不区分大小写, 支持中文)
static int findPlaylistIndex(ArtNetSdk *sdk, const QString &name) {
    if (!sdk) return -1;
    const QString want = normalizeNameKey(name);
    if (want.isEmpty()) return -1;

    const QString wantBase = want.section(QLatin1Char('/'), -1);
    // 无扩展名时, 词干即自身 (section 在无分隔符时返回空串)
    const QString wantStem = wantBase.contains(QLatin1Char('.'))
                                 ? wantBase.section(QLatin1Char('.'), 0, -2)
                                 : wantBase;

    for (int i = 0; i < sdk->playlist.size(); ++i) {
        const QString path = normalizeNameKey(sdk->playlist.at(i));
        if (path.compare(want, Qt::CaseInsensitive) == 0) return i;

        const QString base = path.section(QLatin1Char('/'), -1);
        if (base.compare(wantBase, Qt::CaseInsensitive) == 0) return i;

        // 允许省略扩展名 (如 "节目A" 匹配 "节目A.artrec")
        if (!wantStem.isEmpty()) {
            const QString stem = base.section(QLatin1Char('.'), 0, -2);
            if (stem.compare(wantStem, Qt::CaseInsensitive) == 0) return i;
        }
    }
    return -1;
}

ANS_API int ans_playlist_find(ArtNetSdk* sdk, const char* name) {
    if (!sdk || !name) return -1;
    return findPlaylistIndex(sdk, QString::fromUtf8(name));
}

ANS_API int ans_playlist_select_name(ArtNetSdk* sdk, const char* name) {
    if (!sdk || !name) return -1;
    const int idx = findPlaylistIndex(sdk, QString::fromUtf8(name));
    if (idx < 0) {
        setErr(sdk, QStringLiteral("未找到节目文件: %1").arg(QString::fromUtf8(name)));
        return -1;
    }
    return switchPlaylist(sdk, idx) == idx ? 0 : -1;
}

ANS_API int ans_playlist_remove_name(ArtNetSdk* sdk, const char* name) {
    if (!sdk || !name) return -1;
    const int idx = findPlaylistIndex(sdk, QString::fromUtf8(name));
    if (idx < 0) {
        setErr(sdk, QStringLiteral("未找到节目文件: %1").arg(QString::fromUtf8(name)));
        return -1;
    }
    if (ans_playlist_remove(sdk, idx) != 0) return -1;
    return idx;
}

/* ================= 灯光文件 ↔ 素材文件关联表 (1.3) ================= */

// 保证关联项与播放列表等长 (防御性, 正常路径始终同步维护)
static void syncMaterialSlots(ArtNetSdk *sdk) {
    while (sdk->materials.size() < sdk->playlist.size())
        sdk->materials.append(MaterialSlot());
    while (sdk->materials.size() > sdk->playlist.size())
        sdk->materials.removeLast();
}

static bool sameMaterialName(const QString &a, const QString &b) {
    return normalizeNameKey(a).compare(normalizeNameKey(b), Qt::CaseInsensitive) == 0;
}

// 素材 → 播放列表索引
// 优先级: 关联表精确项 (索引+名称) > 关联表素材名 > 关联表素材索引 >
//         旧行为 (materialIndex 视为播放列表索引) > 按文件名匹配灯光文件
static int resolveMaterialPlaylistIndex(ArtNetSdk *sdk, const QString &material,
                                        int materialIndex) {
    if (!sdk || sdk->playlist.isEmpty()) return -1;
    syncMaterialSlots(sdk);
    const bool hasName = !material.trimmed().isEmpty();

    if (hasName) {
        if (materialIndex >= 0) {
            for (int i = 0; i < sdk->materials.size(); ++i) {
                const MaterialSlot &m = sdk->materials.at(i);
                if (m.materialIndex == materialIndex && sameMaterialName(m.material, material))
                    return i;
            }
        }
        for (int i = 0; i < sdk->materials.size(); ++i) {
            if (!sdk->materials.at(i).material.isEmpty()
                && sameMaterialName(sdk->materials.at(i).material, material))
                return i;
        }
    }
    if (materialIndex >= 0) {
        int hit = -1;
        for (int i = 0; i < sdk->materials.size(); ++i) {
            if (sdk->materials.at(i).materialIndex != materialIndex) continue;
            if (hit >= 0) { hit = -2; break; }   // 索引不唯一: 无法确定, 放弃
            hit = i;
        }
        if (hit >= 0) return hit;
        if (materialIndex < sdk->playlist.size()) return materialIndex;   // 兼容旧行为
    }
    return hasName ? findPlaylistIndex(sdk, material) : -1;
}

// 写关联表 (UTF-8 JSON). 同时保存播放列表顺序, 未关联素材的节目也会保存.
static bool writeMaterialMap(ArtNetSdk *sdk, const QString &path) {
    if (!sdk || path.isEmpty()) return false;
    syncMaterialSlots(sdk);

    QJsonArray entries;
    for (int i = 0; i < sdk->playlist.size(); ++i) {
        const MaterialSlot &slot = sdk->materials.at(i);
        QJsonObject o;
        o.insert(QStringLiteral("lighting"), sdk->playlist.at(i));
        if (!slot.material.isEmpty())
            o.insert(QStringLiteral("material"), slot.material);
        if (slot.materialIndex >= 0)
            o.insert(QStringLiteral("materialIndex"), slot.materialIndex);
        entries.append(o);
    }
    QJsonObject root;
    root.insert(QStringLiteral("format"), QStringLiteral("LAT-MATERIAL-MAP"));
    root.insert(QStringLiteral("version"), 1);
    root.insert(QStringLiteral("entries"), entries);

    const QFileInfo fi(path);
    const QString dir = fi.absolutePath();
    if (!dir.isEmpty() && !QDir(dir).exists() && !QDir().mkpath(dir)) {
        setErr(sdk, QStringLiteral("创建关联表目录失败: %1").arg(dir));
        return false;
    }
    QSaveFile f(path);
    if (!f.open(QIODevice::WriteOnly)) {
        setErr(sdk, QStringLiteral("打开关联表失败: %1").arg(path));
        return false;
    }
    const QByteArray json = QJsonDocument(root).toJson(QJsonDocument::Indented);
    if (f.write(json) != json.size() || !f.commit()) {
        setErr(sdk, QStringLiteral("写入关联表失败: %1").arg(path));
        return false;
    }
    return true;
}

// 播放列表变动后自动维护关联表; 失败只写错误, 不改变调用结果
static void autoSaveMaterialMap(ArtNetSdk *sdk) {
    if (!sdk || sdk->materialMapPath.isEmpty()) return;
    writeMaterialMap(sdk, sdk->materialMapPath);
}

// 解析单字符串 "灯光文件|素材名[|素材索引]"
static bool parsePlaylistSpec(const QString &spec, QString &lighting, MaterialSlot &slot,
                              QString &why) {
    const QString s = spec.trimmed();
    if (s.isEmpty()) { why = QStringLiteral("格式为空"); return false; }
    const QStringList parts = s.split(QLatin1Char('|'));
    if (parts.size() < 2 || parts.size() > 3) {
        why = QStringLiteral("格式应为 \"灯光文件|素材名[|素材索引]\"");
        return false;
    }
    lighting = parts.at(0).trimmed();
    if (lighting.isEmpty()) { why = QStringLiteral("灯光文件路径为空"); return false; }

    slot = MaterialSlot();
    slot.material = parts.at(1).trimmed();
    if (parts.size() == 3) {
        const QString idxText = parts.at(2).trimmed();
        if (!idxText.isEmpty()) {
            bool ok = false;
            const int v = idxText.toInt(&ok);
            if (!ok || v < 0) {
                why = QStringLiteral("素材索引非法: %1").arg(idxText);
                return false;
            }
            slot.materialIndex = v;
        }
    }
    if (slot.material.isEmpty() && slot.materialIndex < 0) {
        why = QStringLiteral("素材名与素材索引至少提供一个");
        return false;
    }
    return true;
}

ANS_API int ans_playlist_add_spec(ArtNetSdk* sdk, const char* spec) {
    if (!sdk) return -1;
    QString lighting;
    QString why;
    MaterialSlot slot;
    if (!parsePlaylistSpec(qs(spec), lighting, slot, why)) {
        setErr(sdk, QStringLiteral("关联串解析失败: %1").arg(why));
        return -1;
    }
    if (!QFile::exists(lighting)) {
        setErr(sdk, QStringLiteral("节目文件不存在: %1").arg(lighting));
        return -1;
    }
    const int idx = addPlaylistEntry(sdk, lighting, slot);
    sdk->error.clear();
    return idx;
}

ANS_API int ans_playlist_add_pair(ArtNetSdk* sdk, const char* lightingPath,
                                  const char* material, int materialIndex) {
    if (!sdk) return -1;
    if (!lightingPath || !*lightingPath) {
        setErr(sdk, QStringLiteral("节目路径为空"));
        return -1;
    }
    const QString mat = qs(material).trimmed();
    if (mat.isEmpty() && materialIndex < 0) {
        setErr(sdk, QStringLiteral("素材名与素材索引至少提供一个"));
        return -1;
    }
    const QString p = qs(lightingPath);
    if (!QFile::exists(p)) {
        setErr(sdk, QStringLiteral("节目文件不存在: %1").arg(p));
        return -1;
    }
    MaterialSlot slot;
    slot.material = mat;
    slot.materialIndex = materialIndex;
    const int idx = addPlaylistEntry(sdk, p, slot);
    sdk->error.clear();
    return idx;
}

ANS_API int ans_playlist_insert_pair(ArtNetSdk* sdk, int index, const char* lightingPath,
                                     const char* material, int materialIndex) {
    if (!sdk) return -1;
    if (!lightingPath || !*lightingPath) {
        setErr(sdk, QStringLiteral("节目路径为空"));
        return -1;
    }
    const QString mat = qs(material).trimmed();
    if (mat.isEmpty() && materialIndex < 0) {
        setErr(sdk, QStringLiteral("素材名与素材索引至少提供一个"));
        return -1;
    }
    const QString p = qs(lightingPath);
    if (!QFile::exists(p)) {
        setErr(sdk, QStringLiteral("节目文件不存在: %1").arg(p));
        return -1;
    }
    MaterialSlot slot;
    slot.material = mat;
    slot.materialIndex = materialIndex;
    const int idx = insertPlaylistEntry(sdk, index, p, slot);
    sdk->error.clear();
    return idx;
}

ANS_API int ans_playlist_set_material(ArtNetSdk* sdk, int index,
                                      const char* material, int materialIndex) {
    if (!sdk || index < 0 || index >= sdk->playlist.size()) {
        if (sdk) setErr(sdk, QStringLiteral("节目索引越界: %1").arg(index));
        return -1;
    }
    const QString mat = qs(material).trimmed();
    if (mat.isEmpty() && materialIndex < 0) {
        setErr(sdk, QStringLiteral("素材名与素材索引至少提供一个"));
        return -1;
    }
    syncMaterialSlots(sdk);
    MaterialSlot &slot = sdk->materials[index];
    slot.material = mat;
    slot.materialIndex = materialIndex;
    autoSaveMaterialMap(sdk);
    sdk->error.clear();
    return 0;
}

ANS_API int ans_playlist_material(ArtNetSdk* sdk, int index,
                                  const char** outMaterial, int* outMaterialIndex) {
    static QByteArray buf;
    if (!sdk || index < 0 || index >= sdk->playlist.size()) return -1;
    syncMaterialSlots(sdk);
    if (outMaterial) {
        buf = sdk->materials.at(index).material.toUtf8();
        *outMaterial = buf.constData();
    }
    if (outMaterialIndex) *outMaterialIndex = sdk->materials.at(index).materialIndex;
    return 0;
}

ANS_API int ans_material_map_save(ArtNetSdk* sdk, const char* path) {
    if (!sdk || !path || !*path) {
        if (sdk) setErr(sdk, QStringLiteral("关联表路径为空"));
        return -1;
    }
    const QString p = qs(path);
    if (!writeMaterialMap(sdk, p)) return -1;
    sdk->materialMapPath = p;    // 之后播放列表变动自动保存到该路径
    sdk->error.clear();
    return 0;
}

ANS_API int ans_material_map_load(ArtNetSdk* sdk, const char* path) {
    if (!sdk || !path || !*path) {
        if (sdk) reportError(sdk, ANS_ERR_FILE, QStringLiteral("关联表路径为空"));
        return -1;
    }
    const QString p = qs(path);
    QFile f(p);
    if (!f.open(QIODevice::ReadOnly)) {
        reportError(sdk, ANS_ERR_FILE, QStringLiteral("无法打开关联表: %1").arg(p));
        return -1;
    }
    QJsonParseError err{};
    const QJsonDocument doc = QJsonDocument::fromJson(f.readAll(), &err);
    if (err.error != QJsonParseError::NoError || !doc.isObject()) {
        reportError(sdk, ANS_ERR_FILE, QStringLiteral("关联表解析失败: %1").arg(p));
        return -1;
    }

    QList<QString> paths;
    QList<MaterialSlot> materialSlots;
    const QJsonArray entries = doc.object().value(QStringLiteral("entries")).toArray();
    for (const QJsonValue &v : entries) {
        if (!v.isObject()) continue;
        const QJsonObject o = v.toObject();
        const QString light = o.value(QStringLiteral("lighting")).toString().trimmed();
        if (light.isEmpty()) continue;
        MaterialSlot slot;
        slot.material = o.value(QStringLiteral("material")).toString().trimmed();
        if (o.contains(QStringLiteral("materialIndex")))
            slot.materialIndex = o.value(QStringLiteral("materialIndex")).toInt(-1);
        paths.append(light);
        materialSlots.append(slot);
    }

    // 重建播放列表并复位当前回放
    if (sdk->reader) {
        sdk->reader->close();
        delete sdk->reader;
        sdk->reader = nullptr;
    }
    sdk->playbackOpen = false;
    sdk->playlistCurrent = -1;
    sdk->currentFrame = -1;
    resetTransport(sdk);
    sdk->playlist = paths;
    sdk->materials = materialSlots;
    sdk->materialMapPath = p;    // 之后播放列表变动自动保存到该路径
    sdk->error.clear();
    return 0;
}

/* ================= 外部直接输入接口组 (1.2) ================= */

ANS_API int ans_input_timecode(ArtNetSdk* sdk, long long timestampUs, int fps) {
    return ans_set_timecode(sdk, timestampUs, fps);
}

ANS_API int ans_input_timecode_smpte(ArtNetSdk* sdk, const char* smpte, int fps) {
    return ans_set_timecode_string(sdk, smpte, fps);
}

ANS_API int ans_input_file_index(ArtNetSdk* sdk, int index) {
    return ans_playlist_select(sdk, index);
}

ANS_API int ans_input_file_name(ArtNetSdk* sdk, const char* name) {
    return ans_playlist_select_name(sdk, name);
}

ANS_API int ans_deliver_trigger(ArtNetSdk* sdk, int code) {
    if (!sdk) return -1;
    auto it = sdk->triggerMap.constFind(code);
    if (it != sdk->triggerMap.constEnd())
        return ans_playlist_select(sdk, it.value()) == 0 ? 0 : -1;

    // 未绑定: code 视为 0 基节目索引 (协议直接指定索引)
    if (code >= 0 && code < sdk->playlist.size())
        return ans_playlist_select(sdk, code) == 0 ? 0 : -1;

    setErr(sdk, QStringLiteral("触发码未绑定且超出节目索引范围: %1 (共 %2 个节目)")
                   .arg(code).arg(sdk->playlist.size()));
    return 1;
}

ANS_API int ans_deliver_trigger_name(ArtNetSdk* sdk, const char* name) {
    if (!sdk || !name) return -1;
    const int idx = findPlaylistIndex(sdk, QString::fromUtf8(name));
    if (idx < 0) {
        setErr(sdk, QStringLiteral("触发文件未找到: %1").arg(QString::fromUtf8(name)));
        return 1;
    }
    return ans_playlist_select(sdk, idx) == 0 ? 0 : -1;
}

ANS_API int ans_start_trigger_listener(ArtNetSdk* sdk, int source, int param) {
    if (!sdk) return -1;
    ans_stop_trigger_listener(sdk);

    if (source == ANS_TRIGGER_SOURCE_UDP) {
        const quint16 port = quint16(param > 0 ? param : 6460);
        auto *sock = new QUdpSocket;
        if (!sock->bind(QHostAddress::AnyIPv4, port,
                        QUdpSocket::ShareAddress | QUdpSocket::ReuseAddressHint)) {
            setErr(sdk, QStringLiteral("LATRIG 监听绑定失败: 端口 %1").arg(port));
            delete sock;
            return -1;
        }
        // 以 socket 自身为上下文: 删除 socket 即断开, 不会回调已释放的 sdk
        QObject::connect(sock, &QUdpSocket::readyRead, sock, [sdk]() {
            QUdpSocket *s = sdk->triggerUdp;
            if (!s) return;
            while (s->hasPendingDatagrams()) {
                QByteArray d;
                d.resize(int(s->pendingDatagramSize()));
                if (s->readDatagram(d.data(), d.size()) < 0) break;
                const auto *p = reinterpret_cast<const uchar*>(d.constData());

                // v2 (16+N): magic + kind + 保留 + int32 index + UTF-8 name
                if (d.size() >= 16 && d.left(8) == QByteArrayLiteral("LATRIG02")) {
                    const quint8 kind = p[8];
                    if (kind == 0) {
                        // 按索引 (0 基)
                        const quint32 raw = quint32(p[12]) | (quint32(p[13]) << 8)
                                            | (quint32(p[14]) << 16) | (quint32(p[15]) << 24);
                        ans_playlist_select(sdk, int(qint32(raw)));
                    } else if (kind == 1) {
                        const int nameLen = d.size() - 16;
                        if (nameLen > 0 && nameLen <= 255) {
                            const QString name = QString::fromUtf8(d.constData() + 16, nameLen);
                            ans_deliver_trigger_name(sdk, name.toUtf8().constData());
                        }
                    }
                    continue;
                }

                // v1 (12): "LATRIG01" + int32 code
                if (d.size() < 12) continue;
                if (d.left(8) != QByteArrayLiteral("LATRIG01")) continue;
                const quint32 raw = quint32(p[8]) | (quint32(p[9]) << 8)
                                    | (quint32(p[10]) << 16) | (quint32(p[11]) << 24);
                ans_deliver_trigger(sdk, int(qint32(raw)));
            }
        });
        sdk->triggerUdp = sock;
        sdk->error.clear();
        return 0;
    }

    if (source == ANS_TRIGGER_SOURCE_MIDI) {
        IMidiInput *input = MidiInputFactory::create();
        if (!input) {
            setErr(sdk, QStringLiteral("当前平台未实现 MIDI 输入"));
            return -1;
        }
        // 投递载体: 销毁后挂起的 queued 投递会被 Qt 直接丢弃
        sdk->triggerMidiBridge = new QObject;
        const bool ok = input->open(
            param, QString(),
            [sdk](quint32 raw) {
                if ((quint8(raw & 0xFF) & 0xF0) != 0xC0) return;   // 仅 Program Change
                const int program = int((raw >> 8) & 0x7F);
                QObject *ctx = sdk->triggerMidiBridge;
                if (!ctx) return;
                QMetaObject::invokeMethod(
                    ctx, [sdk, program] { ans_deliver_trigger(sdk, program); },
                    Qt::QueuedConnection);
            });
        if (!ok) {
            setErr(sdk, input->lastError());
            delete input;
            delete sdk->triggerMidiBridge;
            sdk->triggerMidiBridge = nullptr;
            return -1;
        }
        sdk->triggerMidiIn = input;
        sdk->error.clear();
        return 0;
    }

    setErr(sdk, QStringLiteral("未知触发源: %1").arg(source));
    return -1;
}

ANS_API void ans_stop_trigger_listener(ArtNetSdk* sdk) {
    if (!sdk) return;
    if (sdk->triggerUdp) {
        sdk->triggerUdp->disconnect(sdk->triggerUdp, nullptr, nullptr, nullptr);
        sdk->triggerUdp->close();
        delete sdk->triggerUdp;
        sdk->triggerUdp = nullptr;
    }
    if (sdk->triggerMidiIn) {
        delete sdk->triggerMidiIn;      // 析构内停止平台线程并释放句柄
        sdk->triggerMidiIn = nullptr;
    }
    // 先关设备再删载体: 销毁后挂起的 queued 投递会被 Qt 直接丢弃
    if (sdk->triggerMidiBridge) {
        delete sdk->triggerMidiBridge;
        sdk->triggerMidiBridge = nullptr;
    }
}

/* ================= 录制 ================= */

ANS_API int ans_start_recording(ArtNetSdk* sdk, const char* path, int fps,
                                const int* universes, int universeCount) {
    if (!sdk) return -1;
    if (!path || !*path) { setErr(sdk, QStringLiteral("录制文件路径为空")); return -1; }
    if (universeCount <= 0 || !universes) {
        setErr(sdk, QStringLiteral("至少需要一个 universe"));
        return -1;
    }
    if (sdk->recording) {
        setErr(sdk, QStringLiteral("已在录制中, 请先 ans_stop_recording"));
        return -1;
    }

    QFile::remove(qs(path));
    ArtRecHeader h;
    h.frameRate = fps > 0 ? fps : 30;
    h.universeCount = quint16(universeCount);
    sdk->recordFps = h.frameRate;

    sdk->recordUniverses.clear();
    for (int i = 0; i < universeCount; ++i)
        sdk->recordUniverses << UniverseEntry(quint16(universes[i] & 0x7FFF), 512);

    if (!sdk->writer.create(qs(path), h, sdk->recordUniverses)) {
        setErr(sdk, QStringLiteral("创建录制文件失败: %1").arg(qs(path)));
        return -1;
    }
    sdk->recording = true;
    sdk->recordIndex = 0;
    sdk->firstTsUs = 0;
    sdk->lastTsUs = 0;
    sdk->error.clear();
    return 0;
}

ANS_API int ans_record_frame(ArtNetSdk* sdk, long long timestampUs,
                             const int* universes,
                             const unsigned char* const* dmxData,
                             const int* dmxLen, int count) {
    if (!sdk || !sdk->recording) {
        setErr(sdk, QStringLiteral("尚未开始录制"));
        return -1;
    }
    QMap<quint16, QByteArray> map;
    for (int i = 0; i < count; ++i) {
        if (!universes || !dmxData || !dmxData[i]) continue;
        const int len = qBound(0, dmxLen ? dmxLen[i] : 512, 512);
        if (len <= 0) {
            map.insert(quint16(universes[i] & 0x7FFF), QByteArray(512, char(0)));
        } else {
            map.insert(quint16(universes[i] & 0x7FFF),
                       QByteArray(reinterpret_cast<const char*>(dmxData[i]), len));
        }
    }
    // 约定域 (ans_start_recording 声明的 universes) 没有数据也必须补 512 字节全零,
    // 否则该帧缺少通道块, 回放时与帧序号/其它 universe 对不上
    for (const UniverseEntry &entry : sdk->recordUniverses) {
        const quint16 u = entry.encoded();
        if (!map.contains(u)) map.insert(u, QByteArray(512, char(0)));
    }

    if (sdk->recordIndex == 0) sdk->firstTsUs = timestampUs;
    sdk->lastTsUs = timestampUs;
    if (!sdk->writer.writeFrame(sdk->recordIndex, timestampUs, map, true)) {
        setErr(sdk, QStringLiteral("写入第 %1 帧失败").arg(sdk->recordIndex));
        return -1;
    }
    ++sdk->recordIndex;
    return 0;
}

ANS_API int ans_stop_recording(ArtNetSdk* sdk) {
    if (!sdk) return -1;
    if (sdk->recordingV2) {
        const bool ok = sdk->v2Writer ? sdk->v2Writer->finalize() : false;
        if (sdk->v2Writer) {
            sdk->v2Writer->close();
            delete sdk->v2Writer;
            sdk->v2Writer = nullptr;
        }
        sdk->recordingV2 = false;
        if (!ok) { setErr(sdk, QStringLiteral("录制文件收尾失败")); return -1; }
        return 0;
    }
    if (!sdk->recording) return -1;
    const qint64 frames = sdk->recordIndex;
    const qint64 duration = sdk->lastTsUs > sdk->firstTsUs
                                ? sdk->lastTsUs - sdk->firstTsUs
                                : (frames > 0 ? qint64(1000000.0 / sdk->recordFps * frames) : 0);
    const bool ok = sdk->writer.finalize(frames, duration);
    sdk->recording = false;
    if (!ok) { setErr(sdk, QStringLiteral("录制文件收尾失败")); return -1; }
    return 0;
}

ANS_API long long ans_recorded_frames(ArtNetSdk* sdk) {
    return sdk ? sdk->recordIndex : 0;
}

static int timeCodeFormatOf(int fps) {
    switch (normalizeFrameRate(quint16(fps > 0 ? fps : 30))) {
        case 24:   return 0;
        case 25:   return 1;
        case 30:   return 3;
        case 60:   return 5;
        default:   return 3;
    }
}

ANS_API int ans_start_recording_ex(ArtNetSdk* sdk, const char* path, int fps,
                                   const int* universes, int universeCount,
                                   int timecodeHasFrames) {
    if (!sdk) return -1;
    if (!path || !*path) { setErr(sdk, QStringLiteral("录制文件路径为空")); return -1; }
    if (universeCount <= 0 || !universes) {
        setErr(sdk, QStringLiteral("至少需要一个 universe"));
        return -1;
    }
    if (sdk->recording || sdk->recordingV2) {
        setErr(sdk, QStringLiteral("已在录制中, 请先 ans_stop_recording"));
        return -1;
    }

    IFrameFileFormat *fmt =
        FileFormatFactory::instance().createByFormatId(QStringLiteral("artnet"));
    if (!fmt) { setErr(sdk, QStringLiteral("未注册 Art-Net 格式")); return -1; }
    sdk->v2Writer = fmt->createWriter();
    delete fmt;
    if (!sdk->v2Writer) { setErr(sdk, QStringLiteral("创建写入器失败")); return -1; }

    FileMeta meta;
    meta.protocol          = FRAME_PROTO_ARTNET;
    meta.frameRate         = normalizeFrameRate(quint16(fps > 0 ? fps : 30));  // 29.97→30
    meta.timeCodeType      = timecodeHasFrames ? 1 : 0;
    meta.timeCodeFormat    = quint8(timeCodeFormatOf(meta.frameRate));
    meta.createTimestampMs = quint64(QDateTime::currentMSecsSinceEpoch());
    meta.flags = timecodeHasFrames ? FrameFileFlags::kTimecodeHasFrames : 0;

    QFile::remove(qs(path));
    if (!sdk->v2Writer->create(qs(path), meta, {})) {
        delete sdk->v2Writer;
        sdk->v2Writer = nullptr;
        setErr(sdk, QStringLiteral("创建录制文件失败: %1").arg(qs(path)));
        return -1;
    }

    sdk->recordFps = meta.frameRate;
    sdk->v2TimecodeHasFrames = timecodeHasFrames != 0;
    sdk->recordUniverses.clear();
    for (int i = 0; i < universeCount; ++i)
        sdk->recordUniverses << UniverseEntry(quint16(universes[i] & 0x7FFF), 512);
    sdk->recordingV2 = true;
    sdk->recordIndex = 0;
    sdk->firstTsUs = 0;
    sdk->lastTsUs = 0;
    sdk->error.clear();
    return 0;
}

ANS_API int ans_record_packet(ArtNetSdk* sdk, long long timestampUs,
                              const unsigned char* packet, int length) {
    if (!sdk || !sdk->recordingV2 || !sdk->v2Writer) {
        setErr(sdk, QStringLiteral("尚未开始 v2 录制"));
        return -1;
    }
    if (!packet || length <= 0) {
        setErr(sdk, QStringLiteral("原始包为空"));
        return -1;
    }

    RecordFrame f;
    f.flags = FRAME_FLAG_DATA_CHANGED;
    f.rawPackets.append(QByteArray(reinterpret_cast<const char*>(packet), length));
    if (sdk->v2TimecodeHasFrames) {
        f.smpte = smpteFromTimestampUs(timestampUs, quint16(sdk->recordFps));
        f.smpte.dropFrame = (sdk->recordFps == 2997 || sdk->recordFps == 5994);
        f.smpte.valid = true;
    } else {
        f.timestampUs = timestampUs;
    }

    if (sdk->recordIndex == 0) sdk->firstTsUs = timestampUs;
    sdk->lastTsUs = timestampUs;
    if (!sdk->v2Writer->writeFrame(f)) {
        setErr(sdk, QStringLiteral("写入原始包失败"));
        return -1;
    }
    ++sdk->recordIndex;
    return 0;
}

/* ================= 自检 ================= */

ANS_API int ans_selftest(void) {
    const QString path = QDir::temp().filePath("artnet_sdk_selftest.artrec");
    QFile::remove(path);

    const int recordFrames = 1801;   // 需覆盖 00:01:00 位置才能校验丢帧转换
    const int pushFrames = 30;
    const int uni = 0;

    ArtNetSdk *sdk = ans_create();
    int result = 0;
    QString detail;

    // 1) 录制 30 帧, CH1 = 帧号 * 8
    if (ans_start_recording(sdk, path.toUtf8().constData(), 30, &uni, 1) != 0) {
        result = 1;
        detail = QStringLiteral("录制启动失败: %1").arg(qs(ans_last_error(sdk)));
    } else {
        for (int i = 0; i < recordFrames; ++i) {
            QByteArray dmx(512, 0);
            dmx[0] = char((i * 8) & 0xFF);
            const unsigned char *arr[1] = { reinterpret_cast<const unsigned char*>(dmx.constData()) };
            const int lens[1] = { 512 };
            if (ans_record_frame(sdk, qint64(i) * 33333, &uni, arr, lens, 1) != 0) {
                result = 2;
                detail = QStringLiteral("写入帧 %1 失败").arg(i);
                break;
            }
        }
        if (result == 0) ans_stop_recording(sdk);
    }

    QUdpSocket rx;
    if (result == 0 && !rx.bind(QHostAddress(QHostAddress::LocalHost), 0)) {
        result = 3;
        detail = QStringLiteral("UDP 绑定失败");
    }

    // 取最后一个 ArtDmx 包的 CH1 值
    // 线上格式 (commit 03875f7 起): d[18]=DMX 起始码 0x00, 通道数据自 d[19] 起
    auto ch1Of = [](const QByteArray &p) -> int {
        if (p.size() < 19 + 512) return -1;
        if (std::memcmp(p.constData(), "Art-Net\0", 8) != 0) return -1;
        const auto *d = reinterpret_cast<const uchar*>(p.constData());
        if (quint16(d[8] | (d[9] << 8)) != 0x5000) return -1;
        return int(d[19]);
    };
    auto drainRx = [&rx]() {
        while (rx.hasPendingDatagrams()) {
            QByteArray d;
            d.resize(int(rx.pendingDatagramSize()));
            rx.readDatagram(d.data(), d.size());
        }
    };
    auto readLast = [&rx](int timeoutMs, QByteArray *pkt) -> bool {
        if (!rx.waitForReadyRead(timeoutMs)) return false;
        bool got = false;
        while (rx.hasPendingDatagrams()) {
            QByteArray d;
            d.resize(int(rx.pendingDatagramSize()));
            if (rx.readDatagram(d.data(), d.size()) < 0) break;
            if (pkt) *pkt = d;
            got = true;
        }
        return got;
    };

    if (result == 0) {
        if (ans_open_recording(sdk, path.toUtf8().constData()) != 0) {
            result = 4;
            detail = QStringLiteral("打开录制失败: %1").arg(qs(ans_last_error(sdk)));
        } else if (ans_add_artnet_target(sdk, "127.0.0.1", rx.localPort()) <= 0
                   || ans_start_outputs(sdk) != 0) {
            result = 5;
            detail = QStringLiteral("输出启动失败: %1").arg(qs(ans_last_error(sdk)));
        } else {
            // 2) 宿主推送 30 个时间码 → 应输出 30 帧
            for (int i = 0; i < pushFrames; ++i)
                ans_set_timecode(sdk, qint64(i) * 1000000LL / 30, 30);

            int received = 0, bad = 0;
            rx.waitForReadyRead(300);
            while (rx.hasPendingDatagrams()) {
                QByteArray p;
                p.resize(int(rx.pendingDatagramSize()));
                if (rx.readDatagram(p.data(), p.size()) < 0) break;
                ++received;
                if (ch1Of(p) < 0 || ch1Of(p) % 8 != 0) ++bad;
            }
            const int sent = ans_frames_sent(sdk);
            if (sent != pushFrames || received < pushFrames - 2 || bad != 0) {
                result = 6;
                detail = QStringLiteral("推送时间码: 发送 %1/%2, 接收 %3, 异常包 %4")
                             .arg(sent).arg(pushFrames).arg(received).arg(bad);
            }
        }
    }

    // 3) SMPTE 字符串 / 丢帧 / 偏移 / 帧号 / 文件信息
    if (result == 0) {
        QString step;
        QByteArray pkt;

        drainRx();
        if (ans_set_timecode_string(sdk, "00:00:00:10", 30) != 0) {
            step = "SMPTE 字符串解析";
            result = 7;
        } else if (!readLast(300, &pkt) || ans_current_frame(sdk) != 10 || ch1Of(pkt) != 80) {
            step = QStringLiteral("SMPTE 定位 (帧 %1, CH1 %2)")
                       .arg(ans_current_frame(sdk)).arg(ch1Of(pkt));
            result = 7;
        }

        if (result == 0) {
            drainRx();
            // 非丢帧: 00:01:00:00 @30 = 第 1800 帧
            if (ans_set_timecode_string(sdk, "00:01:00:00", 30) != 0
                || !readLast(300, &pkt)
                || ans_current_frame(sdk) != 1800 || ch1Of(pkt) != 64) {
                step = QStringLiteral("SMPTE 分钟位 (帧 %1, CH1 %2)")
                           .arg(ans_current_frame(sdk)).arg(ch1Of(pkt));
                result = 8;
            }
        }

        if (result == 0) {
            drainRx();
            // 29.97 丢帧: 00:01:00;00 = 1800 - 2 = 第 1798 帧 (整分钟丢 2 帧)
            if (ans_set_timecode_string(sdk, "00:01:00;00", 2997) != 0
                || !readLast(300, &pkt)
                || ans_current_frame(sdk) != 1798 || ch1Of(pkt) != 48) {
                step = QStringLiteral("丢帧时间码 (帧 %1, CH1 %2)")
                           .arg(ans_current_frame(sdk)).arg(ch1Of(pkt));
                result = 8;
            }
        }

        if (result == 0) {
            drainRx();
            ans_set_timecode_offset(sdk, 3600LL * 1000000LL);   // 01:00:00:00 → 文件第 0 帧
            if (ans_set_timecode_string(sdk, "01:00:00:20", 30) != 0
                || !readLast(300, &pkt)
                || ans_current_frame(sdk) != 20 || ch1Of(pkt) != 160) {
                step = QStringLiteral("时间码偏移 (帧 %1, CH1 %2)")
                           .arg(ans_current_frame(sdk)).arg(ch1Of(pkt));
                result = 9;
            }
        }

        if (result == 0) {
            drainRx();
            if (ans_set_timecode_frame(sdk, 5, 30) != 0
                || !readLast(300, &pkt)
                || ans_current_frame(sdk) != 5 || ch1Of(pkt) != 40) {
                step = QStringLiteral("帧号驱动 (帧 %1, CH1 %2)")
                           .arg(ans_current_frame(sdk)).arg(ch1Of(pkt));
                result = 10;
            }
        }

        AnsPlaybackInfo info;
        if (result == 0 && (ans_playback_info(sdk, &info) != 0
                            || info.totalFrames != recordFrames
                            || info.frameRateX100 != 3000
                            || info.universeCount != 1)) {
            step = QStringLiteral("文件信息 (帧率x100 %1, 总帧 %2, 域 %3)")
                       .arg(info.frameRateX100).arg(info.totalFrames).arg(info.universeCount);
            result = 11;
        }

        ans_set_timecode_offset(sdk, 0);

        if (result == 0) {
            drainRx();
            // 29.97 便捷入口: 00:01:00:00 (非丢帧) = 第 1800 帧
            if (ans_set_timecode_smpte(sdk, 0, 1, 0, 0, 2997) != 0
                || !readLast(300, &pkt)
                || ans_current_frame(sdk) != 1800 || ch1Of(pkt) != 64) {
                step = QStringLiteral("SMPTE 便捷入口 (帧 %1, CH1 %2)")
                           .arg(ans_current_frame(sdk)).arg(ch1Of(pkt));
                result = 12;
            }
        }

        if (result == 0) {
            detail = QStringLiteral("录制 %1 帧 → 推送时间码 %2/%2 → SMPTE/丢帧/偏移/帧号/文件信息 → PASS")
                         .arg(recordFrames).arg(pushFrames);
        } else {
            detail = step;
        }
    }

    ans_destroy(sdk);
    QFile::remove(path);

    g_selftestText = detail;
    return result;
}

ANS_API const char* ans_selftest_result(void) {
    static QByteArray buf;
    buf = g_selftestText.toUtf8();
    return buf.constData();
}

} // extern "C"

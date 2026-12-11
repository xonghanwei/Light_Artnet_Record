// ArtNetRecorderMainWindow.cpp — SCADA 全功能面板实现
#include "ArtNetRecorderMainWindow.h"
#include "DmxMultiSink.h"
#include "MediaPlayerPanel.h"
#include "AudioWaveformView.h"
#include <QDateTime>
#include <QElapsedTimer>
#include <QCloseEvent>
#include <QHeaderView>
#include <QFileDialog>
#include <QGroupBox>
#include <QUdpSocket>
#include <QNetworkDatagram>
#include <QNetworkInterface>
#include <QRandomGenerator>
#include <QRegularExpression>
#include <QScrollArea>
#include <QGuiApplication>
#include <QScreen>
#include <QStyle>
#include <QSerialPort>
#include <QSerialPortInfo>
#include <QStandardItemModel>
#include <QCompleter>
#include <QIntValidator>
#include <QStandardPaths>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonArray>
#include <QCoreApplication>
#include <QDir>
#include <QDate>
#include "output/ArtNetSender.h"
#include "output/Dmx512Sender.h"
#include "output/ArtNetCdcBridge.h"
#include "recorder/ArtRecPacketRecorder.h"
#include "core/Logger.h"
#include "protocol/sources/NpuSource.h"
#include "protocol/sources/MaNet2Source.h"
#include <cstring>
#include <algorithm>

#if defined(Q_OS_WIN)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#  include <mmsystem.h>
#endif

// ============================================================
// 枚举本机 WinMM MIDI 设备填入下拉框 (name 同时作显示文本与 userData)
// isInput=true → midiInGetNumDevs/midiInGetDevCaps; false → midiOut*
// ============================================================
static void fillMidiDeviceList(QComboBox *combo, bool isInput) {
    if (!combo) return;
    combo->clear();
#if defined(Q_OS_WIN)
    if (isInput) {
        const UINT count = midiInGetNumDevs();
        for (UINT i = 0; i < count; ++i) {
            MIDIINCAPS caps;
            std::memset(&caps, 0, sizeof(caps));
            if (midiInGetDevCaps(i, &caps, sizeof(caps)) != MMSYSERR_NOERROR) continue;
            const QString name = QString::fromWCharArray(caps.szPname).trimmed();
            if (!name.isEmpty()) combo->addItem(name, name);
        }
    } else {
        const UINT count = midiOutGetNumDevs();
        for (UINT i = 0; i < count; ++i) {
            MIDIOUTCAPS caps;
            std::memset(&caps, 0, sizeof(caps));
            if (midiOutGetDevCaps(i, &caps, sizeof(caps)) != MMSYSERR_NOERROR) continue;
            const QString name = QString::fromWCharArray(caps.szPname).trimmed();
            if (!name.isEmpty()) combo->addItem(name, name);
        }
    }
#else
    Q_UNUSED(isInput);
#endif
}

#if defined(ARTNET_WITH_FFMPEG)
extern "C" {
#include <libavutil/avutil.h>
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
}
#endif

// ============================================================
// 探测媒体文件信息 (视频/音频时间码源专用, UI 不提供手动帧率):
// fps      = 视频流 avg_frame_rate (无效时退 r_frame_rate);
// hasAudio = 容器内是否含音频流 (音频时间码源启动前校验"有没有声音");
// ARTNET_WITH_FFMPEG 未定义或打开/探测失败返回 {0, false}。
// ============================================================
struct MediaProbeResult {
    int  fps      = 0;
    bool hasAudio = false;
};

static MediaProbeResult probeMediaFile(const QString &path) {
    MediaProbeResult res;
#if defined(ARTNET_WITH_FFMPEG)
    if (path.isEmpty()) return res;
    AVFormatContext *fmt = nullptr;
    const QByteArray utf8 = path.toUtf8();
    if (avformat_open_input(&fmt, utf8.constData(), nullptr, nullptr) != 0 || !fmt)
        return res;
    if (avformat_find_stream_info(fmt, nullptr) >= 0) {
        for (unsigned i = 0; i < fmt->nb_streams; ++i) {
            const AVStream *st = fmt->streams[i];
            if (!st || !st->codecpar) continue;
            if (st->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) {
                res.hasAudio = true;
            } else if (st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO && res.fps <= 0) {
                AVRational r = st->avg_frame_rate;
                if (r.num <= 0 || r.den <= 0) r = st->r_frame_rate;
                if (r.num > 0 && r.den > 0) {
                    const double v = av_q2d(r);
                    if (v >= 1.0 && v <= 1000.0) res.fps = int(v + 0.5);
                }
            }
        }
    }
    avformat_close_input(&fmt);
#else
    Q_UNUSED(path);
#endif
    return res;
}

// ============================================================
// 播放器主时钟 (ISyncClock) — 音视频时间码源联动录制:
// 播放器播放时间码源"媒体文件"并给出位置, 时间码由播放器位置同步,
// 引擎按此节拍录制, 保证录制时间线与所看/所听严格一致。
// 启停只认"时间码源配置"卡按钮; 播放器自身按键不再触发录制。
// ============================================================
class PlayerSyncClock : public ISyncClock {
public:
    PlayerSyncClock(MediaPlayerPanel *player, int fps, QObject *parent = nullptr)
        : ISyncClock(parent), m_player(player), m_fps(fps > 0 ? fps : 30) {
        m_timer.setTimerType(Qt::PreciseTimer);
        connect(&m_timer, &QTimer::timeout, this, [this]{
            if (!m_player) return;
            const qint64 pos = m_player->positionMs();
            if (pos < m_lastPosMs - 500) {          // 播完循环回到开头
                m_accumMs  += m_lastPosMs - m_baseMs;
                m_baseMs    = pos;
                m_lastFrame = -1;
            }
            m_lastPosMs = pos;
            const qint64 tsUs = (m_accumMs + pos - m_baseMs) * 1000;
            const qint64 fi   = tsUs * m_fps / 1000000;
            if (fi == m_lastFrame) return;          // 播放器暂停/未到下一帧
            m_lastFrame = fi;
            m_lastTsUs  = tsUs;
            emit frameTick(fi, tsUs);
        });
    }
    QString clockName() const override { return tr("播放器主时钟 (AV)"); }
    SyncClockType clockType() const override { return m_type; }
    bool start(const SyncClockConfig &cfg) override {
        if (cfg.frameRate > 0) m_fps = cfg.frameRate;
        m_type   = cfg.clockType;
        m_baseMs = m_player ? m_player->positionMs() : 0;
        m_lastPosMs = m_baseMs;
        m_accumMs = 0; m_lastTsUs = -1; m_lastFrame = -1;
        m_timer.start(qMax(4, 1000 / qMax(1, m_fps * 2)));   // 2 倍频采样帧边界
        m_running = true;
        return true;
    }
    void stop() override { m_timer.stop(); m_running = false; }
    bool isRunning() const override { return m_running; }
    qint64 currentTimestampUs() const override { return m_running ? m_lastTsUs : -1; }
    int frameRate() const override { return m_fps; }
private:
    MediaPlayerPanel *m_player;
    QTimer m_timer;
    int m_fps;
    bool m_running = false;
    SyncClockType m_type = SyncClockType::VideoFile;
    qint64 m_baseMs = 0;      // 启动时播放器位置
    qint64 m_accumMs = 0;     // 循环累计
    qint64 m_lastPosMs = 0;
    qint64 m_lastTsUs = -1;
    qint64 m_lastFrame = -1;
};

// ============================================================
// sACN (ANSI E1.31) 收发实现 — 生产层尚未提供 SacnSource/SacnSink,
// 这里在 UI 测试层内嵌一个符合 E1.31 的收发实现, 用于功能验证.
// 包结构 (638 字节):
//   [0..3]    Preamble 0x0010 / Postamble 0x0000
//   [4..15]   ACN Packet Identifier "ASC-E1.17\0\0\0"
//   [16..17]  Root Flags+Length       [18..21] Root Vector = 0x04
//   [22..37]  CID (16B source id)
//   [38..39]  Framing Flags+Length    [40..43] Framing Vector = 0x02
//   [44..107] Source Name (64B)       [108] Priority
//   [109..110] Reserved               [111..112] Sync Address
//   [113] Sequence                    [114] Options
//   [115..116] Universe (1-63999)     [117..118] DMP Flags+Length
//   [119] DMP Vector = 0x02           [120] Start Code
//   [121..632] DMX 512
// ============================================================
static constexpr int kE131PacketSize = 638;

static QHostAddress sacnMulticastAddress(quint16 universe) {
    // 239.255.(universe>>8).(universe&0xFF)
    return QHostAddress(quint32(0xEFFF0000u) | quint32(universe));
}

static QByteArray buildE131Packet(quint16 universe, const QByteArray &dmx, const QByteArray &cid,
                                  quint8 priority, quint8 seq, quint8 options) {
    QByteArray pkt(kE131PacketSize, 0);
    auto *d = reinterpret_cast<uchar*>(pkt.data());

    d[0] = 0x00; d[1] = 0x10;              // Preamble Size = 0x0010
    d[2] = 0x00; d[3] = 0x00;              // Post-amble Size = 0
    std::memcpy(d + 4, "ASC-E1.17", 9);    // ACN Packet Identifier

    const quint16 rootLen = quint16(kE131PacketSize - 16);
    d[16] = quint8(0x70 | (rootLen >> 8)); d[17] = quint8(rootLen & 0xFF);
    d[18] = 0x00; d[19] = 0x00; d[20] = 0x00; d[21] = 0x04;   // Root Vector

    QByteArray c = cid;
    if (c.size() != 16) c = QByteArray(16, 0);
    std::memcpy(d + 22, c.constData(), 16);                    // CID

    const quint16 frameLen = quint16(kE131PacketSize - 38);
    d[38] = quint8(0x70 | (frameLen >> 8)); d[39] = quint8(frameLen & 0xFF);
    d[40] = 0x00; d[41] = 0x00; d[42] = 0x00; d[43] = 0x02;   // Framing Vector

    std::memcpy(d + 44, "Light Artnet Record", 19);            // Source Name
    d[108] = priority;                                         // Priority
    d[111] = 0; d[112] = 0;                                    // Sync Address
    d[113] = seq;                                              // Sequence
    d[114] = options;                                          // Options
    d[115] = quint8(universe >> 8); d[116] = quint8(universe & 0xFF); // Universe

    const quint16 dmpLen = quint16(kE131PacketSize - 117);
    d[117] = quint8(0x70 | (dmpLen >> 8)); d[118] = quint8(dmpLen & 0xFF);
    d[119] = 0x02;                                             // DMP Vector
    d[120] = 0x00;                                             // Start Code
    int n = qMin<int>(512, dmx.size());
    std::memcpy(d + 121, dmx.constData(), n);
    return pkt;
}

static QByteArray makeTestCid() {
    QByteArray cid(16, 0);
    for (int i = 0; i < 16; ++i) cid[i] = char(QRandomGenerator::global()->bounded(256));
    return cid;
}

// sACN 输入 Source (E1.31 单播/组播接收)
class SacnSourceImpl : public IProtocolSource {
public:
    ~SacnSourceImpl() override { stop(); }
    ProtocolType protocolType() const override { return ProtocolType::Sacn; }
    QString protocolName() const override { return "sACN (E1.31)"; }

    bool start(const ConnectionParams &p) override {
        if (m_running) stop();
        m_socket = new QUdpSocket(this);
        if (!m_socket->bind(QHostAddress(p.localBindAddress.isEmpty() ? "0.0.0.0" : p.localBindAddress),
                            p.localPort ? p.localPort : 5568,
                            QUdpSocket::ShareAddress | QUdpSocket::ReuseAddressHint)) {
            emit errorOccurred(tr("sACN 绑定失败 :%1").arg(p.localPort ? p.localPort : 5568));
            delete m_socket; m_socket = nullptr; return false;
        }
        m_universe = p.filterUniverses.isEmpty() ? 1 : p.filterUniverses.first();
        // 加入对应组播组
        m_socket->joinMulticastGroup(sacnMulticastAddress(m_universe));
        connect(m_socket, &QUdpSocket::readyRead, this, [this]{ onReadyRead(); });
        m_running = true;
        emit statusChanged(tr("sACN 监听 %1:%2, 组播 %3")
                               .arg(p.localBindAddress).arg(p.localPort ? p.localPort : 5568)
                               .arg(sacnMulticastAddress(m_universe).toString()));
        return true;
    }
    void stop() override {
        if (m_socket) {
            m_socket->leaveMulticastGroup(sacnMulticastAddress(m_universe));
            m_socket->close(); m_socket->deleteLater(); m_socket = nullptr;
        }
        m_running = false;
    }
    bool isRunning() const override { return m_running; }
    void setFilterUniverses(const QList<quint16> &u) override { if (!u.isEmpty()) m_universe = u.first(); }
    quint64 framesReceived() const override { return m_count; }

    // UI 读取 (来源信息)
    QByteArray lastCid;
    quint8 lastPriority = 0;
    quint8 lastOptions = 0;
    quint16 lastUniverse = 0;

private:
    void onReadyRead() {
        while (m_socket && m_socket->hasPendingDatagrams()) {
            QNetworkDatagram dg = m_socket->receiveDatagram();
            const QByteArray p = dg.data();
            if (p.size() < 126) continue;
            const auto *d = reinterpret_cast<const uchar*>(p.constData());
            if (std::memcmp(d + 4, "ASC-E1.17", 9) != 0) continue;
            if (!(d[21] == 0x04 && d[43] == 0x02 && d[119] == 0x02)) continue;

            LightFrame f;
            f.sourceProtocol = ProtocolType::Sacn;
            f.universe = quint16(d[115] << 8 | d[116]);
            f.universeRaw = quint8(f.universe & 0xFF);
            f.sequence = d[113];
            f.timestampUs = QDateTime::currentMSecsSinceEpoch() * 1000;
            int startCode = d[120];
            if (startCode != 0x00) continue;   // 只处理 DMX 起始码
            const int dmpLen = ((d[117] & 0x0F) << 8) | d[118];
            int dataLen = qMin<int>(qMax(0, dmpLen - 1), 512);
            f.dmxData = p.mid(121, dataLen);
            if (f.dmxData.size() < qMin(512, p.size() - 121))
                f.dmxData = p.mid(121, qMin(512, p.size() - 121));

            lastCid = p.mid(22, 16);
            lastPriority = d[108];
            lastOptions = d[114];
            lastUniverse = f.universe;
            m_count++;
            emit frameReceived(f);
        }
    }

    QUdpSocket *m_socket = nullptr;
    bool m_running = false;
    quint64 m_count = 0;
    quint16 m_universe = 1;
};

// sACN 输出 Sink (E1.31 发送)
class SacnSinkImpl : public IProtocolSink {
public:
    ~SacnSinkImpl() override { stop(); }
    ProtocolType protocolType() const override { return ProtocolType::Sacn; }
    QString protocolName() const override { return "sACN (E1.31)"; }

    bool start(const ConnectionParams &p) override {
        if (m_running) stop();
        m_socket = new QUdpSocket(this);
        if (!m_socket->bind(QHostAddress(QHostAddress::AnyIPv4), 0)) {
            emit errorOccurred(tr("sACN 发送 socket 绑定失败"));
            delete m_socket; m_socket = nullptr; return false;
        }
        m_port = p.remotePort ? p.remotePort : 5568;
        universe = p.filterUniverses.isEmpty() ? 1 : p.filterUniverses.first();
        m_target = p.remoteAddress.isEmpty()
                       ? sacnMulticastAddress(universe)
                       : QHostAddress(p.remoteAddress);
        if (m_cid.size() != 16) m_cid = makeTestCid();
        m_running = true;
        emit started(tr("sACN → %1:%2, Universe %3, 优先级 %4")
                         .arg(m_target.toString()).arg(m_port).arg(universe).arg(priority));
        return true;
    }
    void stop() override {
        if (m_socket) { m_socket->close(); m_socket->deleteLater(); m_socket = nullptr; }
        m_running = false;
        emit stopped();
    }
    bool isRunning() const override { return m_running; }

    bool sendFrame(const LightFrame &f) override {
        if (!m_running || !m_socket) return false;
        QByteArray pkt = buildE131Packet(universe, f.dmxData, m_cid, priority, m_seq++, 0x00);
        qint64 sent = m_socket->writeDatagram(pkt, m_target, m_port);
        if (sent < 0) { emit sendError(m_socket->errorString()); return false; }
        m_sent++;
        emit frameSent(universe, 1);
        return true;
    }
    void blackout() override {
        LightFrame frame;
        frame.sourceProtocol = ProtocolType::Sacn;
        frame.universe = universe;
        frame.dmxData = QByteArray(ArtNet::DMX_CHANNEL_COUNT, '\0');
        sendFrame(frame);
    }
    quint64 framesSent() const override { return m_sent; }

    quint16 universe = 1;
    quint8  priority = 100;

private:
    QUdpSocket *m_socket = nullptr;
    bool m_running = false;
    quint64 m_sent = 0;
    quint8 m_seq = 0;
    quint16 m_port = 5568;
    QHostAddress m_target;
    QByteArray m_cid;
};

// ============================================================
// 辅助: 创建 SCADA 卡片 (带标题 + 可自定义 body)
// ============================================================
QFrame *ArtNetRecorderMainWindow::createCard(const QString &title, QWidget *content) {
    auto *card = new QFrame(content->parentWidget());
    card->setProperty("role", "card");
    auto *v = new QVBoxLayout(card);
    v->setContentsMargins(0, 0, 0, 0);
    v->setSpacing(0);

    auto *titleLabel = new QLabel(title, card);
    titleLabel->setProperty("role", "card-title");
    v->addWidget(titleLabel);

    auto *sep = new QFrame(card);
    sep->setProperty("role", "card-header-sep");
    sep->setFrameShape(QFrame::HLine);
    v->addWidget(sep);

    auto *body = new QFrame(card);
    body->setProperty("role", "card-body");
    auto *bodyLayout = new QVBoxLayout(body);
    bodyLayout->setContentsMargins(0, 0, 0, 0);
    bodyLayout->addWidget(content);
    v->addWidget(body, 1);

    return card;
}

QLabel *ArtNetRecorderMainWindow::createValNumber(const QString &val, int size) {
    auto *l = new QLabel(val);
    if (size >= 20) l->setProperty("role", "val-number");
    else            l->setProperty("role", "val-number-sm");
    return l;
}
QLabel *ArtNetRecorderMainWindow::createValLabel(const QString &text) {
    auto *l = new QLabel(text);
    l->setProperty("role", "val-label");
    return l;
}

// 通道电平面板: 顶部参数行 (域/子网/Universe/帧率/总帧/时间码) + 16 通道柱状图
QWidget *ArtNetRecorderMainWindow::createChannelPanel(QLabel **lblInfo,
                                                      DmxChannelBars **bars,
                                                      QWidget *parent) {
    auto *wrap = new QWidget(parent);
    auto *v = new QVBoxLayout(wrap);
    v->setContentsMargins(0, 0, 0, 0);
    v->setSpacing(3);

    auto *info = new QLabel(tr("域 0 · 子网 0 · Universe 0 · 帧率 --\n总帧 0 · 时间码 --:--:--:--"), wrap);
    info->setStyleSheet("color: #7f96b0; font-size: 11px;");
    info->setTextInteractionFlags(Qt::TextSelectableByMouse);

    auto *b = new DmxChannelBars(wrap);

    v->addWidget(info);
    v->addWidget(b);
    *lblInfo = info;
    *bars = b;
    return wrap;
}

void ArtNetRecorderMainWindow::updateChannelPanel(QLabel *lblInfo, quint16 universe,
                                                  double fps, quint64 totalFrames,
                                                  qint64 relTsUs) {
    if (!lblInfo) return;

    // Art-Net 15 位 Universe: Net(7) | Sub-Net(4) | Universe(4)
    const int net   = (universe >> 8) & 0x7F;
    const int sub   = (universe >> 4) & 0x0F;
    const int uni   = universe & 0x0F;

    QString fpsText = fps > 0.05 ? QString::number(fps, 'f', 1) + " fps" : "--";

    QString tc = "--:--:--:--";
    if (relTsUs >= 0) {
        const qint64 totalSec = relTsUs / 1000000;
        const int h = int(totalSec / 3600);
        const int m = int((totalSec / 60) % 60);
        const int s = int(totalSec % 60);
        const int f = fps > 0.05
                          ? int((relTsUs % 1000000) * fps / 1000000.0)
                          : 0;
        tc = QString("%1:%2:%3:%4")
                 .arg(h, 2, 10, QChar('0'))
                 .arg(m, 2, 10, QChar('0'))
                 .arg(s, 2, 10, QChar('0'))
                 .arg(f, 2, 10, QChar('0'));
    }

    lblInfo->setText(QString("域 %1 · 子网 %2 · Universe %3 · 帧率 %4\n总帧 %5 · 时间码 %6")
                         .arg(net).arg(sub).arg(uni).arg(fpsText)
                         .arg(totalFrames).arg(tc));
}

// ===== 实时输入 / 实时输出页 =====
// 单行信息格式 (对应参考图): net / subnet / Universe / 帧率 / 总帧 / 时间码 / 时间长度
QString ArtNetRecorderMainWindow::formatLiveInfoLine(quint16 universe, double fps,
                                                     quint64 totalFrames, qint64 relTsUs) {
    const int net = (universe >> 8) & 0x7F;
    const int sub = (universe >> 4) & 0x0F;
    const int uni = universe & 0x0F;

    const QString fpsText = fps > 0.05 ? QString::number(fps, 'f', 1) + " fps" : "--";

    QString tc = "--:--:--:--";
    qint64 secs = 0;
    if (relTsUs > 0) {
        secs = relTsUs / 1000000;
        const int h = int(secs / 3600);
        const int m = int((secs / 60) % 60);
        const int s = int(secs % 60);
        const int f = fps > 0.05 ? int((relTsUs % 1000000) * fps / 1000000.0) : 0;
        tc = QString("%1:%2:%3:%4")
                 .arg(h, 2, 10, QChar('0'))
                 .arg(m, 2, 10, QChar('0'))
                 .arg(s, 2, 10, QChar('0'))
                 .arg(f, 2, 10, QChar('0'));
    }

    const int lh = int(secs / 3600);
    const int lm = int((secs / 60) % 60);
    const int ls = int(secs % 60);
    const QString dur = QString("%1:%2:%3")
                            .arg(lh, 2, 10, QChar('0'))
                            .arg(lm, 2, 10, QChar('0'))
                            .arg(ls, 2, 10, QChar('0'));

    return QString("net：%1    subnet：%2    Universe：%3 · 帧率: %4 · 总帧: %5    时间码: %6    时间长度：%7")
        .arg(net).arg(sub).arg(uni).arg(fpsText).arg(totalFrames).arg(tc).arg(dur);
}

// ============================================================
// 实时输入/输出: 多域(Universe)缓存与切换显示
// 解码器一次最多接收 16 个域, 每个域各自缓存最新 512 通道
// ============================================================
void ArtNetRecorderMainWindow::updateLiveUniverseCombo(bool isInput, quint16 universe) {
    QComboBox *cmb = isInput ? m_cmbLiveInUniverse : m_cmbLiveOutUniverse;
    if (!cmb || cmb->findData(universe) >= 0) return;

    // 首个域到达时清掉"等待数据"占位项
    if (cmb->count() == 1 && cmb->itemData(0).toUInt() == 0xFFFF)
        cmb->clear();

    const quint16 net = (universe >> 8) & 0x7F;
    const quint16 sub = (universe >> 4) & 0x0F;
    const quint16 uni = universe & 0x0F;
    cmb->addItem(tr("域 %1  (net %2 / subnet %3 / Universe %4)")
                     .arg(universe).arg(net).arg(sub).arg(uni), universe);

    // Art-Net 4 最多 32768 个域, 下拉列表可容纳大量条目
    cmb->setMaxVisibleItems(20);
    QLabel *cnt = isInput ? m_lblLiveInUniCount : m_lblLiveOutUniCount;
    if (cnt) {
        const int n = (isInput ? m_liveInMap : m_liveOutMap).size();
        cnt->setText(tr("已收 %1 个域").arg(n));
    }

    quint16 &sel = isInput ? m_liveInUniverse : m_liveOutUniverse;
    if (sel == 0xFFFF) {
        // 自动选中第一个到达的域
        sel = universe;
        cmb->setCurrentIndex(cmb->count() - 1);
    }
}

void ArtNetRecorderMainWindow::feedLiveUniverse(bool isInput, quint16 universe,
                                                const QByteArray &dmx, qint64 tsUs) {
    QHash<quint16, LiveUniverseData> &map = isInput ? m_liveInMap : m_liveOutMap;
    LiveUniverseData &d = map[universe];
    d.dmx = dmx;
    d.frames++;
    if (d.firstTsUs == 0) d.firstTsUs = tsUs;
    d.lastTsUs = tsUs;
    if (d.lastTsUs > d.firstTsUs)
        d.fps = double(d.frames - 1) * 1000000.0 / double(d.lastTsUs - d.firstTsUs);

    // 活跃标记用"数据到达时刻"(墙钟), 不用帧时间码: 重演帧时码从 0 起 (文件原始时码),
    // 若用 tsUs 则与当前时刻差恒超阈值, 导航"● 有数据"不亮 (录制时两者近似才恰好正常)
    const qint64 arriveUs = QDateTime::currentMSecsSinceEpoch() * 1000;
    if (isInput) m_liveInActiveUs = arriveUs;
    else         m_liveOutActiveUs = arriveUs;

    updateLiveUniverseCombo(isInput, universe);

    const quint16 sel = isInput ? m_liveInUniverse : m_liveOutUniverse;
    if (sel == universe) applyLiveUniverse(isInput);
}

void ArtNetRecorderMainWindow::applyLiveUniverse(bool isInput) {
    DmxChannelBars *bars = isInput ? m_liveInBars : m_liveOutBars;
    QLabel *info = isInput ? m_liveInInfo : m_liveOutInfo;
    if (!bars) return;

    const quint16 sel = isInput ? m_liveInUniverse : m_liveOutUniverse;
    const QHash<quint16, LiveUniverseData> &map = isInput ? m_liveInMap : m_liveOutMap;
    auto it = map.constFind(sel);
    if (it == map.constEnd()) {
        bars->clear();
        if (info) info->setText(formatLiveInfoLine(0, 0.0, 0, 0));
        return;
    }

    bars->setData(it->dmx);
    if (info)
        info->setText(formatLiveInfoLine(sel, it->fps, it->frames,
                                         it->lastTsUs - it->firstTsUs));
}

QWidget *ArtNetRecorderMainWindow::buildPageLiveInput()  { return buildLivePage(true); }
QWidget *ArtNetRecorderMainWindow::buildPageLiveOutput() { return buildLivePage(false); }

QWidget *ArtNetRecorderMainWindow::buildLivePage(bool isInput) {
    auto *page = new QWidget;
    auto *root = new QVBoxLayout(page);
    root->setContentsMargins(14, 14, 14, 14);
    root->setSpacing(10);

    // --- 顶部信息卡 ---
    auto *infoBody = new QWidget;
    auto *infoLay = new QVBoxLayout(infoBody);
    infoLay->setContentsMargins(0, 0, 0, 0);
    auto *info = new QLabel(formatLiveInfoLine(0, 0.0, 0, 0));
    info->setStyleSheet("color: #8fb3d9; font-size: 14px; font-family: Consolas;");
    info->setWordWrap(true);
    info->setTextInteractionFlags(Qt::TextSelectableByMouse);
    infoLay->addWidget(info);
    root->addWidget(createCard(isInput ? tr("实时输入状态") : tr("实时输出状态"), infoBody));

    // --- 通道卡 (分页) ---
    auto *chanBody = new QWidget;
    auto *chanLay = new QVBoxLayout(chanBody);
    chanLay->setContentsMargins(0, 0, 0, 0);
    chanLay->setSpacing(8);

    auto *navRow = new QHBoxLayout;
    auto *btnPrev = new QPushButton(tr("◀ 上一页"));  btnPrev->setProperty("action", "icon");
    auto *btnNext = new QPushButton(tr("下一页 ▶"));  btnNext->setProperty("action", "icon");
    auto *pageLbl = new QLabel;
    pageLbl->setAlignment(Qt::AlignCenter);
    pageLbl->setStyleSheet("color: #00d4ff; font-family: Consolas; font-size: 12px;");

    // 域切换 (Art-Net 4 最多 32768 个域, 用下拉框 + 跳转框选择要监视的域)
    auto *cmbUni = new QComboBox;
    cmbUni->setMinimumWidth(260);
    cmbUni->setMaxVisibleItems(20);
    cmbUni->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    cmbUni->addItem(tr("域 -- (等待数据...)"), 0xFFFF);

    auto *spinJump = new QSpinBox;
    spinJump->setRange(0, 32767);
    spinJump->setKeyboardTracking(false);
    spinJump->setPrefix(tr("跳转域 "));
    spinJump->setFixedWidth(110);
    spinJump->setToolTip(tr("输入 Universe 编号后回车, 直接切换到该域 (需已收到该域数据)"));

    auto *uniCount = new QLabel(tr("已收 0 个域"));
    uniCount->setStyleSheet("color: #8fb3d9; font-size: 11px;");

    navRow->addWidget(new QLabel(tr("域:")));
    navRow->addWidget(cmbUni);
    navRow->addWidget(spinJump);
    navRow->addWidget(uniCount);
    navRow->addStretch();
    navRow->addWidget(btnPrev);
    navRow->addWidget(pageLbl);
    navRow->addWidget(btnNext);
    navRow->addStretch();
    chanLay->addLayout(navRow);

    connect(cmbUni, QOverload<int>::of(&QComboBox::currentIndexChanged),
            this, [this, isInput](int){
                QComboBox *c = isInput ? m_cmbLiveInUniverse : m_cmbLiveOutUniverse;
                if (!c) return;
                const quint16 u = quint16(c->currentData().toUInt());
                if (u == 0xFFFF) return;
                if (isInput) m_liveInUniverse = u; else m_liveOutUniverse = u;
                applyLiveUniverse(isInput);
            });

    // 输入 Universe 编号直接跳转
    connect(spinJump, QOverload<int>::of(&QSpinBox::valueChanged),
            this, [this, isInput](int v){
                QComboBox *c = isInput ? m_cmbLiveInUniverse : m_cmbLiveOutUniverse;
                if (!c) return;
                const int idx = c->findData(quint32(v));
                if (idx >= 0) c->setCurrentIndex(idx);
            });

    auto *bars = new DmxChannelBars(chanBody);
    chanLay->addWidget(bars, 1);
    root->addWidget(createCard(tr("通道值 (每页 16 通道) · 鼠标拖动推子可直接设定通道值"), chanBody), 1);

    // 拖动推子时把结果写入日志 (限流 150ms, 避免刷屏)
    auto *logThrottle = new QElapsedTimer;
    logThrottle->start();
    connect(bars, &DmxChannelBars::channelChanged, this,
            [this, logThrottle](int ch, int v){
                if (logThrottle->elapsed() < 150) return;
                logThrottle->restart();
                appendLog(tr("推子 CH%1 = %2").arg(ch + 1).arg(v), "info");
            });

    // 绑定成员
    if (isInput) {
        m_liveInInfo = info; m_liveInPage = pageLbl; m_liveInBars = bars;
        m_cmbLiveInUniverse = cmbUni;
        m_lblLiveInUniCount = uniCount;
    } else {
        m_liveOutInfo = info; m_liveOutPage = pageLbl; m_liveOutBars = bars;
        m_cmbLiveOutUniverse = cmbUni;
        m_lblLiveOutUniCount = uniCount;
    }

    auto applyPage = [this, isInput]{
        const int perPage = 16;
        const int total = 512;
        const int pages = (total + perPage - 1) / perPage;
        int &idx = isInput ? m_liveInPageIdx : m_liveOutPageIdx;
        idx = qBound(0, idx, pages - 1);
        DmxChannelBars *b = isInput ? m_liveInBars : m_liveOutBars;
        QLabel *lbl = isInput ? m_liveInPage : m_liveOutPage;
        if (b) b->setChannelWindow(idx * perPage, perPage);
        if (lbl)
            lbl->setText(tr("CH %1 - %2 / 512     第 %3 / %4 页")
                             .arg(idx * perPage + 1).arg(idx * perPage + perPage)
                             .arg(idx + 1).arg(pages));
    };

    connect(btnPrev, &QPushButton::clicked, this, [this, applyPage, isInput]{
        int &idx = isInput ? m_liveInPageIdx : m_liveOutPageIdx;
        --idx;
        applyPage();
    });
    connect(btnNext, &QPushButton::clicked, this, [this, applyPage, isInput]{
        int &idx = isInput ? m_liveInPageIdx : m_liveOutPageIdx;
        ++idx;
        applyPage();
    });

    if (isInput) m_liveInPageIdx = 0; else m_liveOutPageIdx = 0;
    applyPage();
    return page;
}

// ============================================================
// 构造
// ============================================================
ArtNetRecorderMainWindow::ArtNetRecorderMainWindow(QWidget *parent)
    : TestWindowBase(parent)
{
    // 无标题窗口: 标题栏留空, 仅保留系统框架

    // 启动定时刷新 (UI 数字 + 顶部时钟)
    m_uiTimer = new QTimer(this);
    m_uiTimer->setInterval(250);
    connect(m_uiTimer, &QTimer::timeout, this, &ArtNetRecorderMainWindow::tickUpdate);
    m_uiTimer->start();

    // ---- 黑匣子日志: 所有 LOG_* 同步持久化到 exe 目录 logs/ui_日期.log ----
    // (GUI 双击启动时 stdout 不可见, 排障取证全靠该文件; 按天分文件, 追加写)
    {
        const QString logDir = QCoreApplication::applicationDirPath() + "/logs";
        QDir().mkpath(logDir);
        const QString logPath = logDir + "/ui_" +
            QDate::currentDate().toString("yyyy-MM-dd") + ".log";
        Logger::instance().setLogFile(logPath);
        LOG_INFO(QString("黑匣子日志文件: %1").arg(logPath));
    }

    // 测试页周期任务已回退为"每任务独立 QTimer, 始终运行" (见 addStreamTask/addStatTask):
    // 分组时间片调度器曾按当前可见页门控执行, 导致切页后周期发送/统计停摆
}

ArtNetRecorderMainWindow::~ArtNetRecorderMainWindow() {
    if (m_cdcRecorder) { m_cdcRecorder->stop(); }
    if (m_cdcBridge) { m_cdcBridge->stop(); m_cdcBridge = nullptr; }
    if (m_clock)    { m_clock->stop();    delete m_clock;    m_clock = nullptr; }
    if (m_engine)   { m_engine->stop();   delete m_engine;   m_engine = nullptr; }
}

// ============================================================
// 重写 TestWindowBase::setupContent — 搭建左侧导航 + 右侧 Stacked
// ============================================================
void ArtNetRecorderMainWindow::setupContent() {
    resize(1500, 900);   // 仪表盘三列布局 (含时码配置/显示/播放器) 需要更大默认尺寸

    // 复用 TestWindowBase 已安装在 m_contentArea 上的 QVBoxLayout (0 边距)
    // 注意: 不能对同一 QWidget 重复 new QLayout / delete 已安装的 layout,
    //       否则 QWidget 内部指针悬空, 首次绘制即崩溃 (0xC0000005)
    auto *outer = qobject_cast<QVBoxLayout*>(m_contentArea->layout());
    if (!outer) {
        outer = new QVBoxLayout(m_contentArea);
    }
    outer->setContentsMargins(0, 0, 0, 0);
    outer->setSpacing(0);

    // === 顶部模式指示 (Live/Simulation) ===
    auto *modeRow = new QFrame(m_contentArea);
    modeRow->setProperty("role", "topbar");
    auto *modeLayout = new QHBoxLayout(modeRow);
    modeLayout->setContentsMargins(16, 0, 16, 0);

    auto *breadcrumb = new QLabel(tr("ArtNet Recorder  /  录制仪表盘"), modeRow);
    breadcrumb->setProperty("role", "breadcrumb");
    modeLayout->addWidget(breadcrumb);

    modeLayout->addStretch();

    auto *modeBadge = new QLabel(tr("● SIMULATION"), modeRow);
    modeBadge->setProperty("role", "mode-indicator");
    modeBadge->setProperty("mode", "sim");
    modeLayout->addWidget(modeBadge);

    m_lblTopClock = new QLabel(QDateTime::currentDateTime().toString("yyyy-MM-dd HH:mm:ss"), modeRow);
    m_lblTopClock->setProperty("role", "clock");
    modeLayout->addWidget(m_lblTopClock);

    outer->addWidget(modeRow);

    // === 左侧导航 + 右侧 Stacked ===
    auto *navStackRow = new QWidget(m_contentArea);
    auto *navStackLayout = new QHBoxLayout(navStackRow);
    navStackLayout->setContentsMargins(0, 0, 0, 0);
    navStackLayout->setSpacing(0);

    m_navList = new QListWidget(navStackRow);
    // 小屏幕 (如 RK3576 1280x800) 收窄侧栏, 给三列内容留出空间
    const int _availW = QGuiApplication::primaryScreen()
                            ? QGuiApplication::primaryScreen()->availableGeometry().width()
                            : 1920;
    const bool _compact = (_availW < 1400);
    m_navList->setFixedWidth(_compact ? 140 : 210);
    m_navList->setProperty("role", "sidebar");
    m_navList->setIconSize(QSize(18, 18));

    m_stack = new QStackedWidget(navStackRow);

    navStackLayout->addWidget(m_navList);
    navStackLayout->addWidget(m_stack, 1);
    outer->addWidget(navStackRow, 1);

    // === 构建 7 个页面 ===
    // 每个页面套一层 QScrollArea: 窗口变小时页面跟随缩放 (widgetResizable),
    // 内容缩到最小尺寸以下时出现滚动条, 避免卡片里的文字被裁掉.
    auto wrapScroll = [](QWidget *page) -> QWidget* {
        auto *sa = new QScrollArea();
        sa->setWidgetResizable(true);
        sa->setFrameShape(QFrame::NoFrame);
        sa->setHorizontalScrollBarPolicy(Qt::ScrollBarAsNeeded);
        sa->setVerticalScrollBarPolicy(Qt::ScrollBarAsNeeded);
        sa->setWidget(page);
        return sa;
    };
    m_stack->addWidget(wrapScroll(buildPageDashboard()));   // 仪表盘 (含时间码源全部卡片, 原独立页已合并)
    m_stack->addWidget(wrapScroll(buildPageInputData()));   // 协议输入 (ArtNet/DMX/NPU/ArtRecFile)
    m_stack->addWidget(wrapScroll(buildPageOutputData()));  // 协议输出 (ArtNet/DMX/NPU)
    m_stack->addWidget(buildPageLiveInput());               // 实时输入数据 (独立页)
    m_stack->addWidget(buildPageLiveOutput());              // 实时输出数据 (独立页)
    m_stack->addWidget(wrapScroll(buildPageNetTest(ProtocolType::ArtNet)));  // Art-Net 收发测试
    m_stack->addWidget(wrapScroll(buildPageNetTest(ProtocolType::Npu)));     // NPU 收发测试
    m_stack->addWidget(wrapScroll(buildPageNetTest(ProtocolType::Sacn)));    // sACN 收发测试
    m_stack->addWidget(wrapScroll(buildPageRdmTest()));                      // RDM 请求/应答测试
    m_stack->addWidget(wrapScroll(buildPageDmxTest()));     // DMX512 专项测试
    m_stack->addWidget(wrapScroll(buildPageArtToDmx()));    // Art-Net → DMX512 转换测试
    m_stack->addWidget(wrapScroll(buildPageArtToCdc()));    // Art-Net → COM(CDC) 原始包转发测试
    m_stack->addWidget(wrapScroll(buildPageDmxToArt()));    // DMX512 → Art-Net 转换测试
    m_stack->addWidget(wrapScroll(buildPageNpuToDmx()));    // NPU → DMX512 转换测试
    m_stack->addWidget(wrapScroll(buildPageSacnToDmx()));   // sACN (E1.31) → DMX512 转换测试
    m_stack->addWidget(wrapScroll(buildPageOutput()));      // 转发输出 (老页面, 保留)
    m_stack->addWidget(wrapScroll(buildPageFileMgr()));
    m_stack->addWidget(wrapScroll(buildPageSystem()));

    // === 导航项 === (第二值 = 页面栈索引; 原"时间码源"页已并入仪表盘, 其后各项前移 1)
    QList<QPair<QString, int>> navItems = {
        {tr("📊  录制仪表盘"),  0},
        {tr("📥  输入数据"),    1},
        {tr("📤  输出数据"),    2},
        {tr("📶  实时输入"),    3},
        {tr("📶  实时输出"),    4},
        {tr("🌐  Art-Net 测试"),5},
        {tr("🌐  NPU 测试"),    6},
        {tr("🌐  sACN 测试"),   7},
        {tr("🔵  RDM 测试"),    8},
        {tr("🔌  DMX512 测试"), 9},
        {tr("🔄  Art-Net 转 DMX"), 10},
        {tr("🔄  Art-Net 转 CDC"), 11},
        {tr("🔄  DMX 转 Art-Net"), 12},
        {tr("🔄  NPU 转 DMX"),  13},
        {tr("🔄  sACN 转 DMX"), 14},
        {tr("📡  转发输出"),    15},
        {tr("💾  文件管理"),    16},
        {tr("⚙   系统状态"),    17},
    };
    for (const auto &pair : navItems) {
        auto *item = new QListWidgetItem(pair.first);
        item->setData(Qt::UserRole, pair.second);
        m_navList->addItem(item);
        m_navBaseTexts.append(pair.first);
    }
    connect(m_navList, &QListWidget::currentRowChanged,
            this, &ArtNetRecorderMainWindow::onNavChanged);
    m_navList->setCurrentRow(qEnvironmentVariableIntValue("ARTNET_UI_START_ROW"));

    // 启动时检测第三方解码库
#if defined(ARTNET_WITH_FFMPEG)
    logInfo(tr("FFmpeg 解码库已检测到: %1 (avcodec %2 / avformat %3)")
                .arg(QString::fromLatin1(av_version_info()))
                .arg(LIBAVCODEC_VERSION_MAJOR).arg(LIBAVFORMAT_VERSION_MAJOR));
#else
    appendLog(tr("未检测到 FFmpeg 解码库, 音视频时间码/波形不可用 (NO_FFMPEG)"), "warn");
#endif

    // 配置持久化: 启动加载, 退出保存
    connect(qApp, &QCoreApplication::aboutToQuit, this, &ArtNetRecorderMainWindow::saveUiConfig);
    loadUiConfig();

    // 动作类开关 (启动桥接/开始发送) 一律不持久化、启动不自动执行:
    // 避免一个错误配置每次启动重演, 程序启动后始终停在空闲态由用户确认后再启动

    setStatusNeutral(tr("就绪 — ArtNet Recorder SCADA"));
}

// ============================================================
// 配置文件 (ui_config.json, 与 exe 同目录)
// ============================================================
QString ArtNetRecorderMainWindow::uiConfigPath() const {
    return QCoreApplication::applicationDirPath() + "/ui_config.json";
}

void ArtNetRecorderMainWindow::saveUiConfig() {
    QJsonObject o;
    o.insert("version", 1);

    QJsonObject win;
    win.insert("width", width());
    win.insert("height", height());
    o.insert("window", win);

    if (m_cmbClockType) {
        o.insert("clockTypeIndex", m_cmbClockType->currentIndex());
        o.insert("clockTypeData",  m_cmbClockType->currentData().toInt());  // 类型稳定键 (选项增删不影响)
    }
    if (m_spinFps)           o.insert("expectFps", m_spinFps->value());
    // 旧配置键 artnetPort / bindAddr 已废弃: 仪表盘"录制引擎"卡接收端口/绑定地址行已删除,
    // Art-Net 接收参数由"输入数据"页 Art-Net tab 承担 (UI 录制统一走外部输入路径)
    // MIDI 时间码源配置 (输入端口名 / 同步输出端口名 / 勾选)
    if (m_cmbMidiIn)         o.insert("midiIn", m_cmbMidiIn->currentText());
    if (m_cmbMidiOut)        o.insert("midiOut", m_cmbMidiOut->currentText());
    if (m_chkMidiThru)       o.insert("midiThru", m_chkMidiThru->isChecked());
    // 音视频时间码源: 媒体文件路径 (与播放器文件互不相干)
    if (m_editMediaFile)     o.insert("mediaFile", m_editMediaFile->text());
    if (m_editReplayFile)    o.insert("replayFile", m_editReplayFile->text());
    // 重演输出/域: 一并持久化 (启动恢复后直接可重演)
    if (m_cmbReplayOut)      o.insert("replayOut", m_cmbReplayOut->currentData().toInt());
    if (m_editReplayUniverse) o.insert("replayUniverse", m_editReplayUniverse->text());
    if (m_chkReplayLiveOut)  o.insert("replayLiveOut", m_chkReplayLiveOut->isChecked());
    if (m_chkReplayLiveIn)   o.insert("replayLiveIn", m_chkReplayLiveIn->isChecked());
    // 旧配置键 loopOnEnd / midiChannel / fwdEnable / fwdIp / fwdPort 已废弃:
    // 原"转发输出"卡改为仪表盘"输出源"单选卡, 转发目标配置由"输出数据"页各源自身承担
    if (m_grpInputSel)  o.insert("inputSourceSel",  m_grpInputSel->checkedId());
    if (m_grpOutputSel) o.insert("outputSourceSel", m_grpOutputSel->checkedId());
    // Art-Net 输出 tab: 多目标转发列表 (录制时映射引擎 cfg.outputTargets)
    {
        QJsonArray artTgts;
        if (auto *at = m_outputTabsData.value(ProtocolType::ArtNet, nullptr)) {
            for (const auto &tp : at->targets) {
                QJsonObject r;
                r.insert("ip", tp.first);
                r.insert("port", tp.second);
                artTgts.append(r);
            }
        }
        o.insert("artnetOutTargets", artTgts);
    }

    // ---- DMX512 输出 tab: 多串口行 (域段分割, 每口 1 Universe) ----
    {
        QJsonArray dmxRows;
        int dmxCount = 1;
        if (auto *dt = m_outputTabsData.value(ProtocolType::Dmx512, nullptr)) {
            if (dt->spinDmxCount) dmxCount = dt->spinDmxCount->value();
            for (int i = 0; i < dt->dmxPortCombos.size(); ++i) {
                QJsonObject r;
                r.insert("enabled",  dt->dmxEnables.value(i) ? dt->dmxEnables.value(i)->isChecked() : false);
                r.insert("port",     dt->dmxPortCombos.at(i) ? dt->dmxPortCombos.at(i)->currentText().trimmed() : QString());
                r.insert("universe", dt->dmxUniverseSpins.value(i) ? dt->dmxUniverseSpins.value(i)->value() : i);
                dmxRows.append(r);
            }
        }
        o.insert("dmxOutputCount", dmxCount);
        o.insert("dmxOutputRows", dmxRows);
    }

    // ---- Art-Net → DMX 桥接页 ----
    {
        QJsonObject b;
        b.insert("listenIp",   m_brListenIp   ? m_brListenIp->text().trimmed() : QString("0.0.0.0"));
        b.insert("listenPort", m_brListenPort ? m_brListenPort->value()        : 6454);
        b.insert("feedOut",    m_brFeedOut    ? m_brFeedOut->isChecked()       : true);
        b.insert("feedIn",     m_brFeedIn     ? m_brFeedIn->isChecked()        : true);
        b.insert("logAllRx",   m_brLogAllRx   ? m_brLogAllRx->isChecked()      : false);
        // autoStart (启动桥接勾选) 是动作开关, 不记入配置
        QJsonArray rows;
        for (const auto &row : m_brOuts) {
            QJsonObject r;
            r.insert("enabled", row.chkEnabled ? row.chkEnabled->isChecked() : false);
            r.insert("port",    row.cmbPort    ? row.cmbPort->currentText()  : QString());
            r.insert("start",   row.spinStart  ? row.spinStart->value()      : 0);
            r.insert("span",    row.spinSpan   ? row.spinSpan->value()       : 1);
            rows.append(r);
        }
        b.insert("rows", rows);
        o.insert("bridge", b);
    }

    // ---- NPU → DMX512 转换页 (MA-Net2 模拟参数 + 串口输出行, 重启免再输) ----
    {
        QJsonObject n;
        n.insert("proto",       m_cmbNp2dProto   ? m_cmbNp2dProto->currentIndex()    : 0);
        n.insert("listenIp",    m_np2dListenIp   ? m_np2dListenIp->text().trimmed()  : QStringLiteral("0.0.0.0"));
        n.insert("consoleIp",   m_np2dConsoleIp  ? m_np2dConsoleIp->text().trimmed() : QString());
        n.insert("devName",     m_np2dDevName    ? m_np2dDevName->text().trimmed()   : QStringLiteral("Virtual NPU"));
        n.insert("pairPw",      m_np2dPairPw     ? m_np2dPairPw->text()              : QString());
        n.insert("mac",         m_np2dMac        ? m_np2dMac->text().trimmed()       : QString());
        n.insert("listenPort",  m_np2dListenPort ? m_np2dListenPort->value()         : 9999);
        n.insert("breakMode",   m_np2dBreakMode  ? m_np2dBreakMode->currentIndex()   : 0);
        n.insert("feedOut",     m_np2dFeedOut    ? m_np2dFeedOut->isChecked()        : true);
        n.insert("feedIn",      m_np2dFeedIn     ? m_np2dFeedIn->isChecked()         : true);
        n.insert("logRx",       m_np2dLogRx      ? m_np2dLogRx->isChecked()          : false);
        QJsonArray rows;
        for (int i = 0; i < kNp2dOuts; ++i) {
            const Np2dOutput &row = m_np2dOuts[i];
            QJsonObject r;
            r.insert("enabled", row.chkEnabled ? row.chkEnabled->isChecked() : false);
            r.insert("port",    row.cmbPort    ? row.cmbPort->currentData().toString() : QString());
            r.insert("start",   row.spinStart  ? row.spinStart->value()      : 0);
            r.insert("span",    row.spinSpan   ? row.spinSpan->value()       : 1);
            rows.append(r);
        }
        n.insert("rows", rows);
        o.insert("np2d", n);
    }

    // ---- sACN → DMX512 转换页 ----
    {
        QJsonObject s;
        s.insert("listenIp",   m_sbrListenIp   ? m_sbrListenIp->text().trimmed() : QStringLiteral("0.0.0.0"));
        s.insert("listenPort", m_sbrListenPort ? m_sbrListenPort->value()        : 5568);
        s.insert("breakMode",  m_sbrBreakMode  ? m_sbrBreakMode->currentIndex()  : 0);
        s.insert("feedOut",    m_sbrFeedOut    ? m_sbrFeedOut->isChecked()       : true);
        s.insert("feedIn",     m_sbrFeedIn     ? m_sbrFeedIn->isChecked()        : true);
        s.insert("logAllRx",   m_sbrLogAllRx   ? m_sbrLogAllRx->isChecked()      : false);
        // 开始转换/发送测试包是动作开关, 不记入配置
        QJsonArray rows;
        for (const auto &row : m_sbrOuts) {
            QJsonObject r;
            r.insert("enabled", row.chkEnabled ? row.chkEnabled->isChecked() : false);
            r.insert("port",    row.cmbPort    ? row.cmbPort->currentText()  : QString());
            r.insert("start",   row.spinStart  ? row.spinStart->value()      : 0);
            r.insert("span",    row.spinSpan   ? row.spinSpan->value()       : 1);
            rows.append(r);
        }
        s.insert("rows", rows);
        o.insert("sacnToDmx", s);
    }

    // ---- 网络测试页 (目标 IP/端口等全部输入项, 重启免再输) ----
    auto saveNet = [](NetTestPage *p) {
        QJsonObject o2;
        if (!p) return o2;
        o2.insert("targetIp",      p->editTargetIp      ? p->editTargetIp->text().trimmed() : QString());
        o2.insert("targetPort",    p->spinTargetPort    ? p->spinTargetPort->value()        : 6454);
        o2.insert("listenPort",    p->spinListenPort    ? p->spinListenPort->value()        : 6454);
        o2.insert("universe",      p->spinUniverse      ? p->spinUniverse->value()          : 0);
        o2.insert("universeCount", p->spinUniverseCount ? p->spinUniverseCount->value()     : 1);
        o2.insert("priority",      p->spinPriority      ? p->spinPriority->value()          : 100);
        o2.insert("frameRate",     p->spinFrameRate     ? p->spinFrameRate->value()         : 44);
        o2.insert("mode",          p->cmbMode           ? p->cmbMode->currentIndex()        : 0);
        o2.insert("channel",       p->spinChannel       ? p->spinChannel->value()           : 1);
        o2.insert("level",         p->spinLevel         ? p->spinLevel->value()             : 255);
        o2.insert("stepMs",        p->spinStepMs        ? p->spinStepMs->value()            : 100);
        o2.insert("feedOut",       p->chkFeedOut        ? p->chkFeedOut->isChecked()        : false);
        o2.insert("feedIn",        p->chkFeedIn         ? p->chkFeedIn->isChecked()         : false);
        return o2;
    };
    o.insert("netArtNet", saveNet(m_artnetTest));
    o.insert("netSacn",   saveNet(m_sacnTest));
    o.insert("netNpu",    saveNet(m_npuTest));

    // ---- DMX512 测试页 ----
    {
        QJsonObject d;
        d.insert("txPort",      m_dmxTxPort      ? m_dmxTxPort->currentText()     : QString());
        d.insert("rxPort",      m_dmxRxPort      ? m_dmxRxPort->currentText()     : QString());
        d.insert("frameRate",   m_dmxFrameRate   ? m_dmxFrameRate->value()        : 44);
        d.insert("mode",        m_dmxMode        ? m_dmxMode->currentIndex()      : 0);
        d.insert("channel",     m_dmxChannel     ? m_dmxChannel->value()          : 1);
        d.insert("level",       m_dmxLevel       ? m_dmxLevel->value()            : 255);
        d.insert("stepMs",      m_dmxStepMs      ? m_dmxStepMs->value()           : 100);
        d.insert("breakMode",   m_dmxBreakMode   ? m_dmxBreakMode->currentIndex() : 0);
        d.insert("loopbackSim", m_dmxLoopbackSim ? m_dmxLoopbackSim->isChecked()  : false);
        d.insert("feedOut",     m_dmxFeedOut     ? m_dmxFeedOut->isChecked()      : false);
        d.insert("feedIn",      m_dmxFeedIn      ? m_dmxFeedIn->isChecked()       : false);
        o.insert("dmxTest", d);
    }

    QFile f(uiConfigPath());
    if (f.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        f.write(QJsonDocument(o).toJson(QJsonDocument::Indented));
        f.close();
        logInfo(tr("配置已保存: %1").arg(uiConfigPath()));
    }
}

void ArtNetRecorderMainWindow::loadUiConfig() {
    QFile f(uiConfigPath());
    if (!f.exists() || !f.open(QIODevice::ReadOnly)) return;

    const QJsonObject o = QJsonDocument::fromJson(f.readAll()).object();
    f.close();
    if (o.isEmpty()) return;

    const QJsonObject win = o.value("window").toObject();
    if (win.contains("width") && win.contains("height"))
        resize(qMax(1024, win.value("width").toInt()),
               qMax(680, win.value("height").toInt()));

    if (m_spinFps)           m_spinFps->setValue(o.value("expectFps").toInt(m_spinFps->value()));
    // 旧配置键 artnetPort / bindAddr 不再读取 (仪表盘接收配置行已删除)
    // 输入源单选恢复 (id = ProtocolType 整数值; -1/无选中 = 未选择) + 同步禁用其他 tab 控件
    if (m_grpInputSel && o.contains("inputSourceSel")) {
        if (auto *b = m_grpInputSel->button(o.value("inputSourceSel").toInt())) b->setChecked(true);
        applyInputSourceSelection();
        refreshInputSourceStatus();
    }
    // 输出源单选恢复 (id = ProtocolType 整数值; -1 = "无输出 (仅录制)"):
    // 手动互斥 — 仅恢复目标按钮选中, 其余 (含无输出) 取消
    if (m_grpOutputSel && o.contains("outputSourceSel")) {
        if (auto *b = m_grpOutputSel->button(o.value("outputSourceSel").toInt())) {
            const auto btns = m_grpOutputSel->buttons();
            for (auto *btn : btns) btn->setChecked(btn == b);
        }
        applyOutputSourceSelection();
        refreshOutputSourceStatus();
    }
    // Art-Net 输出 tab: 恢复多目标转发列表 (重建表格行)
    if (o.contains("artnetOutTargets")) {
        if (auto *at = m_outputTabsData.value(ProtocolType::ArtNet, nullptr)) {
            at->targets.clear();
            if (at->tblTargets) at->tblTargets->setRowCount(0);
            for (const QJsonValue &rv : o.value("artnetOutTargets").toArray()) {
                const QJsonObject r = rv.toObject();
                if (r.value("ip").toString().isEmpty()) continue;
                at->targets.append(qMakePair(r.value("ip").toString(), r.value("port").toInt()));
                appendArtNetTargetRow(at, at->targets.size() - 1);
            }
        }
    }
    // DMX512 输出 tab: 恢复多串口行 (数量 → 增删行 → 逐行 enabled/port/universe)
    if (o.contains("dmxOutputRows")) {
        if (auto *dt = m_outputTabsData.value(ProtocolType::Dmx512, nullptr)) {
            const QJsonArray dmxRows = o.value("dmxOutputRows").toArray();
            const int dmxCount = qBound(1, o.value("dmxOutputCount").toInt(dmxRows.size()), 8);
            if (dt->spinDmxCount) {
                const QSignalBlocker blk(dt->spinDmxCount);
                dt->spinDmxCount->setValue(dmxCount);
            }
            rebuildDmxPortRows(dt);
            for (int i = 0; i < dmxRows.size() && i < dt->dmxPortCombos.size(); ++i) {
                const QJsonObject r = dmxRows.at(i).toObject();
                if (QCheckBox *chk = dt->dmxEnables.value(i)) {
                    const QSignalBlocker blk(chk);
                    chk->setChecked(r.value("enabled").toBool(true));
                }
                const QString port = r.value("port").toString().trimmed();
                if (QComboBox *cmb = dt->dmxPortCombos.at(i)) {
                    const QSignalBlocker blk(cmb);
                    if (!port.isEmpty())
                        cmb->setCurrentText(port);   // 匹配列表项则同步 currentIndex, 否则保留手输文本
                }
                if (QSpinBox *uni = dt->dmxUniverseSpins.value(i)) {
                    const QSignalBlocker blk(uni);
                    uni->setValue(r.value("universe").toInt(i));
                }
            }
            refreshDmxPortDupes(dt);
        }
    }
    // 旧配置键 mediaFps / fileRateHeader 不再读取 (帧率自动探测, 时码文件源已移除)

    auto selectByText = [](QComboBox *combo, const QString &text) {
        if (!combo || text.isEmpty()) return;
        int idx = combo->findText(text);
        if (idx < 0) idx = combo->findData(text);  // 裸端口名 (如 "COM44") 直接匹配 userData
        if (idx < 0) {
            // 带描述后缀的文本 (如 "COM44  (WCH USB-SERIAL Ch C)"): 拔插/驱动变化会使
            // 显示文本与保存值不一致, 取首个空格/左括号前的端口名再按 userData 匹配,
            // 避免静默回落到 index 0 (开错串口)
            QString token = text;
            int cut = token.size();
            const int sp = token.indexOf(QLatin1Char(' '));
            const int par = token.indexOf(QLatin1Char('('));
            if (sp >= 0) cut = qMin(cut, sp);
            if (par >= 0) cut = qMin(cut, par);
            idx = combo->findData(token.left(cut));
        }
        if (idx >= 0) combo->setCurrentIndex(idx);
    };

    if (m_cmbClockType) {
        // 优先按类型数据恢复 (选项增删不影响), 回退旧索引键
        if (o.contains("clockTypeData")) {
            const int idx = m_cmbClockType->findData(o.value("clockTypeData").toInt());
            if (idx >= 0) m_cmbClockType->setCurrentIndex(idx);
        } else {
            const int idx = o.value("clockTypeIndex").toInt(0);
            if (idx >= 0 && idx < m_cmbClockType->count()) m_cmbClockType->setCurrentIndex(idx);
        }
    }
    // MIDI 时间码源: 恢复输入/输出端口选择与"同步输出"勾选
    selectByText(m_cmbMidiIn,  o.value("midiIn").toString());
    selectByText(m_cmbMidiOut, o.value("midiOut").toString());
    if (m_chkMidiThru && o.contains("midiThru"))
        m_chkMidiThru->setChecked(o.value("midiThru").toBool());
    // 音视频时间码源: 恢复媒体文件路径
    if (m_editMediaFile) m_editMediaFile->setText(o.value("mediaFile").toString());
    // 文件重演: 恢复重演文件路径
    if (m_editReplayFile) m_editReplayFile->setText(o.value("replayFile").toString());
    // 重演输出/域恢复 (仅还原选择, 不自动开始重演)
    if (m_cmbReplayOut && o.contains("replayOut")) {
        const int idx = m_cmbReplayOut->findData(o.value("replayOut").toInt(-1));
        if (idx >= 0) m_cmbReplayOut->setCurrentIndex(idx);
    }
    if (m_editReplayUniverse) m_editReplayUniverse->setText(o.value("replayUniverse").toString());
    if (m_chkReplayLiveOut && o.contains("replayLiveOut"))
        m_chkReplayLiveOut->setChecked(o.value("replayLiveOut").toBool(true));
    if (m_chkReplayLiveIn)
        m_chkReplayLiveIn->setChecked(o.value("replayLiveIn").toBool(false));
    updateClockConfigRows();
    // 启动恢复配置: 源为音视频且媒体文件有效 → 播放器一同加载 (setText 不触发
    // editingFinished, 需显式同步; 源为其他类型时 syncMediaFileToPlayer 自动跳过)
    syncMediaFileToPlayer();

    // ---- Art-Net → DMX 桥接页 ----
    const QJsonObject b = o.value("bridge").toObject();
    if (!b.isEmpty()) {
        if (m_brListenIp && b.contains("listenIp"))
            m_brListenIp->setText(b.value("listenIp").toString());
        if (m_brListenPort && b.contains("listenPort"))
            m_brListenPort->setValue(b.value("listenPort").toInt());
        if (m_brFeedOut && b.contains("feedOut"))
            m_brFeedOut->setChecked(b.value("feedOut").toBool());
        if (m_brFeedIn && b.contains("feedIn"))
            m_brFeedIn->setChecked(b.value("feedIn").toBool());
        if (m_brLogAllRx && b.contains("logAllRx"))
            m_brLogAllRx->setChecked(b.value("logAllRx").toBool());
        const QJsonArray rows = b.value("rows").toArray();
        for (int i = 0; i < rows.size() && i < kArtToDmxOuts; ++i) {
            const QJsonObject r = rows.at(i).toObject();
            auto &row = m_brOuts[i];
            if (row.cmbPort)   selectByText(row.cmbPort, r.value("port").toString());
            if (row.spinStart && r.contains("start"))   row.spinStart->setValue(r.value("start").toInt());
            if (row.spinSpan  && r.contains("span"))    row.spinSpan->setValue(r.value("span").toInt());
            if (row.chkEnabled && r.contains("enabled")) row.chkEnabled->setChecked(r.value("enabled").toBool());
        }
    }

    // ---- NPU → DMX512 转换页 ----
    const QJsonObject n = o.value("np2d").toObject();
    if (!n.isEmpty()) {
        if (m_cmbNp2dProto && n.contains("proto"))
            m_cmbNp2dProto->setCurrentIndex(n.value("proto").toInt());   // 联动默认端口, 随后被 listenPort 覆盖
        if (m_np2dListenIp && n.contains("listenIp"))
            m_np2dListenIp->setText(n.value("listenIp").toString());
        if (m_np2dConsoleIp && n.contains("consoleIp"))
            m_np2dConsoleIp->setText(n.value("consoleIp").toString());
        if (m_np2dDevName && n.contains("devName"))
            m_np2dDevName->setText(n.value("devName").toString());
        if (m_np2dPairPw && n.contains("pairPw"))
            m_np2dPairPw->setText(n.value("pairPw").toString());
        if (m_np2dMac && n.contains("mac"))
            m_np2dMac->setText(n.value("mac").toString());
        if (m_np2dListenPort && n.contains("listenPort"))
            m_np2dListenPort->setValue(n.value("listenPort").toInt());
        if (m_np2dBreakMode && n.contains("breakMode"))
            m_np2dBreakMode->setCurrentIndex(n.value("breakMode").toInt());
        if (m_np2dFeedOut && n.contains("feedOut"))
            m_np2dFeedOut->setChecked(n.value("feedOut").toBool());
        if (m_np2dFeedIn && n.contains("feedIn"))
            m_np2dFeedIn->setChecked(n.value("feedIn").toBool());
        if (m_np2dLogRx && n.contains("logRx"))
            m_np2dLogRx->setChecked(n.value("logRx").toBool());
        const QJsonArray rows = n.value("rows").toArray();
        for (int i = 0; i < rows.size() && i < kNp2dOuts; ++i) {
            const QJsonObject r = rows.at(i).toObject();
            Np2dOutput &row = m_np2dOuts[i];
            if (row.cmbPort) {
                const int idx = row.cmbPort->findData(r.value("port").toString());
                if (idx >= 0) row.cmbPort->setCurrentIndex(idx);
            }
            if (row.spinStart && r.contains("start"))    row.spinStart->setValue(r.value("start").toInt());
            if (row.spinSpan && r.contains("span"))      row.spinSpan->setValue(r.value("span").toInt());
            if (row.chkEnabled && r.contains("enabled")) row.chkEnabled->setChecked(r.value("enabled").toBool());
        }
    }

    // ---- sACN → DMX512 转换页 ----
    const QJsonObject sbr = o.value("sacnToDmx").toObject();
    if (!sbr.isEmpty()) {
        if (m_sbrListenIp && sbr.contains("listenIp"))
            m_sbrListenIp->setText(sbr.value("listenIp").toString());
        if (m_sbrListenPort && sbr.contains("listenPort"))
            m_sbrListenPort->setValue(sbr.value("listenPort").toInt());
        if (m_sbrBreakMode && sbr.contains("breakMode"))
            m_sbrBreakMode->setCurrentIndex(sbr.value("breakMode").toInt());
        if (m_sbrFeedOut && sbr.contains("feedOut"))
            m_sbrFeedOut->setChecked(sbr.value("feedOut").toBool());
        if (m_sbrFeedIn && sbr.contains("feedIn"))
            m_sbrFeedIn->setChecked(sbr.value("feedIn").toBool());
        if (m_sbrLogAllRx && sbr.contains("logAllRx"))
            m_sbrLogAllRx->setChecked(sbr.value("logAllRx").toBool());
        const QJsonArray rows = sbr.value("rows").toArray();
        for (int i = 0; i < rows.size() && i < kSacnToDmxOuts; ++i) {
            const QJsonObject r = rows.at(i).toObject();
            auto &row = m_sbrOuts[i];
            if (row.cmbPort)   selectByText(row.cmbPort, r.value("port").toString());
            if (row.spinStart && r.contains("start"))    row.spinStart->setValue(r.value("start").toInt());
            if (row.spinSpan  && r.contains("span"))     row.spinSpan->setValue(r.value("span").toInt());
            if (row.chkEnabled && r.contains("enabled")) row.chkEnabled->setChecked(r.value("enabled").toBool());
        }
    }

    // ---- 网络测试页: 目标 IP/端口/域/帧率等输入项 ----
    auto loadNet = [](NetTestPage *p, const QJsonObject &n) {
        if (!p || n.isEmpty()) return;
        if (p->editTargetIp && n.contains("targetIp"))
            p->editTargetIp->setText(n.value("targetIp").toString());
        if (p->spinTargetPort && n.contains("targetPort"))
            p->spinTargetPort->setValue(n.value("targetPort").toInt());
        if (p->spinListenPort && n.contains("listenPort"))
            p->spinListenPort->setValue(n.value("listenPort").toInt());
        if (p->spinUniverse && n.contains("universe"))
            p->spinUniverse->setValue(n.value("universe").toInt());
        if (p->spinUniverseCount && n.contains("universeCount"))
            p->spinUniverseCount->setValue(n.value("universeCount").toInt());
        if (p->spinPriority && n.contains("priority"))
            p->spinPriority->setValue(n.value("priority").toInt());
        if (p->spinFrameRate && n.contains("frameRate"))
            p->spinFrameRate->setValue(n.value("frameRate").toInt());
        if (p->cmbMode && n.contains("mode"))
            p->cmbMode->setCurrentIndex(n.value("mode").toInt());
        if (p->spinChannel && n.contains("channel"))
            p->spinChannel->setValue(n.value("channel").toInt());
        if (p->spinLevel && n.contains("level"))
            p->spinLevel->setValue(n.value("level").toInt());
        if (p->spinStepMs && n.contains("stepMs"))
            p->spinStepMs->setValue(n.value("stepMs").toInt());
        if (p->chkFeedOut && n.contains("feedOut"))
            p->chkFeedOut->setChecked(n.value("feedOut").toBool());
        if (p->chkFeedIn && n.contains("feedIn"))
            p->chkFeedIn->setChecked(n.value("feedIn").toBool());
    };
    loadNet(m_artnetTest, o.value("netArtNet").toObject());
    loadNet(m_sacnTest,   o.value("netSacn").toObject());
    loadNet(m_npuTest,    o.value("netNpu").toObject());

    // ---- DMX512 测试页 ----
    const QJsonObject d = o.value("dmxTest").toObject();
    if (!d.isEmpty()) {
        if (m_dmxTxPort) selectByText(m_dmxTxPort, d.value("txPort").toString());
        if (m_dmxRxPort) selectByText(m_dmxRxPort, d.value("rxPort").toString());
        if (m_dmxFrameRate && d.contains("frameRate"))
            m_dmxFrameRate->setValue(d.value("frameRate").toInt());
        if (m_dmxMode && d.contains("mode"))
            m_dmxMode->setCurrentIndex(d.value("mode").toInt());
        if (m_dmxChannel && d.contains("channel"))
            m_dmxChannel->setValue(d.value("channel").toInt());
        if (m_dmxLevel && d.contains("level"))
            m_dmxLevel->setValue(d.value("level").toInt());
        if (m_dmxStepMs && d.contains("stepMs"))
            m_dmxStepMs->setValue(d.value("stepMs").toInt());
        if (m_dmxBreakMode && d.contains("breakMode"))
            m_dmxBreakMode->setCurrentIndex(d.value("breakMode").toInt());
        if (m_dmxLoopbackSim && d.contains("loopbackSim"))
            m_dmxLoopbackSim->setChecked(d.value("loopbackSim").toBool());
        if (m_dmxFeedOut && d.contains("feedOut"))
            m_dmxFeedOut->setChecked(d.value("feedOut").toBool());
        if (m_dmxFeedIn && d.contains("feedIn"))
            m_dmxFeedIn->setChecked(d.value("feedIn").toBool());
    }

    logInfo(tr("已加载配置: %1").arg(uiConfigPath()));
}

void ArtNetRecorderMainWindow::closeEvent(QCloseEvent *ev) {
    saveUiConfig();   // 关窗自动持久化全部输入项 (IP/端口/串口/勾选)
    TestWindowBase::closeEvent(ev);
}

void ArtNetRecorderMainWindow::onNavChanged(int row) {
    if (row >= 0 && row < m_stack->count()) m_stack->setCurrentIndex(row);
}

// ============================================================
// 测试页周期任务 — 每任务独立 QTimer, 始终运行 (与当前页无关)
//   流任务: startStreamTask/stopStreamTask 控制专属定时器;
//           deadlineMs>0 时累计运行时长到达自动结束
//   统计任务: 注册即 300ms 周期启动, 持续刷新
// 历史: 曾改为"分组时间片调度器 + 仅当前可见页执行", 切页后周期发送/
//       统计全部停摆, 实时输入/输出/回环异常, 故整体回退
// ============================================================

int ArtNetRecorderMainWindow::addStreamTask(QWidget *page, std::function<void()> onTick,
                                            qint64 deadlineMs, std::function<void()> onFinished) {
    Q_UNUSED(page);
    StreamTask t;
    t.deadlineMs = deadlineMs;
    t.onTick     = std::move(onTick);
    t.onFinished = std::move(onFinished);
    t.timer      = new QTimer(this);
    m_streamTasks.append(t);
    const int id = m_streamTasks.size() - 1;
    connect(m_streamTasks[id].timer, &QTimer::timeout, this, [this, id]{
        StreamTask &tk = m_streamTasks[id];
        tk.runMs += tk.periodMs;
        if (tk.onTick) tk.onTick();
        // 结束判定: tick 执行完在同一处判断累计时长
        if (tk.deadlineMs > 0 && tk.runMs >= tk.deadlineMs) {
            tk.timer->stop();
            if (tk.onFinished) tk.onFinished();
        }
    });
    return id;
}

int ArtNetRecorderMainWindow::addStatTask(QWidget *page, std::function<void()> onTick) {
    Q_UNUSED(page);
    StatTask t;
    t.onTick = std::move(onTick);
    t.timer  = new QTimer(this);
    m_statTasks.append(t);
    const int id = m_statTasks.size() - 1;
    connect(m_statTasks[id].timer, &QTimer::timeout, this, [this, id]{
        if (m_statTasks[id].onTick) m_statTasks[id].onTick();
    });
    m_statTasks[id].timer->start(300);
    return id;
}

void ArtNetRecorderMainWindow::startStreamTask(int id, int periodMs) {
    if (id < 0 || id >= m_streamTasks.size()) return;
    StreamTask &t = m_streamTasks[id];
    t.periodMs = qMax(1, periodMs);
    t.runMs    = 0;
    t.timer->start(t.periodMs);
}

void ArtNetRecorderMainWindow::stopStreamTask(int id) {
    if (id < 0 || id >= m_streamTasks.size()) return;
    m_streamTasks[id].timer->stop();
}

// ============================================================
// 页面 1: 录制仪表盘 — 三行三列布局 (原"时间码源"独立页并入)
// 第1行: 录制引擎(列1) | 实时时间码显示(列2) | 时间码源配置(列3)
// 第2行: 输入源(列1)   | 输出源(列2)         | 媒体播放器(列3)
// 第3行: 文件管理(列1) | 运行统计(列2)       | 音频波形(列3)
// ============================================================
QWidget *ArtNetRecorderMainWindow::buildPageDashboard() {
    auto *page = new QWidget();
    auto *root = new QGridLayout(page);
    // 小屏幕 (RK3576 1280x800): 收紧边距/间距, 让三列在屏幕内排下
    const bool _compactPage = QGuiApplication::primaryScreen()
            && QGuiApplication::primaryScreen()->availableGeometry().width() < 1400;
    const int _gap = _compactPage ? 6 : 16;
    const int _sp  = _compactPage ? 8 : 14;
    root->setContentsMargins(_gap, _gap, _gap, _gap);
    root->setHorizontalSpacing(_sp);
    root->setVerticalSpacing(_sp);

    // === 卡片 A: 录制引擎状态 ===
    {
        auto *body = new QWidget();
        auto *form = new QFormLayout(body);
        form->setContentsMargins(0, 0, 0, 0);
        form->setSpacing(6);
        form->setLabelAlignment(Qt::AlignRight);

        m_lblEngineState = new QLabel(tr("IDLE"));
        m_lblEngineState->setProperty("role", "badge");
        m_lblEngineState->setProperty("badge", "idle");
        form->addRow(createValLabel(tr("引擎状态:")), m_lblEngineState);

        auto *frameRow = new QHBoxLayout();
        m_lblRecordFrames = createValNumber(tr("0"));
        frameRow->addWidget(m_lblRecordFrames);
        frameRow->addWidget(createValLabel(tr("帧")), 0, Qt::AlignBottom);
        frameRow->addStretch();
        form->addRow(createValLabel(tr("已录制帧:")), [&]{ auto *w=new QWidget(); w->setLayout(frameRow); return w; }());

        auto *secRow = new QHBoxLayout();
        m_lblRecordSecs = createValNumber(tr("0.00"), 16);
        secRow->addWidget(m_lblRecordSecs);
        secRow->addWidget(createValLabel(tr("秒")), 0, Qt::AlignBottom);
        secRow->addStretch();
        form->addRow(createValLabel(tr("录制时长:")), [&]{ auto *w=new QWidget(); w->setLayout(secRow); return w; }());

        // 录制配置: 输出文件 (.artrec) + Universe 列表 (与 CLI parseUniverseList 同规则)
        m_editRecFile = new QLineEdit(QDir(QCoreApplication::applicationDirPath())
                                          .filePath(QStringLiteral("rec_%1.artrec")
                                                        .arg(QDateTime::currentDateTime().toString("yyyyMMdd_HHmmss"))));
        m_editRecFile->setPlaceholderText(tr("输出 .artrec 文件路径"));
        auto *btnBrowse = new QPushButton(tr("浏览…"));
        btnBrowse->setCursor(Qt::PointingHandCursor);
        connect(btnBrowse, &QPushButton::clicked, this, [this]{
            const QString f = QFileDialog::getSaveFileName(this, tr("选择录制输出文件"),
                                                           m_editRecFile->text(),
                                                           tr("ArtRec 文件 (*.artrec);;所有文件 (*)"));
            if (!f.isEmpty()) m_editRecFile->setText(f);
        });
        form->addRow(tr("输出文件"), [&]{ auto *w=new QWidget(); auto *h=new QHBoxLayout(w);
            h->setContentsMargins(0,0,0,0); h->addWidget(m_editRecFile,1); h->addWidget(btnBrowse); return w; }());

        m_editRecUniverse = new QLineEdit(QStringLiteral("0,1,2,3"));
        m_editRecUniverse->setPlaceholderText(tr("逗号分隔, 如 0,1,2,3"));
        form->addRow(tr("Universe"), m_editRecUniverse);

        // Art-Net 接收配置 (绑定地址/端口) 行已删除: UI 录制输入统一走"输入数据"页
        // 已启动的源 (含 Art-Net), 接收参数由该页 Art-Net tab 承担

        // 操作按钮 (复用基类, 改接 RecorderEngine 录制管线)。
        // 基类把 m_btnStart/m_btnStop 接到了时钟启停槽; 仪表盘上它们承担录制,
        // 时钟由"时间码源配置"卡自己的启动/停止按钮控制
        auto *btnRow = new QHBoxLayout();
        m_btnStart->setText(tr("▶ 开始录制"));
        m_btnStop->setText(tr("■ 停止录制"));
        disconnect(m_btnStart, nullptr, this, nullptr);
        disconnect(m_btnStop, nullptr, this, nullptr);
        connect(m_btnStart, &QPushButton::clicked, this, &ArtNetRecorderMainWindow::onRecordStartClicked);
        connect(m_btnStop, &QPushButton::clicked, this, &ArtNetRecorderMainWindow::onRecordStopClicked);
        btnRow->addWidget(m_btnStart);
        btnRow->addWidget(m_btnStop);
        btnRow->addWidget(m_btnReset);
        form->addRow(tr("操作:"), [&]{ auto *w=new QWidget(); w->setLayout(btnRow); return w; }());

        root->addWidget(createCard(tr("录制引擎"), body), 0, 0);
    }

    // === 卡片 C: 输入源 (下拉选择 + 接收控制 + 该源真实数据信息) ===
    // 选择入口双通道 (同一状态双向同步): "输入数据"页各 tab 顶部"录制输入源"单选钮 +
    // 本卡"当前输入源"下拉 (Art-Net/NPU/DMX512/sACN); 本卡"接收控制"按钮直接映射
    // 选定 tab 的 启动/停止 (startInputTab/stopInputTab)。
    // 统一路径: 所有源 (含 Art-Net) 均为"输入数据"页已启动的 IProtocolSource,
    // 由 UI 桥接喂给引擎 (injectExternalInputFrame), 引擎不再创建内置接收器。
    {
        auto *body = new QWidget();
        auto *form = new QFormLayout(body);
        form->setContentsMargins(0, 0, 0, 0);
        form->setSpacing(6);
        form->setLabelAlignment(Qt::AlignRight);

        // 当前输入源: 下拉单选 (Art-Net/NPU/DMX512/sACN), 与"输入数据"页各 tab 顶部
        // "录制输入源"单选钮双向同步 (同一 selectedInputSource 状态, 互斥规则共用)
        m_cmbInputSrc = new QComboBox();
        m_cmbInputSrc->addItem(tr("未选择"), int(ProtocolType::Unknown));
        m_cmbInputSrc->addItem(tr("Art-Net"), int(ProtocolType::ArtNet));
        m_cmbInputSrc->addItem(tr("NPU"), int(ProtocolType::Npu));
        m_cmbInputSrc->addItem(tr("DMX512"), int(ProtocolType::Dmx512));
        m_cmbInputSrc->addItem(tr("sACN"), int(ProtocolType::Sacn));
        m_cmbInputSrc->setToolTip(tr("选择录制输入源 (与\"输入数据\"页\"录制输入源\"单选钮同步);\n"
                                     "录制进行中不可换源"));
        connect(m_cmbInputSrc, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this](int){
            const ProtocolType type = ProtocolType(m_cmbInputSrc->currentData().toInt());
            if (m_engine) { applyInputSourceSelection(); return; }   // 录制中: 回弹当前源
            for (auto *t : m_inputTabsData)
                if (t->radioRecSource) t->radioRecSource->setChecked(t->type == type);
            applyInputSourceSelection();
            refreshInputSourceStatus();
        });
        form->addRow(createValLabel(tr("当前输入源:")), m_cmbInputSrc);

        // 接收控制: 直接映射"输入数据"页选定 tab 的 启动/停止 按钮 (同一 startInputTab/stopInputTab)
        auto *ioRow = new QHBoxLayout();
        m_btnInputStart = new QPushButton(tr("▶ 开始接收"));
        m_btnInputStart->setProperty("action", "start");
        m_btnInputStop  = new QPushButton(tr("■ 停止"));
        m_btnInputStop->setProperty("action", "stop");
        m_btnInputStart->setEnabled(false);   // 初始未选择 → 禁用, 由 refreshInputSourceStatus 接管
        m_btnInputStop->setEnabled(false);
        connect(m_btnInputStart, &QPushButton::clicked, this, [this]{
            if (auto *tab = m_inputTabsData.value(selectedInputSource(), nullptr)) startInputTab(tab);
        });
        connect(m_btnInputStop, &QPushButton::clicked, this, [this]{
            if (auto *tab = m_inputTabsData.value(selectedInputSource(), nullptr)) stopInputTab(tab);
        });
        ioRow->addWidget(m_btnInputStart);
        ioRow->addWidget(m_btnInputStop);
        ioRow->addStretch();
        form->addRow(createValLabel(tr("接收控制:")), [&]{ auto *w=new QWidget(); w->setLayout(ioRow); return w; }());

        m_lblArtNetStatus = new QLabel(tr("未启动"));
        m_lblArtNetStatus->setProperty("role", "badge");
        m_lblArtNetStatus->setProperty("badge", "warn");
        form->addRow(createValLabel(tr("接收器:")), m_lblArtNetStatus);

        m_lblArtNetPort = new QLabel(tr("6454"));
        m_lblArtNetPort->setProperty("role", "val-number-sm");
        form->addRow(createValLabel(tr("端口/通道:")), m_lblArtNetPort);

        auto *pktRow = new QHBoxLayout();
        m_lblArtNetPkts = createValNumber(tr("0"), 16);
        pktRow->addWidget(m_lblArtNetPkts);
        pktRow->addStretch();
        form->addRow(createValLabel(tr("包计数:")), [&]{ auto *w=new QWidget(); w->setLayout(pktRow); return w; }());

        m_lblLastUniverse = new QLabel(tr("--"));
        m_lblLastUniverse->setProperty("role", "val-number-sm");
        form->addRow(createValLabel(tr("最近 Universe:")), m_lblLastUniverse);

        m_lblLastUniverseData = new QLabel(tr("--"));
        m_lblLastUniverseData->setStyleSheet("font-family: Consolas, monospace; color: #00d4ff;");
        m_lblLastUniverseData->setWordWrap(true);
        m_lblLastUniverseData->setToolTip(tr("最近收到的 DMX 前 16 字节 (HEX)"));
        form->addRow(createValLabel(tr("数据预览:")), m_lblLastUniverseData);

        root->addWidget(createCard(tr("输入源"), body), 1, 0);
    }

    // === 卡片 D: 输出源 (下拉选择 + 转发控制 + 转发状态/计数) ===
    // 选择入口双通道 (同一状态双向同步): "输出数据"页"转发输出源"单选钮 + tab 上方
    // "无输出 (仅录制)"条 + 本卡"当前输出源"下拉 (共 5 项); 本卡"转发控制"按钮
    // 直接映射选定 tab 的 启动/停止 (startOutputTab/stopOutputTab)。
    // 录制启动时若选定 Sink 未运行则用页面现有配置自动启动, 停录同时停掉 (手动启动的不动);
    // 录制帧由 UI 层在每帧回调时喂给选定 Sink (forwardRecordedFrame)
    {
        auto *body = new QWidget();
        auto *form = new QFormLayout(body);
        form->setContentsMargins(0, 0, 0, 0);
        form->setSpacing(6);
        form->setLabelAlignment(Qt::AlignRight);

        // 当前输出源: 下拉单选 (无输出/Art-Net/NPU/DMX512/sACN 共 5 项), 与"输出数据"页
        // "无输出 (仅录制)"条 + 各 tab 顶部"转发输出源"单选钮双向同步 (同一 selectedOutputSource 状态)
        m_cmbOutputSrc = new QComboBox();
        m_cmbOutputSrc->addItem(tr("无输出 (仅录制)"), int(ProtocolType::Unknown));
        m_cmbOutputSrc->addItem(tr("Art-Net"), int(ProtocolType::ArtNet));
        m_cmbOutputSrc->addItem(tr("NPU"), int(ProtocolType::Npu));
        m_cmbOutputSrc->addItem(tr("DMX512"), int(ProtocolType::Dmx512));
        m_cmbOutputSrc->addItem(tr("sACN"), int(ProtocolType::Sacn));
        m_cmbOutputSrc->setToolTip(tr("选择录制转发目标 (与\"输出数据\"页\"转发输出源\"单选钮及\n"
                                      "\"无输出 (仅录制)\"同步); 录制进行中不可换目标"));
        connect(m_cmbOutputSrc, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this](int){
            const ProtocolType type = ProtocolType(m_cmbOutputSrc->currentData().toInt());
            if (m_engine) { applyOutputSourceSelection(); return; }   // 录制中: 回弹当前目标
            for (auto *t : m_outputTabsData)
                if (t->radioFwdSource) t->radioFwdSource->setChecked(t->type == type);
            if (m_rbNoOutput) m_rbNoOutput->setChecked(type == ProtocolType::Unknown);
            applyOutputSourceSelection();
            refreshOutputSourceStatus();
        });
        form->addRow(createValLabel(tr("当前输出源:")), m_cmbOutputSrc);

        // 转发控制: 直接映射"输出数据"页选定 tab 的 启动/停止 按钮 (同一 startOutputTab/stopOutputTab;
        // "无输出"无对应 tab, 两键均禁用)
        auto *fwdRow = new QHBoxLayout();
        m_btnOutputStart = new QPushButton(tr("▶ 启动输出"));
        m_btnOutputStart->setProperty("action", "start");
        m_btnOutputStop  = new QPushButton(tr("■ 停止"));
        m_btnOutputStop->setProperty("action", "stop");
        m_btnOutputStart->setEnabled(false);   // 初始"无输出" → 禁用, 由 refreshOutputSourceStatus 接管
        m_btnOutputStop->setEnabled(false);
        connect(m_btnOutputStart, &QPushButton::clicked, this, [this]{
            if (auto *tab = m_outputTabsData.value(selectedOutputSource(), nullptr)) startOutputTab(tab);
        });
        connect(m_btnOutputStop, &QPushButton::clicked, this, [this]{
            if (auto *tab = m_outputTabsData.value(selectedOutputSource(), nullptr)) stopOutputTab(tab);
        });
        fwdRow->addWidget(m_btnOutputStart);
        fwdRow->addWidget(m_btnOutputStop);
        fwdRow->addStretch();
        form->addRow(createValLabel(tr("转发控制:")), [&]{ auto *w=new QWidget(); w->setLayout(fwdRow); return w; }());

        m_lblOutputStatus = new QLabel(tr("不转发"));
        m_lblOutputStatus->setProperty("role", "badge");
        m_lblOutputStatus->setProperty("badge", "idle");
        form->addRow(createValLabel(tr("状态:")), m_lblOutputStatus);

        m_lblOutPort = new QLabel(tr("--"));
        m_lblOutPort->setProperty("role", "val-number-sm");
        form->addRow(createValLabel(tr("端口/通道:")), m_lblOutPort);

        m_lblFwdSent = new QLabel(tr("已转发 0 包"));
        form->addRow(createValLabel(tr("转发计数:")), m_lblFwdSent);

        m_lblOutLastUniverse = new QLabel(tr("--"));
        m_lblOutLastUniverse->setProperty("role", "val-number-sm");
        form->addRow(createValLabel(tr("最近 Universe:")), m_lblOutLastUniverse);

        m_lblOutDataHex = new QLabel(tr("--"));
        m_lblOutDataHex->setStyleSheet("font-family: Consolas, monospace; color: #00d4ff;");
        m_lblOutDataHex->setWordWrap(true);
        m_lblOutDataHex->setToolTip(tr("最近发送帧的 DMX 前 16 字节 (HEX)"));
        form->addRow(createValLabel(tr("数据预览:")), m_lblOutDataHex);

        root->addWidget(createCard(tr("输出源"), body), 1, 1);
    }

    // === 卡片 E: 文件重演 — .artrec 重演 (内建时钟 / 当前时间源 双模式) ===
    {
        auto *body = new QWidget();
        auto *v = new QVBoxLayout(body);
        v->setContentsMargins(0, 0, 0, 0);
        v->setSpacing(8);

        auto *fileRow = new QHBoxLayout();
        m_editReplayFile = new QLineEdit(body);
        m_editReplayFile->setPlaceholderText(tr("重演 .artrec 文件路径"));
        m_btnReplayBrowse = new QPushButton(tr("浏览…"), body);
        auto *btnBrowse = m_btnReplayBrowse;
        btnBrowse->setProperty("action", "icon");
        connect(btnBrowse, &QPushButton::clicked, this, [this]{
            const QString f = QFileDialog::getOpenFileName(this, tr("选择重演文件"),
                            m_editReplayFile->text(), tr("ArtRec Files (*.artrec);;All (*)"));
            if (!f.isEmpty()) m_editReplayFile->setText(f);
        });
        fileRow->addWidget(m_editReplayFile, 1);
        fileRow->addWidget(btnBrowse);
        v->addLayout(fileRow);

        // 文件信息回显: 选中/输入路径后读 .artrec 头 → 帧率/时长/总帧数
        m_lblReplayFileInfo = new QLabel(tr("文件信息: --"), body);
        m_lblReplayFileInfo->setStyleSheet("color: #7f96b0; font-size: 11px;");
        v->addWidget(m_lblReplayFileInfo);
        connect(m_editReplayFile, &QLineEdit::textChanged, this,
                [this]{ refreshReplayFileInfo(); });

        auto *outRow = new QHBoxLayout();
        outRow->addWidget(new QLabel(tr("重演输出:")));
        m_cmbReplayOut = new QComboBox(body);
        m_cmbReplayOut->addItem(tr("无 (仅显示)"), int(ProtocolType::Unknown));
        m_cmbReplayOut->addItem(tr("Art-Net"), int(ProtocolType::ArtNet));
        m_cmbReplayOut->addItem(tr("NPU"), int(ProtocolType::Npu));
        m_cmbReplayOut->addItem(tr("DMX512"), int(ProtocolType::Dmx512));
        m_cmbReplayOut->addItem(tr("sACN"), int(ProtocolType::Sacn));
        m_cmbReplayOut->setToolTip(tr("重演帧发送到的输出协议 (自动拉起该输出); 无=仅输入页显示不发送"));
        outRow->addWidget(m_cmbReplayOut, 1);
        outRow->addWidget(new QLabel(tr("重演域:")));
        m_editReplayUniverse = new QLineEdit(body);
        m_editReplayUniverse->setPlaceholderText(tr("逗号分隔, 空=全部域"));
        m_editReplayUniverse->setMaximumWidth(140);
        m_editReplayUniverse->setToolTip(tr("只重演列表内 Universe (按文件编码域值匹配), 空 = 文件全部域"));
        outRow->addWidget(m_editReplayUniverse);
        v->addLayout(outRow);

        m_chkReplayExtClock = new QCheckBox(tr("采用当前时间源"), body);
        m_chkReplayExtClock->setToolTip(tr("勾选: 时间源在运行 → 重演按其逐帧推进 (时间码跟随驱动源);\n"
                                           "时间源未运行 → 重演专用时钟按文件帧率推进 (不触发录制);\n"
                                           "不勾选: 内建时钟源按文件原始帧率播放 (输入页 ArtRecFile 源)"));
        auto *chkRow = new QHBoxLayout();
        chkRow->addWidget(m_chkReplayExtClock);
        m_chkReplayLiveOut = new QCheckBox(tr("实时数据输出"), body);
        m_chkReplayLiveOut->setChecked(true);
        m_chkReplayLiveOut->setToolTip(tr("勾选: 重演播放帧按域写入\"实时输出\"页 (与重演输出是否发送无关,\n"
                                          "\"无(仅显示)\"也可查看通道数据); 不勾选: 不写入"));
        chkRow->addWidget(m_chkReplayLiveOut);
        m_chkReplayLiveIn = new QCheckBox(tr("实时输入数据"), body);
        m_chkReplayLiveIn->setChecked(false);
        m_chkReplayLiveIn->setToolTip(tr("勾选: 重演播放帧同时写入\"实时输入\"页, 把重演文件当作实时数据输入源\n"
                                         "(导航\"实时输入 ● 有数据\"随之点亮); 不勾选: 重演不计入实时输入"));
        chkRow->addWidget(m_chkReplayLiveIn);
        chkRow->addStretch();
        v->addLayout(chkRow);

        auto *btnRow = new QHBoxLayout();
        m_btnReplayStart = new QPushButton(tr("▶ 开始重演"), body);
        m_btnReplayStart->setProperty("action", "start");
        m_btnReplayStop = new QPushButton(tr("■ 停止"), body);
        m_btnReplayStop->setProperty("action", "stop");
        btnRow->addWidget(m_btnReplayStart);
        btnRow->addWidget(m_btnReplayStop);
        btnRow->addStretch();
        v->addLayout(btnRow);

        auto *stRow = new QHBoxLayout();
        m_lblReplayState = new QLabel(tr("空闲"), body);
        m_lblReplayState->setProperty("role", "badge");
        m_lblReplayState->setProperty("badge", "idle");
        m_lblReplayInfo = new QLabel(tr("--"), body);
        stRow->addWidget(m_lblReplayState);
        stRow->addSpacing(8);
        stRow->addWidget(m_lblReplayInfo, 1);
        v->addLayout(stRow);

        auto *tcRow = new QHBoxLayout();
        m_lblReplayTs = new QLabel(tr("SMPTE: --"), body);
        m_lblReplayTs->setProperty("role", "badge");
        m_lblReplayTs->setProperty("badge", "info");
        m_lblReplayFrame = new QLabel(tr("帧: --"), body);
        tcRow->addWidget(m_lblReplayTs);
        tcRow->addSpacing(8);
        tcRow->addWidget(m_lblReplayFrame);
        tcRow->addStretch();
        v->addLayout(tcRow);

        connect(m_btnReplayStart, &QPushButton::clicked, this, [this]{
            const QString path = m_editReplayFile->text().trimmed();
            if (path.isEmpty() || !QFileInfo::exists(path)) {
                logError(tr("请先选择有效的重演文件")); return;
            }
            // 重演输出 + 域: 重演帧按所选输出协议发送 (域列表空 = 文件全部域);
            // 输出未启动时自动拉起 (startOutputTab), "无 (仅显示)" 则只走输入页显示
            const ProtocolType outType = ProtocolType(m_cmbReplayOut->currentData().toInt());
            m_replayOutTab = m_outputTabsData.value(outType, nullptr);
            if (outType != ProtocolType::Unknown && !m_replayOutTab) {
                logError(tr("重演输出不可用")); return;
            }
            m_replayUniFilter.clear();
            const QStringList parts = m_editReplayUniverse->text().split(',', Qt::SkipEmptyParts);
            for (const QString &p : parts) m_replayUniFilter.append(quint16(p.trimmed().toUInt()));
            if (m_replayOutTab && !m_replayOutTab->sink) startOutputTab(m_replayOutTab);
            auto *tab = m_inputTabsData.value(ProtocolType::ArtRecFile, nullptr);
            if (m_chkReplayExtClock->isChecked()) {
                // 当前时间源模式: 时间源在运行 → 跟随它逐帧推进; 未运行 → 启动重演专用时钟
                // (帧率 = 当前时间源配置), 不代点时间码源配置卡按键 — 该按键 = 录制一体,
                // 代点会引入输出文件/输入源等无关校验错误
                if (m_replayExtActive) return;
                if (!m_replayReader.open(path)) {
                    logError(tr("重演文件打开失败: %1").arg(path)); return;
                }
                m_replayExtActive = true;
                m_replayExtFrame  = 0;
                if (m_clock && m_clock->isRunning()) {
                    logSuccess(tr("重演开始 (跟随当前时间源): %1").arg(path));
                } else {
                    logSuccess(tr("重演开始 (重演专用时钟, 帧率跟随文件): %1").arg(path));
                    startReplayOwnClock();
                }
                refreshReplayUi();
            } else {
                // 内建时钟模式: 不依赖时间源, 复用"输入数据"页 ArtRecFile 源按文件帧率播放;
                // 其他输入源运行不冲突 (重演帧只发往"重演输出", 与录制输入选择无关);
                // 再次点击开始重演 = 从头重播 (先停旧源再启)
                if (!tab) return;
                if (tab->source) stopInputTab(tab);
                tab->editFilePath->setText(path);
                startInputTab(tab);
                m_replayBuiltinActive = (tab->source != nullptr);
                refreshReplayUi();
            }
            // 输出源跟随重演输出: 仪表盘/输出页选择切到重演输出协议 (录制中锁定不换);
            // 记住重演前选择, 重演结束 (主动停止/播完/联动停止) 时统一恢复
            if (m_replayExtActive || m_replayBuiltinActive) {
                m_replayPrevOutSrc = selectedOutputSource();
                setSelectedOutputSource(outType);
                m_replayOutFollowed = true;
            }
            // 播放器联动: 已加载媒体时从头同步播放 (重演=录制文件回放, 音视频作画面参照)
            if (m_mediaPlayer && !m_mediaPlayer->filePath().isEmpty()) {
                m_mediaPlayer->seekTo(0);
                m_mediaPlayer->play();
            }
        });
        connect(m_btnReplayStop, &QPushButton::clicked, this, [this]{
            if (m_replayExtActive) {
                m_replayExtActive = false;
                stopReplayOwnClock();
                m_replayReader.close();
                logInfo(tr("重演停止 (当前时间源)"));
            }
            if (m_replayBuiltinActive) {
                if (auto *tab = m_inputTabsData.value(ProtocolType::ArtRecFile, nullptr))
                    if (tab->source) stopInputTab(tab);
                m_replayBuiltinActive = false;
            }
            m_replayOutTab = nullptr;
            m_replayUniFilter.clear();
            // 播放器联动: 重演停止 → 媒体播放一同停止
            if (m_mediaPlayer && !m_mediaPlayer->filePath().isEmpty()) m_mediaPlayer->stop();
            refreshReplayUi();
        });

        v->addStretch();
        root->addWidget(createCard(tr("文件重演"), body), 2, 0);
    }

    // === 卡片 F: 时钟 Tick 分布 ===
    {
        auto *body = new QWidget();
        auto *form = new QFormLayout(body);
        form->setContentsMargins(0, 0, 0, 0);
        form->setSpacing(8);
        form->setLabelAlignment(Qt::AlignRight);

        auto *fpsRow2 = new QHBoxLayout();
        auto *lblEffFps = createValNumber(tr("--"), 16);
        fpsRow2->addWidget(lblEffFps);
        fpsRow2->addWidget(createValLabel(tr("fps")), 0, Qt::AlignBottom);
        fpsRow2->addStretch();
        form->addRow(createValLabel(tr("有效频率:")), [&]{ auto *w=new QWidget(); w->setLayout(fpsRow2); return w; }());

        auto *statRow = new QHBoxLayout();
        auto *lblPktsSec = createValNumber(tr("0"), 16);
        statRow->addWidget(lblPktsSec);
        statRow->addWidget(createValLabel(tr("包/秒")), 0, Qt::AlignBottom);
        statRow->addStretch();
        form->addRow(createValLabel(tr("ArtNet 接收率:")), [&]{ auto *w=new QWidget(); w->setLayout(statRow); return w; }());

        // 保存引用给 tickUpdate — 简化: 不存成员, 用已有 m_lblArtNetPkts 近似
        // 实际有效 fps 计算太复杂, 先略过

        form->addRow(createValLabel(tr("提示:")), new QLabel(tr("左侧\"时间码源配置\"卡可切换更多时钟类型")));

        root->addWidget(createCard(tr("运行统计"), body), 2, 1);
    }

    // === 时间码源卡片 (原独立页并入): 实时显示卡(列2 第1行) / 配置卡(列3 第1行) / 播放器+波形(列3) ===
    // (计数卡已移除: 状态/帧数与录制引擎卡重复)
    integrateClockCards(root);

    // 三列栅格: 三行布局, 列宽均衡 (播放器列保证 16:9 可用宽度)
    root->setColumnStretch(0, 10);
    root->setColumnStretch(1, 10);
    root->setColumnStretch(2, 12);
    for (int r = 0; r <= 2; ++r) root->setRowStretch(r, 1);

    return page;
}

// ============================================================
// 时间码源卡片 (原独立页并入录制仪表盘): 配置卡 → 列3 第1行,
// 实时时间码显示卡 → 列2 第1行, 媒体播放器 → 列3 第2行, 音频波形 → 列3 第3行。
// (计数卡已移除; 大数字显示卡按需求恢复, 只做显示不参与逻辑)
// ============================================================
void ArtNetRecorderMainWindow::integrateClockCards(QGridLayout *root) {
    // === 配置卡片 (时间码源单选) ===
    {
        auto *body = new QWidget();
        auto *v = new QVBoxLayout(body);
        v->setContentsMargins(0, 0, 0, 0);
        v->setSpacing(12);

        auto *selForm = new QFormLayout();
        selForm->setContentsMargins(0, 0, 0, 0);
        selForm->setSpacing(12);
        selForm->setLabelAlignment(Qt::AlignRight);

        m_cmbClockType = new QComboBox(body);
        m_cmbClockType->addItem(tr("Internal Timer (内部定时器)"),
                                int(SyncClockType::InternalTimer));
        m_cmbClockType->addItem(tr("MIDI Time Code (MIDI时间码)"),
                                int(SyncClockType::MidiMTC));
        m_cmbClockType->addItem(tr("Audio File / LTC (音频时间码)"),
                                int(SyncClockType::AudioFile));
        m_cmbClockType->addItem(tr("Video File (视频时间码)"),
                                int(SyncClockType::VideoFile));
        // "ArtNet TimeCode / Timecode File" 选项已从 UI 移除
        // (引擎/工厂侧仍支持这些类型)
        selForm->addRow(tr("时间码源 (单选):"), m_cmbClockType);

        // 小屏幕 (如 RK3576 1280x800): 下拉框按最小内容长度收窄, 完整文本仍可在弹出列表中看到,
        // 避免最长选项撑大整列最小宽度导致三列布局出现横向滚动
        if (QGuiApplication::primaryScreen()
                && QGuiApplication::primaryScreen()->availableGeometry().width() < 1400) {
            m_cmbClockType->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
            m_cmbClockType->setMinimumContentsLength(9);
        }

        auto *hint = new QLabel(tr("一次只能选择一个时间码源, 切换后仅显示该源需要的配置项"));
        hint->setStyleSheet("color: #4b6584; font-size: 11px;");
        hint->setWordWrap(true);
        selForm->addRow(QString(), hint);

        v->addLayout(selForm);

        // --- 配置组 1: Internal Timer ---
        m_grpClockTimer = new QWidget(body);
        {
            auto *f = new QFormLayout(m_grpClockTimer);
            f->setContentsMargins(0, 0, 0, 0);
            f->setSpacing(12);
            f->setLabelAlignment(Qt::AlignRight);

            m_spinFps = new QSpinBox(m_grpClockTimer);
            m_spinFps->setRange(1, 120);
            m_spinFps->setValue(30);
            f->addRow(tr("期望帧率 (fps):"), m_spinFps);
        }
        v->addWidget(m_grpClockTimer);

        // 原"配置组 2: ArtNet TimeCode"已删除 (该时间码源已从 UI 移除);
        // 绑定地址/ArtNet 端口控件迁移至仪表盘"录制引擎"卡

        // --- 配置组: MIDI Time Code (仅两项: 输入端口 + 同步输出端口) ---
        // 启停为信号驱动: 启动=等待 MTC, 首帧到达自动开录, 中断 >2s 自动停止
        m_grpClockMidi = new QWidget(body);
        {
            auto *f = new QFormLayout(m_grpClockMidi);
            f->setContentsMargins(0, 0, 0, 0);
            f->setSpacing(12);
            f->setLabelAlignment(Qt::AlignRight);

            m_cmbMidiIn = new QComboBox(m_grpClockMidi);
            fillMidiDeviceList(m_cmbMidiIn, true);
            f->addRow(tr("MIDI 输入端口:"), m_cmbMidiIn);

            auto *outRow = new QHBoxLayout();
            outRow->setContentsMargins(0, 0, 0, 0);
            m_chkMidiThru = new QCheckBox(tr("同步输出"), m_grpClockMidi);
            m_cmbMidiOut = new QComboBox(m_grpClockMidi);
            fillMidiDeviceList(m_cmbMidiOut, false);
            outRow->addWidget(m_chkMidiThru);
            outRow->addWidget(m_cmbMidiOut, 1);
            outRow->addStretch();
            f->addRow(tr("MIDI 输出端口:"), [&]{ auto *w=new QWidget(); w->setLayout(outRow); return w; }());

            auto *midiHint = new QLabel(tr("勾选\"同步输出\"后, 收到的 MTC 消息原样转发到输出端口 (供下游设备同步)"));
            midiHint->setStyleSheet("color: #4b6584; font-size: 11px;");
            midiHint->setWordWrap(true);
            f->addRow(QString(), midiHint);
        }
        v->addWidget(m_grpClockMidi);

        // --- 配置组: 文件类时间码 (音频/视频源专用, 仅媒体文件一行) ---
        // 该"媒体文件"= 联动录制的主时钟文件: 播放器 ▶ 时由播放器播放它,
        // PlayerSyncClock 以播放器位置驱动引擎录制; 启停只认播放器按键,
        // 不存在循环播放, 播完 (mediaEnded) 自动停录
        m_grpClockFile = new QWidget(body);
        {
            auto *f = new QFormLayout(m_grpClockFile);
            f->setContentsMargins(0, 0, 0, 0);
            f->setSpacing(12);
            f->setLabelAlignment(Qt::AlignRight);

            auto *fileRow = new QHBoxLayout();
            m_editMediaFile = new QLineEdit(m_grpClockFile);
            m_editMediaFile->setPlaceholderText(tr("视频/音频文件路径"));
            m_btnBrowseMedia = new QPushButton(tr("浏览..."), m_grpClockFile);
            m_btnBrowseMedia->setProperty("action", "icon");
            connect(m_btnBrowseMedia, &QPushButton::clicked, m_grpClockFile, [this]{
                const auto type = SyncClockType(m_cmbClockType->currentData().toInt());
                QString filter = tr("所有文件 (*.*)");
                if (type == SyncClockType::AudioFile)
                    filter = tr("音频文件 (*.wav *.mp3 *.flac *.aac *.m4a *.ogg);;所有文件 (*.*)");
                else if (type == SyncClockType::VideoFile)
                    filter = tr("视频文件 (*.mp4 *.mov *.mkv *.avi *.webm *.m4v);;所有文件 (*.*)");

                const QString p = QFileDialog::getOpenFileName(this, tr("选择媒体文件"), QString(), filter);
                if (p.isEmpty()) return;
                m_editMediaFile->setText(p);
                syncMediaFileToPlayer();   // 单向同步: 右侧播放器跟随加载 (不自动播放)
            });
            fileRow->addWidget(m_editMediaFile, 1);
            fileRow->addWidget(m_btnBrowseMedia);
            f->addRow(tr("媒体文件:"), [&]{ auto *w=new QWidget(m_grpClockFile); w->setLayout(fileRow); return w; }());
            // 手动编辑路径框: 回车/失焦同样触发跟随加载 (editingFinished)
            connect(m_editMediaFile, &QLineEdit::editingFinished,
                    this, &ArtNetRecorderMainWindow::syncMediaFileToPlayer);
        }
        v->addWidget(m_grpClockFile);

        // 按钮 (统一入口: 启动时间码 = 开始录制, 停止时间码 = 停止录制)
        auto *btnRow = new QHBoxLayout();
        m_btnClkStart = new QPushButton(tr("▶ 启动时间码/录制"));
        m_btnClkStart->setProperty("action", "start");
        m_btnClkStop  = new QPushButton(tr("■ 停止时间码/录制"));
        m_btnClkStop->setProperty("action", "stop");
        btnRow->addWidget(m_btnClkStart);
        btnRow->addWidget(m_btnClkStop);
        btnRow->addStretch();
        v->addLayout(btnRow);

        // 录制状态回显 (与仪表盘共用引擎状态)
        m_lblClockRecInfo = new QLabel(tr("⏹ 未录制"));
        m_lblClockRecInfo->setWordWrap(true);
        v->addWidget(m_lblClockRecInfo);
        v->addStretch();   // 多余空间留在底部, 配置项紧贴顶部

        // 按钮动作 — 直接驱动 RecorderEngine (与仪表盘"开始/停止录制"同一动作)
        connect(m_btnClkStart, &QPushButton::clicked, this, &ArtNetRecorderMainWindow::onStartClicked);
        connect(m_btnClkStop,  &QPushButton::clicked, this, &ArtNetRecorderMainWindow::onStopClicked);

        // 切换时间码源 → 只显示该源的配置; 切到音视频源且路径框已有文件 → 播放器一同加载
        connect(m_cmbClockType, QOverload<int>::of(&QComboBox::currentIndexChanged),
                this, [this](int){ updateClockConfigRows(); syncMediaFileToPlayer(); });
        updateClockConfigRows();

        // 列3 第1行: 时间码源配置卡 (实时时间码显示卡右侧)
        root->addWidget(createCard(tr("时间码源配置"), body), 0, 2);
    }

    // === 实时时间码显示 (大数字卡, 恢复): SMPTE/时间戳/帧序号/帧率 + 源类型/状态 badge ===
    // 数据源: 手动时钟 onClockTick / 引擎 clockTick 节拍; 只做显示不参与逻辑
    {
        auto *body = new QWidget();
        auto *v = new QVBoxLayout(body);
        v->setContentsMargins(0, 0, 0, 0);
        v->setSpacing(14);

        auto *form = new QFormLayout();
        form->setSpacing(12);
        form->setLabelAlignment(Qt::AlignRight);

        auto *tcRow = new QHBoxLayout();
        auto *tcBig = createValNumber(tr("--:--:--:--"), 18);
        m_lblClockBigTc = tcBig;
        tcRow->addWidget(tcBig);
        tcRow->addStretch();
        form->addRow(createValLabel(tr("SMPTE 时间码:")), [&]{ auto *w=new QWidget(); w->setLayout(tcRow); return w; }());

        auto *tsRow = new QHBoxLayout();
        auto *tsBig = createValNumber(tr("--"));
        m_lblClockBigTs = tsBig;
        tsRow->addWidget(tsBig);
        tsRow->addWidget(createValLabel(tr("us  (微秒)")), 0, Qt::AlignBottom);
        tsRow->addStretch();
        form->addRow(createValLabel(tr("当前时间戳:")), [&]{ auto *w=new QWidget(); w->setLayout(tsRow); return w; }());

        auto *frameRow = new QHBoxLayout();
        auto *frameBig = createValNumber(tr("--"));
        m_lblClockBigFrame = frameBig;
        frameRow->addWidget(frameBig);
        frameRow->addWidget(createValLabel(tr("帧序号")), 0, Qt::AlignBottom);
        frameRow->addStretch();
        form->addRow(createValLabel(tr("当前帧序号:")), [&]{ auto *w=new QWidget(); w->setLayout(frameRow); return w; }());

        auto *fpsRow = new QHBoxLayout();
        auto *fpsBig = createValNumber(tr("--"));
        m_lblClockBigFps = fpsBig;
        fpsRow->addWidget(fpsBig);
        fpsRow->addWidget(createValLabel(tr("fps  (帧率)")), 0, Qt::AlignBottom);
        fpsRow->addStretch();
        form->addRow(createValLabel(tr("帧率:")), [&]{ auto *w=new QWidget(); w->setLayout(fpsRow); return w; }());

        // 时间码源类型名 + 录制状态 badge
        auto *badgeRow = new QHBoxLayout();
        m_lblClockBigType = new QLabel(tr("--"));
        m_lblClockBigType->setProperty("role", "badge");
        m_lblClockBigType->setProperty("badge", "idle");
        m_lblClockBigState = new QLabel(tr("IDLE"));
        m_lblClockBigState->setProperty("role", "badge");
        m_lblClockBigState->setProperty("badge", "idle");
        badgeRow->addWidget(m_lblClockBigType);
        badgeRow->addWidget(m_lblClockBigState);
        badgeRow->addStretch();
        form->addRow(createValLabel(tr("时间码源 / 状态:")), [&]{ auto *w=new QWidget(); w->setLayout(badgeRow); return w; }());

        v->addLayout(form);
        v->addStretch();

        // 列2 第1行: 实时时间码显示卡 (录制引擎卡右侧, 纯显示)
        root->addWidget(createCard(tr("实时时间码显示"), body), 0, 1);
    }

    // === 媒体播放器 (音频波形 / 视频画面) ===
    // 音视频源: 联动录制 — 播放器 ▶/■ 即录制启停, 主时钟文件 = "时间码源配置"卡"媒体文件",
    //   时间码由播放器位置同步给出 (PlayerSyncClock); 页内启停按钮隐藏;
    // 其他源 (内置定时器/MIDI): 播放器完全独立, 自由打开/播放任何文件预览
    {
        m_mediaPlayer = new MediaPlayerPanel();
        m_mediaPlayer->setMinimumHeight(320);
        const bool _compactScreen = QGuiApplication::primaryScreen()
                && QGuiApplication::primaryScreen()->availableGeometry().width() < 1400;
        m_mediaPlayer->setMinimumWidth(_compactScreen ? 300 : 480);   // 播放器列保证 16:9 画面可用宽度
        m_grpMediaPlayer = createCard(tr("媒体播放器 — 视频画面"), m_mediaPlayer);

        // 播放器 ▶ = 启动录制 (仅音视频源; 已在录制中则表现为暂停/恢复预览, 不重复启动)。
        // 延后一拍执行: playClicked 发出后播放器自身还会 toggle 一次播放/暂停,
        // 若在槽内立即起播会被 toggle 反向暂停
        connect(m_mediaPlayer, &MediaPlayerPanel::playClicked, this, [this]{
            const auto t = SyncClockType(m_cmbClockType->currentData().toInt());
            if (t != SyncClockType::VideoFile && t != SyncClockType::AudioFile) return;
            QTimer::singleShot(0, this, [this]{
                const auto t2 = SyncClockType(m_cmbClockType->currentData().toInt());
                if (t2 != SyncClockType::VideoFile && t2 != SyncClockType::AudioFile) return;
                if (!m_engine) onRecordStartClicked();
            });
        });
        // 播放器 ■ = 停止录制 (仅音视频源; 面板随后自行 stop + 归位。
        // 其他源播放器独立, ■ 不影响录制)
        connect(m_mediaPlayer, &MediaPlayerPanel::stopClicked, this, [this]{
            const auto t = SyncClockType(m_cmbClockType->currentData().toInt());
            if (t != SyncClockType::VideoFile && t != SyncClockType::AudioFile) return;
            if (m_engine) onRecordStopClicked();
        });
        // 音视频源: 主时钟文件播完 → 自动停止录制 (无循环)
        connect(m_mediaPlayer, &MediaPlayerPanel::mediaEnded, this, [this]{
            const auto t = SyncClockType(m_cmbClockType->currentData().toInt());
            if (t != SyncClockType::VideoFile && t != SyncClockType::AudioFile) return;
            if (m_engine) onRecordStopClicked();
        });

        // 音频波形独立卡片: 列3 第3行 (播放器下方)
        QWidget *waveCard = createCard(tr("音频波形"), m_mediaPlayer->waveformView());
        root->addWidget(waveCard, 2, 2);

        // 播放器: 列3 第2行 (时间码源配置卡下方, 波形卡上方)
        root->addWidget(m_grpMediaPlayer, 1, 2);

        // 播放器内打开文件时: 自动探测文件实际帧率并同步给播放器 (媒体文件唯一入口);
        // 音频无帧率概念, 与录制节拍默认一致按 30fps 显示
        connect(m_mediaPlayer, &MediaPlayerPanel::fileOpened, this, [this](const QString &path){
            int fps = probeMediaFile(path).fps;
            if (fps <= 0 && QStringList{"wav", "mp3", "flac", "aac", "m4a", "ogg"}
                                .contains(QFileInfo(path).suffix().toLower()))
                fps = 30;
            if (fps > 0 && m_mediaPlayer)
                m_mediaPlayer->setTimecodeFrameRate(fps);
        });
    }

    // 自动化测试钩子: ARTNET_UI_MEDIA_FILE=/path/to/media.wav 预填时间码源媒体文件并切到对应源
    const QString mediaEnv = qEnvironmentVariable("ARTNET_UI_MEDIA_FILE");
    if (!mediaEnv.isEmpty() && m_editMediaFile) {
        const QString suffix = QFileInfo(mediaEnv).suffix().toLower();
        const bool isVideoExt = QStringList{"mp4", "mov", "mkv", "avi", "webm", "m4v"}.contains(suffix);
        const int idx = m_cmbClockType->findData(
            int(isVideoExt ? SyncClockType::VideoFile : SyncClockType::AudioFile));
        if (idx >= 0) m_cmbClockType->setCurrentIndex(idx);
        m_editMediaFile->setText(mediaEnv);
        syncMediaFileToPlayer();   // 预填后播放器一同加载
    }
}

// ============================================================
// 单向同步: 时间码源"媒体文件"路径确定 (浏览选中 / 编辑回车失焦 / 启动恢复配置 /
// 切换到音视频源 / 测试钩子预填) → 播放器加载同一文件。
// 仅当前源类型为音频/视频时生效; 文件不存在或扩展名与当前类型不符 → 不加载, logWarn。
// openFile 等价播放器"打开"流程: 停止当前播放但不自动播放, 探测帧率 (fileOpened 桥接)、
// 更新进度条/波形。播放器自身"打开"不回写本页路径框 (单向, 无连接)。
// 与录制启动时"以 m_editMediaFile 为准不同则重载播放器"的既有逻辑互不冲突
// (那条处理启动录制时刻的兜底, 本函数处理选择文件时刻的即时跟随)。
// ============================================================
void ArtNetRecorderMainWindow::syncMediaFileToPlayer() {
    if (!m_mediaPlayer || !m_editMediaFile || !m_cmbClockType) return;
    const auto type = SyncClockType(m_cmbClockType->currentData().toInt());
    if (type != SyncClockType::AudioFile && type != SyncClockType::VideoFile) return;
    const QString path = m_editMediaFile->text().trimmed();
    if (path.isEmpty()) return;
    if (m_mediaPlayer->filePath() == path) return;   // 已加载同一文件, 不重复开
    if (!QFileInfo::exists(path)) {
        logWarn(tr("媒体文件不存在, 播放器未加载: %1").arg(path));
        return;
    }
    // 扩展名与当前源类型匹配校验 (与"浏览"过滤同一套列表)
    const QString suffix = QFileInfo(path).suffix().toLower();
    const QStringList audioExt{"wav", "mp3", "flac", "aac", "m4a", "ogg"};
    const QStringList videoExt{"mp4", "mov", "mkv", "avi", "webm", "m4v"};
    const bool okExt = (type == SyncClockType::AudioFile) ? audioExt.contains(suffix)
                                                          : videoExt.contains(suffix);
    if (!okExt) {
        logWarn(tr("文件扩展名 .%1 与当前时间码源类型 (%2) 不符, 播放器未加载: %3")
                    .arg(suffix.toUpper(),
                         type == SyncClockType::AudioFile ? tr("音频") : tr("视频"), path));
        return;
    }
    m_mediaPlayer->openFile(path);
}

// ============================================================
// 时间码源单选: 只显示当前源对应的配置项
// ============================================================
void ArtNetRecorderMainWindow::updateClockConfigRows() {
    if (!m_cmbClockType) return;
    const auto type = SyncClockType(m_cmbClockType->currentData().toInt());

    const bool isTimer = (type == SyncClockType::InternalTimer);
    const bool isMidi  = (type == SyncClockType::MidiMTC);
    // 音视频源: 页内仅"媒体文件"一行 (联动录制的主时钟文件), 帧率由 FFmpeg 探测,
    // 启停走播放器 ▶/■ 键 (页内启停按钮隐藏)
    const bool isMedia = (type == SyncClockType::VideoFile
                          || type == SyncClockType::AudioFile);

    if (m_grpClockTimer)  m_grpClockTimer->setVisible(isTimer);
    if (m_grpClockMidi)   m_grpClockMidi->setVisible(isMidi);
    if (m_grpClockFile)   m_grpClockFile->setVisible(isMedia);
    if (m_grpMediaPlayer) m_grpMediaPlayer->setVisible(true);   // 播放器常显, 便于随时试听/看波形
    // 音视频源: 启停入口 = 播放器 ▶/■ 键, 隐藏页内时间码启停按钮;
    // 其他源 (内置定时器/MIDI): 显示页内启停按钮, 播放器独立预览
    if (m_btnClkStart) m_btnClkStart->setVisible(!isMedia);
    if (m_btnClkStop)  m_btnClkStop->setVisible(!isMedia);
}

// ============================================================
// 页面 3: 转发输出 — OutputManager targets 表格
// ============================================================
QWidget *ArtNetRecorderMainWindow::buildPageOutput() {
    auto *page = new QWidget();
    auto *root = new QVBoxLayout(page);
    root->setContentsMargins(16, 16, 16, 16);
    root->setSpacing(14);

    // 顶部操作按钮
    auto *btnRow = new QHBoxLayout();
    m_btnAddArtNet = new QPushButton(tr("+ 添加 ArtNet 目标"));
    m_btnAddDmx    = new QPushButton(tr("+ 添加 DMX512 目标"));
    m_btnRemove    = new QPushButton(tr("🗑 移除选中"));
    m_btnRemove->setProperty("action", "icon");
    btnRow->addWidget(m_btnAddArtNet);
    btnRow->addWidget(m_btnAddDmx);
    btnRow->addWidget(m_btnRemove);
    btnRow->addStretch();

    // 右侧状态标签
    auto *statusLbl = new QLabel(tr("转发输出配置 — 运行时由 RecorderEngine 调用 OutputManager"));
    statusLbl->setStyleSheet("color: #4b6584; font-size: 11px;");
    btnRow->addWidget(statusLbl);

    root->addLayout(btnRow);

    // Target 列表表格
    m_tblOutputTargets = new QTableWidget(page);
    m_tblOutputTargets->setColumnCount(6);
    m_tblOutputTargets->setHorizontalHeaderLabels({
        tr("ID"), tr("类型"), tr("目标 (IP/端口)"), tr("已启用"), tr("过滤 Universes"), tr("状态")
    });
    m_tblOutputTargets->horizontalHeader()->setStretchLastSection(true);
    m_tblOutputTargets->horizontalHeader()->setSectionResizeMode(QHeaderView::ResizeToContents);
    m_tblOutputTargets->horizontalHeader()->setSectionResizeMode(2, QHeaderView::Stretch);
    m_tblOutputTargets->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_tblOutputTargets->setEditTriggers(QAbstractItemView::NoEditTriggers);

    // 预置 2 行示例数据 (展示用)
    QList<QList<QString>> demoRows = {
        {"1", "ArtNet",  "127.0.0.1:6454", "是", "全部 (0,1,2,3)", "就绪"},
        {"2", "DMX512",  "COM3 @ 250k",   "是", "Universe 1",     "就绪"},
    };
    m_tblOutputTargets->setRowCount(demoRows.size());
    for (int r = 0; r < demoRows.size(); ++r)
        for (int c = 0; c < demoRows[r].size(); ++c)
            m_tblOutputTargets->setItem(r, c, new QTableWidgetItem(demoRows[r][c]));

    root->addWidget(m_tblOutputTargets, 1);

    // 底部说明
    auto *note = new QLabel(
        tr("提示: 此页展示 OutputManager 管理的所有 OutputTargetConfig. "
           "实际启动/停止由 RecorderEngine 在 start()/stop() 时统一调用."));
    note->setStyleSheet("color: #4b6584; font-size: 11px; padding: 4px;");
    note->setWordWrap(true);
    root->addWidget(note);

    return page;
}

// ============================================================
// 页面: DMX512 专项测试 (端口 / 环回 / 时序 / 走灯)
// ============================================================

// 按 DMX512 电气参数打开串口: 250000 8N2, 无流控
static bool openDmxPort(QSerialPort *sp, const QString &name) {
    if (!sp) return false;
    if (sp->isOpen()) sp->close();
    sp->setPortName(name);
    sp->setBaudRate(250000);
    sp->setDataBits(QSerialPort::Data8);
    sp->setStopBits(QSerialPort::TwoStop);
    sp->setParity(QSerialPort::NoParity);
    sp->setFlowControl(QSerialPort::NoFlowControl);
    return sp->open(QIODevice::ReadWrite);
}

void ArtNetRecorderMainWindow::refreshDmxTestPorts() {
    if (!m_dmxTxPort || !m_dmxRxPort) return;

    const QString curTx = m_dmxTxPort->currentText();
    const QString curRx = m_dmxRxPort->currentText();
    m_dmxTxPort->clear();
    m_dmxRxPort->clear();
    m_dmxRxPort->addItem(tr("(不接收)"));

    const auto ports = QSerialPortInfo::availablePorts();
    for (const QSerialPortInfo &info : ports) {
        const QString name = info.portName();
        m_dmxTxPort->addItem(name);
        m_dmxRxPort->addItem(name);
    }
    if (ports.isEmpty()) {
        m_dmxTxPort->addItem(tr("(未检测到串口)"));
        appendLog(tr("DMX512 测试: 未检测到可用串口"), "warn");
    } else {
        appendLog(tr("DMX512 测试: 检测到 %1 个串口").arg(ports.size()), "info");
    }

    const int iTx = m_dmxTxPort->findText(curTx);
    if (iTx >= 0) m_dmxTxPort->setCurrentIndex(iTx);
    const int iRx = m_dmxRxPort->findText(curRx);
    if (iRx >= 0) m_dmxRxPort->setCurrentIndex(iRx);
}

void ArtNetRecorderMainWindow::startDmxTestTx() {
    if (m_dmxRxTestMode) stopDmxRxTest();   // 收发互斥

    const QString tx = m_dmxTxPort->currentText();
    // 接收端口可用且与发送不同 → 发送不可用时自动降级为"仅接收测试", 不静默丢弃接收配置
    const QString rxPre = m_dmxRxPort ? m_dmxRxPort->currentText() : QString();
    const bool rxSelectable = !rxPre.isEmpty() && !rxPre.startsWith("(") && rxPre != tx;
    if (tx.isEmpty() || tx.startsWith("(")) {
        if (rxSelectable) {
            appendLog(tr("DMX512 测试: 未选择发送端口, 自动转为仅接收测试 (%1)").arg(rxPre), "warn");
            startDmxRxTest();
            return;
        }
        appendLog(tr("DMX512 测试: 请先选择发送端口"), "error");
        return;
    }

    m_dmxTxSerial = new QSerialPort(this);
    if (!openDmxPort(m_dmxTxSerial, tx)) {
        appendLog(tr("DMX512 测试: 打开 %1 失败 (%2) — 该端口可能正被桥接或其他程序占用")
                      .arg(tx, m_dmxTxSerial->errorString()), "error");
        delete m_dmxTxSerial;
        m_dmxTxSerial = nullptr;
        if (rxSelectable) {
            appendLog(tr("DMX512 测试: 发送端口不可用, 自动转为仅接收测试 (%1)").arg(rxPre), "warn");
            startDmxRxTest();
        }
        return;
    }

    m_dmxTxBuf = QByteArray(512, 0);
    m_dmxRxAccum.clear();
    m_dmxRxRaw.clear();
    m_dmxRxLocked = false;
    m_dmxRxLastChunkUs = -1;
    m_dmxRxLastGapUs = 0;
    m_dmxRxClock.restart();
    m_dmxTxCount = 0; m_dmxRxCount = 0; m_dmxMismatch = 0; m_dmxTxBytes = 0;
    m_dmxIntervalUs = 0; m_dmxLastRxUs = 0;
    m_dmxScanCh = 0; m_dmxRamp = 0; m_dmxRampUp = true;
    m_dmxLastStepMs = QDateTime::currentMSecsSinceEpoch();

    // 可选接收端口 (环回测试需要 TX/RX 两个物理口或环回线)
    QString rxInfo;
    const QString rx = m_dmxRxPort->currentText();
    if (rx == tx) {
        appendLog(tr("DMX512 测试: 收发同一端口无法环回, 本次仅发送"), "warn");
        rxInfo = tr("<span style='color:#ffb300'> · 环回未开启</span>");
    } else if (!rx.isEmpty() && !rx.startsWith("(")) {
        m_dmxRxSerial = new QSerialPort(this);
        if (openDmxPort(m_dmxRxSerial, rx)) {
            connect(m_dmxRxSerial, &QSerialPort::readyRead, this,
                    [this]{ onDmxTestRxData(); });
            appendLog(tr("DMX512 测试: 环回接收已开启 (%1)").arg(rx), "info");
            rxInfo = tr("<span style='color:#00d4ff'> · 环回 %1</span>").arg(rx);
        } else {
            appendLog(tr("DMX512 测试: 打开接收端口 %1 失败 (%2)")
                          .arg(rx, m_dmxRxSerial->errorString()), "warn");
            delete m_dmxRxSerial;
            m_dmxRxSerial = nullptr;
            rxInfo = tr("<span style='color:#ffb300'> · 环回 %1 打开失败</span>").arg(rx);
        }
    }

    // 没有物理环回但需要观察实时输入页时, 自动开启软件环回模拟
    if (!m_dmxRxSerial && m_dmxLoopbackSim && !m_dmxLoopbackSim->isChecked()
        && m_dmxFeedIn && m_dmxFeedIn->isChecked()) {
        m_dmxLoopbackSim->setChecked(true);
        rxInfo += tr("<span style='color:#00d4ff'> · 模拟回显</span>");
    }

    startStreamTask(m_dmxTxTaskId, qMax(1, 1000 / qMax(1, m_dmxFrameRate->value())));
    if (m_dmxLoopbackSim && m_dmxLoopbackSim->isChecked()) {
        appendLog(m_dmxRxSerial
                      ? tr("DMX512 测试: 已使用物理环回, 软件环回模拟不生效")
                      : tr("DMX512 测试: 无物理环回, 软件环回模拟已开启 (发送帧直接写入实时输入页)"),
                  "warn");
    }
    m_btnDmxTx->setText(tr("■ 停止发送"));
    if (m_lblDmxState)
        m_lblDmxState->setText(tr("<span style='color:#00e676'>发送中 → %1 · %2 fps%3</span>")
                                   .arg(tx).arg(m_dmxFrameRate->value()).arg(rxInfo));
    const int bm = m_dmxBreakMode ? m_dmxBreakMode->currentIndex() : 0;
    const QString breakText = bm == 1 ? tr(", 波特率模拟 Break: 57600 发 0x00 → 250000 发 513 字节")
                              : (bm == 2 ? tr(", 无 Break") : QString());
    appendLog(tr("DMX512 测试: 开始在 %1 发送 (250000 8N2, %2 fps%3)")
                  .arg(tx).arg(m_dmxFrameRate->value()).arg(breakText), "info");
}

void ArtNetRecorderMainWindow::stopDmxTestTx() {
    stopStreamTask(m_dmxTxTaskId);
    if (m_dmxTxSerial) {
        m_dmxTxSerial->setBreakEnabled(false);
        m_dmxTxSerial->close();
        m_dmxTxSerial->deleteLater();
        m_dmxTxSerial = nullptr;
    }
    if (m_dmxRxSerial) {
        m_dmxRxSerial->close();
        m_dmxRxSerial->deleteLater();
        m_dmxRxSerial = nullptr;
    }
    m_dmxRxTestMode = false;
    if (m_btnDmxTx) m_btnDmxTx->setText(tr("▶ 开始发送"));
    if (m_btnDmxRxTest) m_btnDmxRxTest->setText(tr("▶ 接收测试"));
    if (m_lblDmxState)
        m_lblDmxState->setText(tr("<span style='color:#8fb3d9'>已停止</span>"));
    appendLog(tr("DMX512 测试: 已停止 (发送 %1 帧, 接收 %2 帧)")
                  .arg(m_dmxTxCount).arg(m_dmxRxCount), "info");
}

void ArtNetRecorderMainWindow::startDmxRxTest() {
    if (m_dmxTxSerial && m_dmxTxSerial->isOpen()) stopDmxTestTx();   // 收发互斥

    const QString rx = m_dmxRxPort->currentText();
    if (rx.isEmpty() || rx.startsWith("(")) {
        appendLog(tr("DMX512 测试: 接收测试请先在「接收端口 (环回)」选择串口"), "error");
        return;
    }

    m_dmxRxSerial = new QSerialPort(this);
    if (!openDmxPort(m_dmxRxSerial, rx)) {
        appendLog(tr("DMX512 测试: 打开接收端口 %1 失败 (%2)")
                      .arg(rx, m_dmxRxSerial->errorString()), "error");
        delete m_dmxRxSerial;
        m_dmxRxSerial = nullptr;
        return;
    }
    connect(m_dmxRxSerial, &QSerialPort::readyRead, this, [this]{ onDmxTestRxData(); });

    // 只统计接收, 清空本次计数
    m_dmxRxAccum.clear();
    m_dmxRxRaw.clear();
    m_dmxRxLocked = false;
    m_dmxRxLastChunkUs = -1;
    m_dmxRxLastGapUs = 0;
    m_dmxRxClock.restart();
    m_dmxTxCount = 0; m_dmxRxCount = 0; m_dmxMismatch = 0;
    m_dmxIntervalUs = 0; m_dmxLastRxUs = 0;
    m_dmxRxTestMode = true;

    if (m_btnDmxRxTest) m_btnDmxRxTest->setText(tr("■ 停止接收"));
    if (m_lblDmxState)
        m_lblDmxState->setText(tr("<span style='color:#00d4ff'>接收测试中 ← %1</span>").arg(rx));
    appendLog(tr("DMX512 测试: 开始接收测试 %1 (250000 8N2, 仅接收不发送)").arg(rx), "info");
}

void ArtNetRecorderMainWindow::stopDmxRxTest() {
    if (m_dmxRxSerial) {
        m_dmxRxSerial->close();
        m_dmxRxSerial->deleteLater();
        m_dmxRxSerial = nullptr;
    }
    m_dmxRxTestMode = false;
    if (m_btnDmxRxTest) m_btnDmxRxTest->setText(tr("▶ 接收测试"));
    if (m_lblDmxState)
        m_lblDmxState->setText(tr("<span style='color:#8fb3d9'>已停止</span>"));
    appendLog(tr("DMX512 测试: 接收测试已停止 (共接收 %1 帧)").arg(m_dmxRxCount), "info");
}

void ArtNetRecorderMainWindow::writeDmxTestFrame() {
    if (!m_dmxTxSerial || !m_dmxTxSerial->isOpen()) return;

    // 背压保护: 上一帧仍在串口缓冲排队时跳过本帧。
    // 历史问题: 每帧 flush() 在 UI 线程阻塞约 21ms (513 字节 @250000),
    // 40fps 时 UI 线程 80%+ 时间被占死, 桥接 23ms 节拍与实时页刷新被饿死,
    // 表现为"DMX512 测试页发送期间, 实时输入/输出数据卡住不动"。
    if (m_dmxTxSerial->bytesToWrite() > 0) return;

    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    const int mode = m_dmxMode ? m_dmxMode->currentIndex() : 0;   // 0 恒值 1 扫描 2 走灯
    const int ch = m_dmxChannel ? (m_dmxChannel->value() - 1) : 0;
    const int stepMs = m_dmxStepMs ? m_dmxStepMs->value() : 100;

    if (mode == 0) {
        // 恒值: 指定通道保持设定电平
        m_dmxTxBuf.fill(0);
        if (ch >= 0 && ch < 512) m_dmxTxBuf[ch] = char(m_dmxLevel->value());
    } else if (mode == 1) {
        // 单通道扫描: 每步点亮下一个通道
        if (nowMs - m_dmxLastStepMs >= stepMs) {
            m_dmxLastStepMs = nowMs;
            m_dmxScanCh = (m_dmxScanCh + 1) % 512;
        }
        m_dmxTxBuf.fill(0);
        m_dmxTxBuf[m_dmxScanCh] = char(255);
    } else {
        // 逐通道走灯: 光点从通道1起逐通道前进 (每 步进间隔 前进 1 个通道),
        // 头部通道用「电平」亮度, 后方 7 个通道渐暗形成拖尾, 512 通道循环
        if (nowMs - m_dmxLastStepMs >= stepMs) {
            m_dmxLastStepMs = nowMs;
            m_dmxScanCh = (m_dmxScanCh + 1) % 512;
        }
        m_dmxTxBuf.fill(0);
        const int head = m_dmxLevel ? m_dmxLevel->value() : 255;
        const int fade = head / 8 + 1;
        for (int t = 0; t < 8; ++t) {
            const int idx = (m_dmxScanCh - t + 512) % 512;
            m_dmxTxBuf[idx] = char(qMax(0, head - t * fade));
        }
    }

    QByteArray frame;
    frame.reserve(513);
    frame.append(char(0x00));      // DMX 起始码
    frame.append(m_dmxTxBuf);

    const int breakMode = m_dmxBreakMode ? m_dmxBreakMode->currentIndex() : 0;
    if (breakMode == 0) {
        m_dmxTxSerial->setBreakEnabled(true);     // Break
        QThread::usleep(120);                     // Break 时长 (~88us 以上)
        m_dmxTxSerial->setBreakEnabled(false);    // MAB
        QThread::usleep(12);
    } else if (breakMode == 1) {
        // 普通 RS485 芯片无 Break:
        //   1) 切到 57600 发送 1 个 0x00 (起始位 + 8 数据位 = 9 个低电平位 ≈ 156us) 作为 Break;
        //   2) 该字节的 2 个停止位即 MAB;
        //   3) 切回 250000 后仍完整发送 513 字节: 1 字节起始码 0x00 + 512 通道数据。
        // 低波特率的这个 0x00 只用于模拟 Break, 不计入后续 513 字节。
        m_dmxTxSerial->setBaudRate(57600);
        m_dmxTxSerial->write(QByteArray(1, char(0x00)));
        m_dmxTxSerial->flush();
        QThread::usleep(250);
        m_dmxTxSerial->setBaudRate(250000);
        QThread::usleep(30);
    }
    // breakMode == 2: 不发送 Break, 仅发起始码 + 数据

    // 异步写入: 数据进驱动缓冲由后台发送, 不在 UI 线程等待发送完成
    const qint64 written = m_dmxTxSerial->write(frame);
    if (written > 0) m_dmxTxBytes += quint64(written);
    m_dmxTxCount++;

    // 黑匣子 Tx 日志: 每秒一行 (端口/写字节/窗口帧数/HEX 前缀)
    {
        static QElapsedTimer t;
        static int winFrames = 0;
        if (!t.isValid()) t.start();
        winFrames++;
        if (t.elapsed() >= 1000) {
            QString hex;
            for (int i = 0; i < qMin(12, frame.size()); ++i)
                hex += QString(" %1").arg(static_cast<quint8>(frame[i]), 2, 16, QChar('0')).toUpper();
            LOG_INFO(QString("[DMX测试-Tx 黑匣子] port=%1 written=%2 fps=%3 hex=%4 ...")
                     .arg(m_dmxTxPort ? m_dmxTxPort->currentText() : QString("?"))
                     .arg(written).arg(winFrames).arg(hex.trimmed()));
            winFrames = 0;
            t.restart();
        }
    }

    // 勾选「发送数据 → 实时输出页」时, 把本帧通道数据送入实时输出监视 (域 0)
    if (m_dmxFeedOut && m_dmxFeedOut->isChecked())
        feedLiveUniverse(false, 0, m_dmxTxBuf, nowMs * 1000);

    // 软件环回模拟: 没有可用环回硬件时, 把刚发送的帧当作接收帧, 供实时输入页观察
    if (m_dmxLoopbackSim && m_dmxLoopbackSim->isChecked() && !m_dmxRxSerial) {
        const qint64 nowUs = nowMs * 1000;
        m_dmxRxCount++;
        if (m_dmxLastRxUs > 0) m_dmxIntervalUs = nowUs - m_dmxLastRxUs;
        m_dmxLastRxUs = nowUs;
        if (m_dmxFeedIn && m_dmxFeedIn->isChecked())
            feedLiveUniverse(true, 0, m_dmxTxBuf, nowUs);
    }
}

void ArtNetRecorderMainWindow::onDmxTestRxData() {
    if (!m_dmxRxSerial) return;
    const QByteArray chunk = m_dmxRxSerial->readAll();
    if (chunk.isEmpty()) return;

    // ── 帧头判定 (按到达间隔识别 Break/帧边界) ──────────────────────────
    // 原理: 0x00 字节本身分不清是起始码还是数据, 但 DMX 规定 Break ≥88µs + MAB,
    // 且发送端按 30fps 节拍发帧 (帧上线 22.6ms, 帧间空闲 ~10.7ms):
    // 帧头 0x00 与上一字节的到达间隔必然远大于帧内字节间隔 (44µs/字节,
    // USB 分块后帧内块间隔 ~2.8ms)。
    // Qt 串口拿不到逐字节时间戳, 用 readyRead 块到达间隔近似逐字节间隔:
    // 块间隔 > 5ms (帧内 ~2.8ms, 帧间 ~10.7ms) 且块首字节为 0x00 → 判定帧头。
    const qint64 chunkUs = m_dmxRxClock.isValid() ? m_dmxRxClock.nsecsElapsed() / 1000 : 0;
    const qint64 gapUs = (m_dmxRxLastChunkUs < 0) ? 0 : chunkUs - m_dmxRxLastChunkUs;
    m_dmxRxLastChunkUs = chunkUs;
    m_dmxRxLastGapUs = gapUs;
    constexpr qint64 kBreakGapUs = 5000;
    const bool headEvent = gapUs > kBreakGapUs && static_cast<quint8>(chunk[0]) == 0x00;

    m_dmxRxRaw.append(chunk);
    if (m_dmxRxRaw.size() > 64) m_dmxRxRaw = m_dmxRxRaw.right(64);

    if (!m_dmxRxLocked) {
        // 未锁相: 丢弃一切非帧头字节, 只等"0x00 + 大间隔"事件重新锁定。
        // 不再"丢 1 字节找 0x00"重同步 —— 数据含 0x00 时会永久锁死在数据内
        // (14 通道偏移根因); 锁不上最多等下一帧边界 (~33ms), 不会错帧。
        if (!headEvent) return;
        m_dmxRxAccum.clear();
        m_dmxRxLocked = true;
    }
    m_dmxRxAccum.append(chunk);

    // 接收一律按标准 DMX512 帧: 起始码 0x00 + 512 通道 = 513 字节
    // (Break 只在发送端定义, 接收端不区分 break 方式)
    const int frameLen = 513, dataOff = 1;

    while (m_dmxRxAccum.size() >= frameLen) {
        const QByteArray frame = m_dmxRxAccum.left(frameLen);
        if (dataOff > 0 && uchar(frame[dataOff - 1]) != 0x00) {
            // 帧头不符 → 相位丢失 (丢字节/驱动粘包跨界): 清空回到未锁相,
            // 等下一个"0x00 + 大间隔"帧头事件重锁, 绝不在数据 0x00 上凑合成帧
            m_dmxRxAccum.clear();
            m_dmxRxLocked = false;
            break;
        }
        m_dmxRxAccum.remove(0, frameLen);

        QByteArray dmx = frame.mid(dataOff, 512);
        if (dmx.size() < 512) dmx.append(QByteArray(512 - dmx.size(), 0));

        m_dmxRxCount++;
        const qint64 nowUs = QDateTime::currentMSecsSinceEpoch() * 1000;
        if (m_dmxLastRxUs > 0) m_dmxIntervalUs = nowUs - m_dmxLastRxUs;
        m_dmxLastRxUs = nowUs;

        // 黑匣子 Rx 日志: 每秒一行 (端口/窗口帧数/帧间隔/HEX 前缀)
        {
            static QElapsedTimer t;
            static int winFrames = 0;
            if (!t.isValid()) t.start();
            winFrames++;
            if (t.elapsed() >= 1000) {
                QString hex;
                for (int i = 0; i < qMin(12, dmx.size()); ++i)
                    hex += QString(" %1").arg(static_cast<quint8>(dmx[i]), 2, 16, QChar('0')).toUpper();
                LOG_INFO(QString("[DMX测试-Rx 黑匣子] port=%1 fps=%2 intervalUs=%3 locked=%4 lastGapUs=%5 hex=%6 ...")
                         .arg(m_dmxRxPort ? m_dmxRxPort->currentText() : QString("?"))
                         .arg(winFrames).arg(m_dmxIntervalUs)
                         .arg(m_dmxRxLocked ? 1 : 0).arg(m_dmxRxLastGapUs)
                         .arg(hex.trimmed()));
                winFrames = 0;
                t.restart();
            }
        }

        // 勾选「接收数据 → 实时输入页」时, 把环回收到的通道数据送入实时输入监视 (域 0)
        if (m_dmxFeedIn && m_dmxFeedIn->isChecked())
            feedLiveUniverse(true, 0, dmx, nowUs);

        // 环回比对 (仅发送测试时有基准; 独立接收测试不参与比对)
        if (m_dmxTxSerial && m_dmxTxSerial->isOpen()) {
            for (int i = 0; i < 512; ++i)
                if (dmx[i] != m_dmxTxBuf[i]) m_dmxMismatch++;
        }
    }

    // 防止异常数据无限累积
    if (m_dmxRxAccum.size() > 4096) {
        m_dmxRxAccum.clear();
        m_dmxRxLocked = false;
    }
}

void ArtNetRecorderMainWindow::updateDmxTestStats() {
    if (m_lblDmxTxFrames) m_lblDmxTxFrames->setText(QString::number(m_dmxTxCount));
    if (m_lblDmxRxFrames) m_lblDmxRxFrames->setText(QString::number(m_dmxRxCount));
    if (m_lblDmxMismatch) m_lblDmxMismatch->setText(QString::number(m_dmxMismatch));

    if (m_lblDmxInterval) {
        if (m_dmxIntervalUs > 0)
            m_lblDmxInterval->setText(QString("%1 ms").arg(m_dmxIntervalUs / 1000.0, 0, 'f', 1));
        else
            m_lblDmxInterval->setText("-- ms");
    }
    if (m_lblDmxRate) {
        if (m_dmxIntervalUs > 0)
            m_lblDmxRate->setText(QString("%1 Hz").arg(1e6 / double(m_dmxIntervalUs), 0, 'f', 1));
        else
            m_lblDmxRate->setText("-- Hz");
    }
    if (m_lblDmxHex) {
        m_lblDmxHex->setText(m_dmxRxRaw.isEmpty()
                                 ? QString("--")
                                 : QString::fromLatin1(m_dmxRxRaw.toHex(' ')).toUpper());
    }
    if (m_lblDmxTxBytes) m_lblDmxTxBytes->setText(QString::number(m_dmxTxBytes));
}

// ============================================================
// Art-Net / NPU 收发测试页 (共用实现)
// ============================================================
static QString netTestName(ProtocolType t) {
    if (t == ProtocolType::ArtNet) return QStringLiteral("Art-Net");
    if (t == ProtocolType::Sacn)   return QStringLiteral("sACN");
    return QStringLiteral("NPU");
}

static quint16 netTestRxPort(ProtocolType t) {
    if (t == ProtocolType::ArtNet) return ArtNet::DEFAULT_PORT;
    if (t == ProtocolType::Sacn)   return 5568;
    return NpuProtocol::DEFAULT_PORT;
}

static void resetNetTestCounters(NetTestPage *p) {
    p->txBuf = QByteArray(512, 0);
    p->rxAccum.clear();
    p->txCount = p->rxCount = p->mismatch = 0;
    p->lastRxUs = p->intervalUs = 0;
    p->lastStepMs = QDateTime::currentMSecsSinceEpoch();
    p->scanCh = 0; p->ramp = 0; p->rampUp = true;
}

static void fillNetTestPattern(NetTestPage *p, qint64 nowMs) {
    // 0 恒值 1 单通道扫描 2 逐通道走灯 3 全通道阶梯 4 全通道恒值渐变 5 分组扫描(8×64)
    const int mode = p->cmbMode ? p->cmbMode->currentIndex() : 0;
    const int ch = p->spinChannel ? (p->spinChannel->value() - 1) : 0;
    const int stepMs = p->spinStepMs ? p->spinStepMs->value() : 100;
    const bool stepDue = (nowMs - p->lastStepMs >= stepMs);
    if (stepDue) p->lastStepMs = nowMs;

    p->txBuf.fill(0);
    if (mode == 0) {
        if (ch >= 0 && ch < 512) p->txBuf[ch] = char(p->spinLevel->value());
    } else if (mode == 1) {
        if (stepDue) p->scanCh = (p->scanCh + 1) % 512;
        p->txBuf[p->scanCh] = char(255);
    } else if (mode == 2) {
        if (stepDue) {
            p->ramp += p->rampUp ? 5 : -5;
            if (p->ramp >= 255) { p->ramp = 255; p->rampUp = false; }
            if (p->ramp <= 0)   { p->ramp = 0;   p->rampUp = true; }
        }
        if (ch >= 0 && ch < 512) p->txBuf[ch] = char(p->ramp);
    } else if (mode == 3) {
        // 512 通道全阶梯: 0..255 循环两轮, 校验全通道数据完整性
        for (int i = 0; i < 512; ++i) p->txBuf[i] = char(i & 0xFF);
    } else if (mode == 4) {
        // 512 通道同步渐变: 全部通道一起升降
        if (stepDue) {
            p->ramp += p->rampUp ? 5 : -5;
            if (p->ramp >= 255) { p->ramp = 255; p->rampUp = false; }
            if (p->ramp <= 0)   { p->ramp = 0;   p->rampUp = true; }
        }
        p->txBuf.fill(char(p->ramp));
    } else {
        // 8 组 × 64 通道分组扫描: 当前组 64 通道全亮, 依次轮转
        if (stepDue) p->scanCh = (p->scanCh + 1) % 8;
        for (int i = p->scanCh * 64; i < p->scanCh * 64 + 64; ++i)
            p->txBuf[i] = char(p->spinLevel ? p->spinLevel->value() : 255);
    }
}

static QByteArray buildArtNetTestPacket(quint16 universe, const QByteArray &dmx, quint8 seq) {
    ArtNetDmxTxPacket pkt;
    pkt.sequence = seq;
    pkt.setUniverse(universe);
    pkt.setDmx(reinterpret_cast<const uint8_t*>(dmx.constData()), qMin<int>(512, dmx.size()));
    return QByteArray(reinterpret_cast<const char*>(&pkt), sizeof(pkt));
}

static QByteArray buildNpuTestPacket(quint16 universe, const QByteArray &dmx) {
    QByteArray pkt;
    pkt.reserve(4 + 512);
    const quint16 length = 514;                       // cmd + universe + 512
    pkt.append(char(length & 0xFF));
    pkt.append(char((length >> 8) & 0xFF));
    pkt.append(char(NpuProtocol::OP_DMX));
    pkt.append(char(universe & 0xFF));

    QByteArray d = dmx;
    if (d.size() < 512) d.append(QByteArray(512 - d.size(), 0));
    else if (d.size() > 512) d = d.left(512);
    pkt.append(d);
    return pkt;
}

static void updateNetTestState(NetTestPage *p) {
    if (!p || !p->lblState) return;
    const bool tx = (p->txSocket != nullptr);
    const bool rx = p->rxTestMode;
    const quint16 lp = p->spinListenPort ? quint16(p->spinListenPort->value())
                                         : netTestRxPort(p->type);
    if (tx && rx) {
        p->lblState->setText(
            QString("<span style='color:#00e676'>发送中 → %1:%2 · %3 fps</span>"
                    " <span style='color:#00d4ff'>+ 接收 UDP %4</span>")
                .arg(p->editTargetIp->text()).arg(p->spinTargetPort->value())
                .arg(p->spinFrameRate->value()).arg(lp));
    } else if (tx) {
        p->lblState->setText(QString("<span style='color:#00e676'>发送中 → %1:%2 · %3 fps</span>")
                                 .arg(p->editTargetIp->text()).arg(p->spinTargetPort->value())
                                 .arg(p->spinFrameRate->value()));
    } else if (rx) {
        p->lblState->setText(QString("<span style='color:#00d4ff'>接收测试中 ← UDP %1</span>")
                                 .arg(lp));
    } else {
        p->lblState->setText(QString("<span style='color:#8fb3d9'>已停止</span>"));
    }
}

void ArtNetRecorderMainWindow::startNetTestTx(NetTestPage *p) {
    if (!p) return;
    const QString name = netTestName(p->type);

    if (p->txSocket) return;
    p->txSocket = new QUdpSocket(this);
    if (!p->txSocket->bind(QHostAddress(QHostAddress::AnyIPv4), 0, QUdpSocket::ShareAddress)) {
        appendLog(tr("%1 测试: 发送 socket 绑定失败 (%2)").arg(name, p->txSocket->errorString()), "error");
        delete p->txSocket;
        p->txSocket = nullptr;
        return;
    }

    const QHostAddress target(p->editTargetIp->text().trimmed());
    if (target.isNull()) {
        appendLog(tr("%1 测试: 目标 IP 无效 (%2)").arg(name, p->editTargetIp->text()), "error");
        p->txSocket->close();
        delete p->txSocket;
        p->txSocket = nullptr;
        return;
    }

    resetNetTestCounters(p);
    if (p->type == ProtocolType::Sacn && p->cid.size() != 16)
        p->cid = makeTestCid();
    p->btnTx->setText(tr("■ 停止发送"));
    updateNetTestState(p);
    startStreamTask(p->txTaskId, qMax(1, 1000 / qMax(1, p->spinFrameRate->value())));
    appendLog(tr("%1 测试: 开始在 %2:%3 发送 (%4 fps, Universe %5)")
                  .arg(name, target.toString()).arg(p->spinTargetPort->value())
                  .arg(p->spinFrameRate->value()).arg(p->spinUniverse->value()), "info");
}

void ArtNetRecorderMainWindow::stopNetTestTx(NetTestPage *p) {
    if (!p) return;
    stopStreamTask(p->txTaskId);
    if (p->txSocket) {
        p->txSocket->close();
        p->txSocket->deleteLater();
        p->txSocket = nullptr;
    }
    if (p->btnTx) p->btnTx->setText(tr("▶ 开始发送"));
    if (p->btnLoop && !p->rxTestMode) p->btnLoop->setText(tr("▶ 回环测试"));
    p->loopStartMs = 0;
    updateNetTestState(p);
    appendLog(tr("%1 测试: 已停止发送 (发送 %2 帧)").arg(netTestName(p->type)).arg(p->txCount), "info");
}

void ArtNetRecorderMainWindow::startNetTestRx(NetTestPage *p) {
    if (!p || p->rxTestMode) return;
    const QString name = netTestName(p->type);
    const quint16 port = p->spinListenPort ? quint16(p->spinListenPort->value())
                                           : netTestRxPort(p->type);

    p->rxSocket = new QUdpSocket(this);
    if (!p->rxSocket->bind(QHostAddress(QHostAddress::AnyIPv4), port,
                           QUdpSocket::ShareAddress | QUdpSocket::ReuseAddressHint)) {
        appendLog(tr("%1 测试: 接收绑定 UDP %2 失败 (%3)")
                      .arg(name).arg(port).arg(p->rxSocket->errorString()), "error");
        delete p->rxSocket;
        p->rxSocket = nullptr;
        return;
    }
    connect(p->rxSocket, &QUdpSocket::readyRead, this, [this, p]{ onNetTestRx(p); });

    // sACN: 加入对应组播组 (239.255.x.x), 同时保留单播接收能力
    if (p->type == ProtocolType::Sacn) {
        p->lastUniverse = quint16(p->spinUniverse->value());
        if (!p->rxSocket->joinMulticastGroup(sacnMulticastAddress(p->lastUniverse)))
            appendLog(tr("sACN 测试: 加入组播 %1 失败 (%2), 仅接收单播")
                          .arg(sacnMulticastAddress(p->lastUniverse).toString(),
                               p->rxSocket->errorString()), "warn");
    }

    // 只重置接收统计, 不影响正在进行的发送计数
    p->rxAccum.clear();
    p->rxCount = 0; p->mismatch = 0;
    p->lastRxUs = 0; p->intervalUs = 0;
    p->rxTestMode = true;

    if (p->btnRx) p->btnRx->setText(tr("■ 停止接收"));
    updateNetTestState(p);
    appendLog(tr("%1 测试: 开始接收测试 UDP %2 (仅接收)").arg(name).arg(port), "info");
}

void ArtNetRecorderMainWindow::stopNetTestRx(NetTestPage *p) {
    if (!p) return;
    if (p->rxSocket) {
        if (p->type == ProtocolType::Sacn)
            p->rxSocket->leaveMulticastGroup(sacnMulticastAddress(p->lastUniverse));
        p->rxSocket->close();
        p->rxSocket->deleteLater();
        p->rxSocket = nullptr;
    }
    p->rxTestMode = false;
    if (p->btnRx) p->btnRx->setText(tr("▶ 接收测试"));
    if (p->btnLoop && !p->txSocket) p->btnLoop->setText(tr("▶ 回环测试"));
    p->loopStartMs = 0;
    updateNetTestState(p);
    appendLog(tr("%1 测试: 接收测试已停止 (共接收 %2 帧)")
                  .arg(netTestName(p->type)).arg(p->rxCount), "info");
}

void ArtNetRecorderMainWindow::writeNetTestFrame(NetTestPage *p) {
    if (!p || !p->txSocket) return;

    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    fillNetTestPattern(p, nowMs);

    const QHostAddress target(p->editTargetIp->text().trimmed());
    if (target.isNull()) return;

    const int uniMax = p->spinUniverse->maximum();
    const int uniBase = p->spinUniverse->value();
    const int uniCount = p->spinUniverseCount ? p->spinUniverseCount->value() : 1;
    const bool feedOut = p->chkFeedOut && p->chkFeedOut->isChecked();
    // 从起始域连续发送 N 个域 (8 域测试), 各域携带相同 512 通道图案
    for (int k = 0; k < uniCount; ++k) {
        const int u = uniBase + k;
        if (u > uniMax) break;
        const quint16 uni = quint16(u);
        QByteArray pkt;
        if (p->type == ProtocolType::ArtNet) {
            pkt = buildArtNetTestPacket(uni, p->txBuf, quint8(p->txCount & 0xFF));
        } else if (p->type == ProtocolType::Sacn) {
            const quint8 prio = quint8(p->spinPriority ? p->spinPriority->value() : 100);
            pkt = buildE131Packet(uni, p->txBuf, p->cid, prio, quint8(p->txCount & 0xFF), 0);
        } else {
            pkt = buildNpuTestPacket(uni, p->txBuf);
        }

        const qint64 sent = p->txSocket->writeDatagram(pkt, target, quint16(p->spinTargetPort->value()));
        if (sent <= 0) return;

        p->txCount++;
        p->lastUniverse = uni;
        if (feedOut)
            feedLiveUniverse(false, uni, p->txBuf, nowMs * 1000);
    }
}

// ArtDMX Universe 标准解码: 复用生产层实现 (录制管线与 UI 语义一致)
static quint16 decodeArtDmxUniverse(const uchar *d) {
    return ArtNet::decodeUniverse(d);
}

void ArtNetRecorderMainWindow::onNetTestRx(NetTestPage *p) {
    if (!p || !p->rxSocket) return;

    while (p->rxSocket->hasPendingDatagrams()) {
        const qint64 sz = p->rxSocket->pendingDatagramSize();
        if (sz <= 0) break;
        QByteArray data;
        data.resize(int(sz));
        if (p->rxSocket->readDatagram(data.data(), data.size()) < 0) break;

        QByteArray dmx;
        quint16 uni = 0;
        if (p->type == ProtocolType::ArtNet) {
            if (data.size() < 18) continue;
            if (std::memcmp(data.constData(), "Art-Net\0", 8) != 0) continue;
            const auto *d = reinterpret_cast<const uchar*>(data.constData());
            const quint16 op = quint16(d[8] | (d[9] << 8));
            if (op != ArtNet::OP_DMX) continue;
            const int len = int((d[16] << 8) | d[17]);   // Art-Net Length 为大端
            if (len <= 0) continue;
            uni = decodeArtDmxUniverse(d);
            dmx = data.mid(18, qMin(len, 512));   // 18 字节固定头后直接跟随通道数据 (无起始码)
        } else if (p->type == ProtocolType::Sacn) {
            if (data.size() < 126) continue;
            if (std::memcmp(data.constData() + 4, "ASC-E1.17", 9) != 0) continue;
            const auto *d = reinterpret_cast<const uchar*>(data.constData());
            if (!(d[21] == 0x04 && d[43] == 0x02 && d[119] == 0x02)) continue;
            if (d[120] != 0x00) continue;                 // 只处理 DMX 起始码
            uni = quint16((d[115] << 8) | d[116]);
            const int dmpLen = ((d[117] & 0x0F) << 8) | d[118];
            dmx = data.mid(121, qMin(qMax(0, dmpLen - 1), 512));
        } else {
            if (data.size() < 4 + 512) continue;
            const auto *d = reinterpret_cast<const uchar*>(data.constData());
            if (d[2] != NpuProtocol::OP_DMX) continue;
            uni = quint16(d[3]);
            dmx = data.mid(4, 512);
        }
        if (dmx.size() < 512) dmx.append(QByteArray(512 - dmx.size(), 0));

        p->rxCount++;
        const qint64 nowUs = QDateTime::currentMSecsSinceEpoch() * 1000;
        if (p->lastRxUs > 0) p->intervalUs = nowUs - p->lastRxUs;
        p->lastRxUs = nowUs;

        // 环回比对: 仅发送侧在运行时才有基准
        if (p->txSocket) {
            for (int i = 0; i < 512; ++i)
                if (dmx[i] != p->txBuf[i]) p->mismatch++;
        }

        if (p->chkFeedIn && p->chkFeedIn->isChecked())
            feedLiveUniverse(true, uni, dmx, nowUs);
    }
}

void ArtNetRecorderMainWindow::updateNetTestStats(NetTestPage *p) {
    if (!p) return;
    if (p->lblTxFrames) p->lblTxFrames->setText(QString::number(p->txCount));
    if (p->lblRxFrames) p->lblRxFrames->setText(QString::number(p->rxCount));
    if (p->lblMismatch) p->lblMismatch->setText(QString::number(p->mismatch));

    // 回环运行时用「接收帧数 / 运行时长」的平均值显示, 避免单次间隔抖动 (USB/事件循环会成批到达)
    const bool bothRunning = (p->txSocket != nullptr) && p->rxTestMode;
    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    if (bothRunning && p->loopStartMs == 0) p->loopStartMs = nowMs;
    double avgFps = 0.0;
    if (bothRunning && p->loopStartMs > 0) {
        const qint64 el = nowMs - p->loopStartMs;
        if (el > 0) avgFps = p->rxCount * 1000.0 / double(el);
    }

    if (p->lblInterval) {
        const double ms = avgFps > 0 ? 1000.0 / avgFps
                                     : (p->intervalUs > 0 ? p->intervalUs / 1000.0 : 0.0);
        p->lblInterval->setText(ms > 0 ? QString("%1 ms").arg(ms, 0, 'f', 1)
                                       : QString("-- ms"));
    }
    if (p->lblRate) {
        const double hz = avgFps > 0 ? avgFps
                                     : (p->intervalUs > 0 ? 1e6 / double(p->intervalUs) : 0.0);
        p->lblRate->setText(hz > 0 ? QString("%1 Hz").arg(hz, 0, 'f', 1)
                                   : QString("-- Hz"));
    }

    // ---- 回环自动判定: 发送与接收同时运行时, 采集 3 秒后给出结论 ----
    if (p->lblVerdict) {
        const bool both = (p->txSocket != nullptr) && p->rxTestMode;
        QString text;
        QString color = "#8fb3d9";
        int state = 0;
        if (!both) {
            text = tr("未运行回环（发送与接收同时运行后自动判定）");
        } else {
            if (p->loopStartMs == 0) p->loopStartMs = QDateTime::currentMSecsSinceEpoch();
            const qint64 elapsed = QDateTime::currentMSecsSinceEpoch() - p->loopStartMs;
            if (elapsed < 3000) {
                text = tr("采集中… 剩余 %1 秒（至少采集 3 秒）")
                           .arg((3000 - elapsed + 999) / 1000);
                state = 1;
            } else {
                const double fpsSet  = (p->spinFrameRate ? p->spinFrameRate->value() : 0.0)
                                     * double(p->spinUniverseCount ? p->spinUniverseCount->value() : 1);
                const double fpsAvg  = elapsed > 0 ? p->rxCount * 1000.0 / double(elapsed) : 0.0;
                const bool okCount = p->txCount > 0 && (p->rxCount + 2 >= p->txCount);
                const bool okRate  = fpsAvg > 0
                                     && qAbs(fpsAvg - fpsSet) <= qMax(3.0, fpsSet * 0.15);
                const bool levelMode = p->cmbMode && p->cmbMode->currentIndex() == 0;
                const bool okData = !levelMode || p->mismatch == 0;
                if (okCount && okRate && okData) {
                    text = tr("通过 — 收 %1 / 发 %2 帧，不一致 %3 字节，实测平均 %4 Hz")
                               .arg(p->rxCount).arg(p->txCount).arg(p->mismatch)
                               .arg(fpsAvg, 0, 'f', 1);
                    color = "#00e676";
                    state = 2;
                } else {
                    QStringList why;
                    if (!okCount) why << tr("接收帧数偏少");
                    if (!okRate)  why << tr("刷新率偏差大");
                    if (!okData)  why << tr("数据不一致");
                    text = tr("不通过 — %1（收 %2 / 发 %3 帧，不一致 %4 字节，实测平均 %5 Hz）")
                               .arg(why.join(tr("、")))
                               .arg(p->rxCount).arg(p->txCount).arg(p->mismatch)
                               .arg(fpsAvg, 0, 'f', 1);
                    color = "#ff5252";
                    state = 3;
                }
            }
        }
        p->lblVerdict->setText(QString("<span style='color:%1'>%2</span>")
                                   .arg(color, text.toHtmlEscaped()));
        if (state != p->verdictState && (state == 2 || state == 3)) {
            appendLog(tr("%1 回环自动判定: %2").arg(netTestName(p->type), text),
                      state == 2 ? "info" : "warn");
        }
        p->verdictState = state;
    }
}

QWidget *ArtNetRecorderMainWindow::buildPageNetTest(ProtocolType type) {
    const bool isArtNet = (type == ProtocolType::ArtNet);
    const bool isSacn   = (type == ProtocolType::Sacn);
    auto *p = new NetTestPage;
    p->type = type;
    if (isArtNet)      m_artnetTest = p;
    else if (isSacn)   m_sacnTest = p;
    else               m_npuTest = p;

    auto *page = new QWidget();
    auto *root = new QVBoxLayout(page);
    root->setContentsMargins(0, 0, 0, 0);
    root->setSpacing(10);

    auto *hint = new QLabel(
        isArtNet
            ? tr("Art-Net 收发测试 — UDP 发送 ArtDMX (默认 6454) + 本机接收比对 + 时序测量 + 走灯。"
                 "自测时目标 IP 填 127.0.0.1 即可在本机环回；对真实节点请填写其 IP。")
            : (isSacn
                   ? tr("sACN (E1.31) 收发测试 — UDP 发送 638 字节 E1.31 包 (默认 5568) + 本机接收比对 + 时序测量 + 走灯。"
                        "自测时目标 IP 填 127.0.0.1 即可在本机环回；组播接收会加入 239.255.x.x。")
                   : tr("NPU 收发测试 — UDP 发送 Ma-Net2 DMX 包 (默认 9999) + 本机接收比对 + 时序测量 + 走灯。"
                        "自测时目标 IP 填 127.0.0.1 即可在本机环回；对真实 NPU 节点请填写其 IP。")));
    hint->setWordWrap(true);
    hint->setStyleSheet("color:#8fb3d9; font-size:12px;");
    root->addWidget(hint);

    // ---- 目标与发送参数 ----
    auto *cfgBody = new QWidget;
    auto *cfg = new QGridLayout(cfgBody);
    cfg->setContentsMargins(0, 0, 0, 0);
    cfg->setHorizontalSpacing(12);
    cfg->setVerticalSpacing(8);

    p->editTargetIp = new QLineEdit(isArtNet ? "127.0.0.1" : "127.0.0.1");
    p->editTargetIp->setMinimumWidth(140);
    p->spinTargetPort = new QSpinBox;
    p->spinTargetPort->setRange(1, 65535);
    p->spinTargetPort->setValue(netTestRxPort(type));
    p->spinListenPort = new QSpinBox;
    p->spinListenPort->setRange(1, 65535);
    p->spinListenPort->setValue(netTestRxPort(type));
    p->spinListenPort->setToolTip(tr("接收测试绑定的本地 UDP 端口；回环时目标端口应与之相同（修改后需停止再重新开始接收）"));
    p->spinUniverse = new QSpinBox;
    p->spinUniverse->setRange(0, isArtNet ? 32767 : (isSacn ? 63999 : 255));
    p->spinUniverse->setValue(isSacn ? 1 : 0);
    p->spinUniverseCount = new QSpinBox;
    p->spinUniverseCount->setRange(1, 8);
    p->spinUniverseCount->setValue(1);
    p->spinUniverseCount->setSuffix(tr(" 域"));
    p->spinUniverseCount->setToolTip(tr("从起始域开始连续发送 N 个域 (含 8 域测试); 回环接收率 = 刷新率 × 域数"));
    p->spinFrameRate = new QSpinBox;
    p->spinFrameRate->setRange(1, 100);
    p->spinFrameRate->setValue(40);
    p->spinFrameRate->setSuffix(" fps");
    p->cmbMode = new QComboBox;
    p->cmbMode->addItem(tr("恒值输出"));
    p->cmbMode->addItem(tr("单通道扫描"));
    p->cmbMode->addItem(tr("逐通道走灯"));
    p->cmbMode->addItem(tr("全通道阶梯 (512)"));
    p->cmbMode->addItem(tr("全通道渐变 (512)"));
    p->cmbMode->addItem(tr("分组扫描 (8×64)"));
    p->spinChannel = new QSpinBox; p->spinChannel->setRange(1, 512); p->spinChannel->setValue(1);
    p->spinLevel = new QSpinBox;   p->spinLevel->setRange(0, 255);  p->spinLevel->setValue(255);
    p->spinStepMs = new QSpinBox;  p->spinStepMs->setRange(10, 5000); p->spinStepMs->setValue(100);
    p->spinStepMs->setSuffix(" ms");

    p->btnTx = new QPushButton(tr("▶ 开始发送"));
    p->btnTx->setProperty("action", "start");
    p->btnRx = new QPushButton(tr("▶ 接收测试"));
    p->btnRx->setProperty("action", "tool");
    p->btnRx->setToolTip(tr("只监听「接收端口」接收数据, 不发送; 可与发送同时运行以做本机环回"));
    p->btnLoop = new QPushButton(tr("▶ 回环测试"));
    p->btnLoop->setProperty("action", "tool");
    p->btnLoop->setToolTip(tr("一键回环: 目标 IP 设为 127.0.0.1、目标端口设为接收端口, 同时开始接收与发送"));
    p->lblState = new QLabel(tr("<span style='color:#8fb3d9'>已停止</span>"));

    cfg->addWidget(new QLabel(tr("目标 IP:")), 0, 0);
    cfg->addWidget(p->editTargetIp, 0, 1);
    cfg->addWidget(new QLabel(tr("目标端口:")), 0, 2);
    cfg->addWidget(p->spinTargetPort, 0, 3);
    cfg->addWidget(new QLabel(tr("接收端口:")), 0, 4);
    cfg->addWidget(p->spinListenPort, 0, 5);
    cfg->addWidget(new QLabel(isArtNet ? tr("起始域:") : tr("Universe:")), 0, 6);
    cfg->addWidget(p->spinUniverse, 0, 7);
    cfg->addWidget(new QLabel(tr("域数量:")), 0, 8);
    cfg->addWidget(p->spinUniverseCount, 0, 9);

    cfg->addWidget(new QLabel(tr("刷新率:")), 1, 0);
    cfg->addWidget(p->spinFrameRate, 1, 1);
    if (isSacn) {
        p->spinPriority = new QSpinBox;
        p->spinPriority->setRange(0, 200);
        p->spinPriority->setValue(100);
        cfg->addWidget(new QLabel(tr("优先级:")), 1, 2);
        cfg->addWidget(p->spinPriority, 1, 3);
        cfg->addWidget(new QLabel(tr("测试模式:")), 1, 4);
        cfg->addWidget(p->cmbMode, 1, 5);
    } else {
        cfg->addWidget(new QLabel(tr("测试模式:")), 1, 2);
        cfg->addWidget(p->cmbMode, 1, 3, 1, 3);
    }

    cfg->addWidget(new QLabel(tr("通道 / 电平 / 步进:")), 2, 0);
    auto *rowCtl = new QHBoxLayout;
    rowCtl->setContentsMargins(0, 0, 0, 0);
    rowCtl->addWidget(p->spinChannel); rowCtl->addWidget(p->spinLevel);
    rowCtl->addWidget(p->spinStepMs);  rowCtl->addStretch();
    cfg->addLayout(rowCtl, 2, 1, 1, 5);

    p->chkFeedOut = new QCheckBox(tr("发送数据 → 实时输出页"));
    p->chkFeedOut->setChecked(true);
    p->chkFeedIn = new QCheckBox(tr("接收数据 → 实时输入页"));
    p->chkFeedIn->setChecked(true);
    auto *rowFeed = new QHBoxLayout;
    rowFeed->setContentsMargins(0, 0, 0, 0);
    rowFeed->addWidget(p->chkFeedOut);
    rowFeed->addSpacing(24);
    rowFeed->addWidget(p->chkFeedIn);
    rowFeed->addStretch();
    cfg->addLayout(rowFeed, 3, 0, 1, 6);

    auto *rowBtns = new QHBoxLayout;
    rowBtns->setContentsMargins(0, 0, 0, 0);
    rowBtns->addWidget(p->btnTx);
    rowBtns->addWidget(p->btnRx);
    rowBtns->addWidget(p->btnLoop);
    rowBtns->addWidget(p->lblState);
    rowBtns->addStretch();
    cfg->addLayout(rowBtns, 4, 0, 1, 6);

    cfg->setColumnStretch(5, 1);
    cfg->setColumnStretch(7, 1);
    root->addWidget(createCard(tr("目标与发送参数"), cfgBody), 0);

    // ---- 测试结果 ----
    auto *statBody = new QWidget;
    auto *st = new QGridLayout(statBody);
    st->setContentsMargins(0, 0, 0, 0);
    st->setHorizontalSpacing(18);
    st->setVerticalSpacing(10);

    auto makeStat = [](const QString &title, QLabel **out, QGridLayout *lay, int row, int col) {
        auto *cap = new QLabel(title);
        cap->setStyleSheet("color:#8fb3d9; font-size:12px;");
        auto *val = new QLabel("--");
        val->setStyleSheet("color:#00d4ff; font-size:18px; font-weight:bold; font-family:Consolas;");
        auto *box = new QVBoxLayout;
        box->setContentsMargins(0, 0, 0, 0);
        box->setSpacing(2);
        box->addWidget(cap);
        box->addWidget(val);
        lay->addLayout(box, row, col);
        *out = val;
    };

    makeStat(tr("发送帧数"),       &p->lblTxFrames, st, 0, 0);
    makeStat(tr("接收帧数"),       &p->lblRxFrames, st, 0, 1);
    makeStat(tr("环回不一致字节"), &p->lblMismatch, st, 0, 2);
    makeStat(tr("实测帧间隔"),     &p->lblInterval, st, 1, 0);
    makeStat(tr("实测刷新率"),     &p->lblRate,     st, 1, 1);

    auto *verdictCap = new QLabel(tr("回环自动判定"));
    verdictCap->setStyleSheet("color:#8fb3d9; font-size:12px;");
    p->lblVerdict = new QLabel(tr("<span style='color:#8fb3d9'>未运行回环（发送与接收同时运行后自动判定）</span>"));
    p->lblVerdict->setWordWrap(true);
    p->lblVerdict->setTextInteractionFlags(Qt::TextSelectableByMouse);
    p->lblVerdict->setStyleSheet("font-size:13px;");
    st->addWidget(verdictCap, 2, 0, 1, 3);
    st->addWidget(p->lblVerdict, 3, 0, 1, 3);

    root->addWidget(createCard(tr("测试结果 (接收 / 时序)"), statBody), 0);
    root->addStretch();

    // ---- 定时任务与信号 (周期发送/统计刷新统一交给分组时间片调度器) ----
    p->txTaskId   = addStreamTask(page, [this, p]{ writeNetTestFrame(p); });
    p->statTaskId = addStatTask(page,   [this, p]{ updateNetTestStats(p); });

    connect(p->btnTx, &QPushButton::clicked, this, [this, p]{
        if (p->txSocket) stopNetTestTx(p);
        else startNetTestTx(p);
    });
    connect(p->btnRx, &QPushButton::clicked, this, [this, p]{
        if (p->rxTestMode) stopNetTestRx(p);
        else startNetTestRx(p);
    });
    connect(p->btnLoop, &QPushButton::clicked, this, [this, p]{
        if (p->txSocket || p->rxTestMode) {
            if (p->txSocket) stopNetTestTx(p);
            if (p->rxTestMode) stopNetTestRx(p);
            p->btnLoop->setText(tr("▶ 回环测试"));
            return;
        }
        const quint16 lp = quint16(p->spinListenPort->value());
        p->editTargetIp->setText("127.0.0.1");
        p->spinTargetPort->setValue(lp);
        startNetTestRx(p);
        if (!p->rxTestMode) return;
        startNetTestTx(p);
        if (!p->txSocket) { stopNetTestRx(p); return; }
        p->btnLoop->setText(tr("■ 停止回环"));
        appendLog(tr("%1 测试: 回环模式 — 发送 127.0.0.1:%2, 本地监听 %2")
                      .arg(netTestName(p->type)).arg(lp), "info");
    });

    // 自动化验证入口: ARTNET_UI_NETTEST_AUTOSTART=artnet|sacn|npu
    const QString token = isArtNet ? "artnet" : (isSacn ? "sacn" : "npu");
    const QString autoStart = qEnvironmentVariable("ARTNET_UI_NETTEST_AUTOSTART");
    if (autoStart == token)
        QTimer::singleShot(700, this, [this, p]{ startNetTestTx(p); });
    const QString autoRx = qEnvironmentVariable("ARTNET_UI_NETTEST_RXTEST");
    if (autoRx == token)
        QTimer::singleShot(800, this, [this, p]{ startNetTestRx(p); });
    if (qEnvironmentVariable("ARTNET_UI_NETTEST_LOOP") == token)
        QTimer::singleShot(900, this, [p]{ p->btnLoop->click(); });

    return page;
}

// ============================================================
// RDM (ArtRDM 0x6000) 请求 / 响应测试页
// ============================================================
static const uchar kRdmTestUid[6] = {0x4C, 0x41, 0x52, 0x4E, 0x00, 0x01}; // "LARN"+0001

// RDM 参数 ID (ANSI E1.20 设备 ID 段)
enum RdmPid : quint16 {
    kPidDiscUniqueBranch = 0x0001,   // 发现: 唯一分支
    kPidDeviceInfo       = 0x0060,   // 设备信息 (协议版本/子设备数/端口/footprint)
    kPidDmx512Address    = 0x0120,   // DMX512 起始地址 (GET/SET)
    kPidStatusMessages   = 0x0131,   // 当前故障/状态消息列表
};

// RDM Command Class
enum RdmCc : quint8 {
    kCcDiscovery = 0x10, kCcGet = 0x20, kCcSet = 0x30,
    kCcGetAck    = 0x21, kCcGetNak = 0x22,
    kCcSetAck    = 0x31, kCcSetNak = 0x32, kCcDiscResponse = 0x11,
};

static QByteArray buildArtRdmPacket(const QByteArray &rdmPayload) {
    QByteArray pkt;
    pkt.append("Art-Net", 8);
    pkt.append(char(0x00)); pkt.append(char(0x60)); // OpCode 0x6000 (Little Endian)
    pkt.append(char(0x00)); pkt.append(char(0x0E)); // ProtVer 14
    pkt.append(char(0x01));                          // RDM version
    pkt.append(rdmPayload);
    return pkt;
}

void ArtNetRecorderMainWindow::startRdmTestRx() {
    if (m_rdmListening) return;

    // 串口传输: "监听"即打开 RDM 串口 (读写模式, 半双工收发同口)
    if (m_cmbRdmTransport && m_cmbRdmTransport->currentIndex() == 1) {
        if (!rdmSerialOpen()) return;
        m_rdmListening = true;
        m_rdmRxCount = 0;
        m_rdmOtherCount = 0;
        m_rdmRespIntervalUs = 0;
        m_rdmLastPayload.clear();
        if (m_btnRdmListen) m_btnRdmListen->setText(tr("■ 关闭串口"));
        if (m_lblRdmState)
            m_lblRdmState->setText(tr("<span style='color:#00d4ff'>串口监听中 ← %1</span>")
                                       .arg(m_cmbRdmSerial->currentData().toString()));
        appendLog(tr("RDM 测试: 串口 %1 已打开 (250000 8N2, E1.20 半双工)")
                      .arg(m_cmbRdmSerial->currentData().toString()), "info");
        return;
    }

    m_rdmTestRxSock = new QUdpSocket(this);
    if (!m_rdmTestRxSock->bind(QHostAddress(QHostAddress::AnyIPv4), ArtNet::DEFAULT_PORT,
                               QUdpSocket::ShareAddress | QUdpSocket::ReuseAddressHint)) {
        appendLog(tr("RDM 测试: 绑定 UDP 6454 失败 (%1)").arg(m_rdmTestRxSock->errorString()), "error");
        delete m_rdmTestRxSock;
        m_rdmTestRxSock = nullptr;
        return;
    }
    connect(m_rdmTestRxSock, &QUdpSocket::readyRead, this, [this]{ onRdmTestRx(); });

    m_rdmListening = true;
    m_rdmRxCount = 0;
    m_rdmOtherCount = 0;
    m_rdmRespIntervalUs = 0;
    m_rdmLastPayload.clear();
    if (m_btnRdmListen) m_btnRdmListen->setText(tr("■ 停止监听"));
    if (m_lblRdmState)
        m_lblRdmState->setText(tr("<span style='color:#00d4ff'>监听中 ← UDP 6454</span>"));
    appendLog(tr("RDM 测试: 开始监听 ArtRDM (UDP 6454)"), "info");
}

void ArtNetRecorderMainWindow::stopRdmTestRx() {
    if (!m_rdmListening) return;
    // 串口应答器与主控端共用串口, 关串口前一并停止
    if (m_rdmRespActive && m_cmbRdmTransport && m_cmbRdmTransport->currentIndex() == 1)
        stopRdmResponder();
    if (m_rdmTestRxSock) {
        m_rdmTestRxSock->close();
        m_rdmTestRxSock->deleteLater();
        m_rdmTestRxSock = nullptr;
    }
    if (m_rdmSerialSender) {
        m_rdmSerialSender->close();
        m_rdmSerialSender->deleteLater();
        m_rdmSerialSender = nullptr;
        m_rdmRxAccum.clear();
    }
    m_rdmListening = false;
    const bool serial = m_cmbRdmTransport && m_cmbRdmTransport->currentIndex() == 1;
    if (m_btnRdmListen)
        m_btnRdmListen->setText(serial ? tr("▶ 打开串口") : tr("▶ 开始监听"));
    if (m_lblRdmState)
        m_lblRdmState->setText(tr("<span style='color:#8fb3d9'>已停止</span>"));
    appendLog(tr("RDM 测试: 停止监听 (共接收 %1 包)").arg(m_rdmRxCount), "info");
}

bool ArtNetRecorderMainWindow::ensureRdmTxSock() {
    if (m_rdmTestTxSock) return true;
    m_rdmTestTxSock = new QUdpSocket(this);
    if (!m_rdmTestTxSock->bind(QHostAddress(QHostAddress::AnyIPv4), 0, QUdpSocket::ShareAddress)) {
        appendLog(tr("RDM 测试: 发送 socket 绑定失败 (%1)").arg(m_rdmTestTxSock->errorString()), "error");
        delete m_rdmTestTxSock;
        m_rdmTestTxSock = nullptr;
        return false;
    }
    return true;
}

// 按 E1.20 帧格式构造 RDM 请求, 经 ArtRDM (UDP) 或 DMX512 串口发出
void ArtNetRecorderMainWindow::rdmSendRequest(quint64 destUid, quint8 cc, quint16 pid,
                                              const QByteArray &params) {
    const int pdl = int(params.size());

    // ---- 串口传输: E1.20 线上帧 (起始码 + 长度 + 头 + 数据 + 校验和) ----
    // 常规包: 0xCC, 长度=24+PDL, 线上共 23+PDL 字节; 发现请求: 起始码 0xFF, BREAK ≥176μs
    if (m_cmbRdmTransport && m_cmbRdmTransport->currentIndex() == 1) {
        if (!m_rdmSerialSender || !m_rdmSerialSender->isOpen()) {
            appendLog(tr("RDM 测试: 串口未打开, 请先点击「打开串口」"), "error");
            return;
        }
        const bool disc = (cc == kCcDiscovery);
        QByteArray w(23 + pdl, 0);
        w[0] = char(disc ? 0xFF : 0xCC);
        w[1] = char(24 + pdl);
        for (int i = 0; i < 6; ++i)                       // Dest UID (大端)
            w[2 + i] = char((destUid >> (40 - i * 8)) & 0xFF);
        for (int i = 0; i < 6; ++i)                       // Source UID = 本机控制器
            w[8 + i] = char(kRdmTestUid[i]);
        w[14] = 0; w[15] = 1;                             // Version Number = 0x0001
        w[16] = 0;                                        // Flags
        w[17] = char(cc);                                 // Command Class (E1.20-2018)
        w[18] = char(pid >> 8); w[19] = char(pid & 0xFF); // PID (大端)
        w[20] = char(pdl);                                // PDL
        if (pdl > 0)
            std::memcpy(w.data() + 21, params.constData(), pdl);
        quint16 sum = 0;                                  // 校验和: 起始码~数据末尾求和 (大端)
        for (int i = 0; i < 21 + pdl; ++i) sum = quint16(sum + uchar(w[i]));
        w[21 + pdl] = char(sum >> 8);
        w[22 + pdl] = char(sum & 0xFF);

        if (!m_rdmSerialSender->sendRdmFrame(w, disc ? 200 : 100)) {
            appendLog(tr("RDM 测试: 串口发送失败 (%1)")
                          .arg(m_rdmSerialSender->portName()), "error");
            return;
        }
        m_rdmTxCount++;
        m_rdmLastReqUs = QDateTime::currentMSecsSinceEpoch() * 1000;
        appendLog(tr("RDM 测试: 发送 cc=0x%1 pid=0x%2 pdl=%3 → 串口 %4")
                      .arg(cc, 2, 16, QChar('0')).arg(pid, 4, 16, QChar('0'))
                      .arg(pdl).arg(m_rdmSerialSender->portName()), "info");
        return;
    }

    // ---- ArtRDM (UDP) 传输 ----
    if (!ensureRdmTxSock()) return;
    const QHostAddress target(m_rdmTestIp->text().trimmed());
    if (target.isNull()) {
        appendLog(tr("RDM 测试: 目标 IP 无效"), "error");
        return;
    }
    QByteArray rdm(25 + pdl, 0);
    rdm[0] = char(0xCC);                            // Start code
    rdm[1] = char(0x01);                            // Sub start code
    const quint16 msgLen = quint16(21 + pdl);       // 长度字段之后的字节数 (大端)
    rdm[2] = char(msgLen >> 8);
    rdm[3] = char(msgLen & 0xFF);
    for (int i = 0; i < 6; ++i)                     // Dest UID (大端)
        rdm[4 + i] = char((destUid >> (40 - i * 8)) & 0xFF);
    for (int i = 0; i < 6; ++i)                     // Source UID = 本机控制器
        rdm[10 + i] = char(kRdmTestUid[i]);
    rdm[16] = char(++m_rdmTransaction);             // Transaction number
    rdm[17] = 0;                                    // Port ID
    rdm[18] = 0;                                    // Message count
    rdm[19] = 0; rdm[20] = 0;                       // Sub device (0 = 主设备)
    rdm[21] = char(cc);                             // Command class
    rdm[22] = char(pid >> 8);                       // PID (大端)
    rdm[23] = char(pid & 0xFF);
    rdm[24] = char(pdl);                            // PDL
    if (pdl > 0)
        std::memcpy(rdm.data() + 25, params.constData(), pdl);

    const QByteArray pkt = buildArtRdmPacket(rdm);
    const quint16 port = quint16(m_rdmTestPort->value());
    if (m_rdmTestTxSock->writeDatagram(pkt, target, port) <= 0) {
        appendLog(tr("RDM 测试: 发送失败 (%1)").arg(m_rdmTestTxSock->errorString()), "error");
        return;
    }
    m_rdmTxCount++;
    m_rdmLastReqUs = QDateTime::currentMSecsSinceEpoch() * 1000;
    appendLog(tr("RDM 测试: 发送 cc=0x%1 pid=0x%2 pdl=%3 → %4:%5")
                  .arg(cc, 2, 16, QChar('0')).arg(pid, 4, 16, QChar('0'))
                  .arg(pdl).arg(target.toString()).arg(port), "info");
}

void ArtNetRecorderMainWindow::sendRdmTestRequest(bool discovery) {
    if (discovery) {
        QByteArray params(12, 0);                   // lower=00.., upper=FF..
        for (int i = 0; i < 6; ++i) params[6 + i] = char(0xFF);
        rdmSendRequest(0xFFFFFFFFFFFFull, kCcDiscovery, kPidDiscUniqueBranch, params);
    } else {
        rdmSendRequest(0xFFFFFFFFFFFFull, kCcGet, kPidDeviceInfo);
    }
}

void ArtNetRecorderMainWindow::onRdmTestRx() {
    if (!m_rdmTestRxSock) return;
    while (m_rdmTestRxSock->hasPendingDatagrams()) {
        const qint64 sz = m_rdmTestRxSock->pendingDatagramSize();
        if (sz <= 0) break;
        QByteArray data;
        data.resize(int(sz));
        if (m_rdmTestRxSock->readDatagram(data.data(), data.size()) < 0) break;

        if (data.size() < 14) continue;
        if (std::memcmp(data.constData(), "Art-Net\0", 8) != 0) continue;
        const auto *d = reinterpret_cast<const uchar*>(data.constData());
        const quint16 op = quint16(d[8] | (d[9] << 8));
        if (op != 0x6000 && op != 0x6100) { m_rdmOtherCount++; continue; }

        int off = 13;                                  // ArtRDM: Id8+Op2+Ver2+RDMVer1 之后
        if (op == 0x6100) off += 2;                    // ArtRDMSub: 额外 2 字节 universe
        if (data.size() < off + 3) continue;
        const uchar sub = uchar(data[off + 1]);
        if (uchar(data[off]) != 0xCC || (sub != 0x01 && sub != 0x20)) continue;

        const int avail = data.size() - off;
        rdmProcessResponse(reinterpret_cast<const uchar*>(data.constData()) + off,
                           qMin(avail, 24 + 231));
    }
}

// 统一应答处理: r 为 ArtRDM 布局
// ([0]=0xCC [1]=sub [10..15]=来源 UID [21]=cc [22..23]=PID [24]=PDL [25..]=数据)
// UDP 路径直接切片传入; 串口路径先把 E1.20 线上帧归一化成该布局再传入
void ArtNetRecorderMainWindow::rdmProcessResponse(const uchar *r, int size) {
    const quint8 sub = r[1];
    m_rdmRxCount++;
    const qint64 nowUs = QDateTime::currentMSecsSinceEpoch() * 1000;
    if (m_rdmLastReqUs > 0) m_rdmRespIntervalUs = nowUs - m_rdmLastReqUs;
    m_rdmLastPayload = QByteArray(reinterpret_cast<const char*>(r), size);

    if (size >= 16 && m_lblRdmSrcUid)
        m_lblRdmSrcUid->setText(rdmUidStr(rdmParseUid(r + 10)));
    if (m_lblRdmHex)
        m_lblRdmHex->setText(m_rdmLastPayload.toHex(' ').toUpper());

    if (sub == 0x20) {
        // 发现响应: 记录命中 UID, 由发现状态机判定唯一/冲突
        if (m_rdmDiscRunning && size >= 16) {
            const quint64 uid = rdmParseUid(r + 10);
            if (!m_rdmDiscHits.contains(uid)) m_rdmDiscHits << uid;
        }
    } else if (size >= 25) {
        rdmHandleResponse(r, size);
    }
}

// 串口 RDM 接收: UART 只见字节流, 按起始码组帧
//   0xCC 常规应答: 线上总长 = 长度字节 - 1 (= 23 + PDL)
//   0xFF 发现应答: 固定 16 字节 (FF 18 + 12 掩码位 + 2 校验和)
// 校验和验证 + 过滤本机回显后, 归一化为 ArtRDM 布局交给 rdmProcessResponse
void ArtNetRecorderMainWindow::onRdmSerialRx() {
    if (!m_rdmSerialSender) return;
    m_rdmRxAccum.append(m_rdmSerialSender->readAvailable());

    auto *buf = reinterpret_cast<uchar*>(m_rdmRxAccum.data());
    const int n = m_rdmRxAccum.size();
    int pos = 0;
    while (pos < n) {
        while (pos < n && buf[pos] != 0xCC && buf[pos] != 0xFF) ++pos;   // 找起始码
        if (pos >= n) break;
        const quint64 ctrlUid = rdmParseUid(kRdmTestUid);

        if (buf[pos] == 0xCC) {
            if (n - pos < 2) break;                        // 等长度字节
            const int total = int(buf[pos + 1]) - 1;       // 线上总字节数
            if (total < 23 || total > 255) { ++pos; continue; }    // 假同步: 跳 1 字节重找
            if (n - pos < total) break;                    // 等齐整包
            const uchar *p = buf + pos;
            quint16 sum = 0;
            for (int i = 0; i < total - 2; ++i) sum = quint16(sum + p[i]);
            const quint16 rxSum = quint16((p[total - 2] << 8) | p[total - 1]);
            if (sum != rxSum) {
                m_rdmOtherCount++;                         // 校验失败, 丢弃
            } else {
                const int pdl = qMin(int(p[20]), total - 21);
                QByteArray norm(25 + pdl, 0);
                norm[0] = char(0xCC); norm[1] = char(0x01);
                norm[2] = char((21 + pdl) >> 8); norm[3] = char((21 + pdl) & 0xFF);
                std::memcpy(norm.data() + 4, p + 2, 12);   // Dest + Source UID
                norm[21] = char(p[17]);                    // Command Class
                norm[22] = char(p[18]); norm[23] = char(p[19]);   // PID
                norm[24] = char(pdl);
                if (pdl > 0) std::memcpy(norm.data() + 25, p + 21, pdl);
                const uchar *nr = reinterpret_cast<const uchar*>(norm.constData());
                // 应答器启用: 发给本模拟灯具的请求 → 自动应答; 否则按主控端应答处理
                if (!(m_rdmRespActive && rdmHandleRequest(nr, norm.size(), true, QHostAddress()))
                    && rdmParseUid(p + 8) != ctrlUid)      // 过滤本机 TX 回显
                    rdmProcessResponse(nr, norm.size());
            }
            pos += total;
        } else {   // 0xFF 发现帧
            // 应答器启用: 优先按 35 字节发现请求解析 (FF 18 + 头 + 12 边界 + 校验和)
            if (m_rdmRespActive && n - pos >= 35) {
                const uchar *p = buf + pos;
                quint16 sum = 0;
                for (int i = 0; i < 33; ++i) sum = quint16(sum + p[i]);
                const quint16 rxSum = quint16((p[33] << 8) | p[34]);
                if (p[1] == 0x18 && p[17] == kCcDiscovery && p[18] == 0x00
                    && (p[19] == 0x01 || p[19] == 0x02) && p[20] == 0x0C && sum == rxSum) {
                    QByteArray norm(37, 0);
                    norm[0] = char(0xCC); norm[1] = char(0x01);
                    std::memcpy(norm.data() + 4, p + 2, 12);   // Dest + Source UID
                    norm[21] = char(p[17]);
                    norm[22] = char(p[18]); norm[23] = char(p[19]);
                    norm[24] = char(0x0C);
                    std::memcpy(norm.data() + 25, p + 21, 12); // lower/upper 边界
                    rdmHandleRequest(reinterpret_cast<const uchar*>(norm.constData()),
                                     norm.size(), true, QHostAddress());
                    pos += 35;
                    continue;
                }
            }
            if (n - pos < 16) break;                        // 等齐发现应答
            const uchar *p = buf + pos;
            quint16 sum = 0;
            for (int i = 0; i < 14; ++i) sum = quint16(sum + p[i]);
            const quint16 rxSum = quint16((p[14] << 8) | p[15]);
            if (sum != rxSum) {
                m_rdmOtherCount++;
            } else {
                // 去奇偶掩码还原 UID: 12 字节 × 7 数据位 (高位在前), 最高 48 位即 UID
                quint64 stream = 0;
                for (int k = 0; k < 12; ++k)
                    stream = (stream << 7) | ((p[2 + k] >> 1) & 0x7F);
                const quint64 uid = stream >> 36;
                if (uid != ctrlUid) {
                    QByteArray norm(25, 0);
                    norm[0] = char(0xCC); norm[1] = char(0x20);
                    for (int i = 0; i < 6; ++i)
                        norm[10 + i] = char((uid >> (40 - i * 8)) & 0xFF);
                    rdmProcessResponse(reinterpret_cast<const uchar*>(norm.constData()),
                                       norm.size());
                }
            }
            pos += 16;
        }
    }
    m_rdmRxAccum.remove(0, pos);
}

// 打开 RDM 串口 (读写模式); 已打开且端口相同则直接复用
bool ArtNetRecorderMainWindow::rdmSerialOpen() {
    const QString port = m_cmbRdmSerial ? m_cmbRdmSerial->currentData().toString() : QString();
    if (port.isEmpty()) {
        appendLog(tr("RDM 测试: 未选择串口"), "error");
        return false;
    }
    if (m_rdmSerialSender && m_rdmSerialSender->isOpen()
        && m_rdmSerialSender->portName() == port)
        return true;
    if (m_rdmSerialSender) {
        m_rdmSerialSender->close();
        m_rdmSerialSender->deleteLater();
        m_rdmSerialSender = nullptr;
    }
    m_rdmSerialSender = new Dmx512Sender(this);
    if (!m_rdmSerialSender->openRdm(port)) {
        appendLog(tr("RDM 测试: 打开串口 %1 失败").arg(port), "error");
        m_rdmSerialSender->deleteLater();
        m_rdmSerialSender = nullptr;
        return false;
    }
    connect(m_rdmSerialSender, &Dmx512Sender::rdmDataReady,
            this, [this]{ onRdmSerialRx(); });
    m_rdmRxAccum.clear();
    return true;
}

void ArtNetRecorderMainWindow::refreshRdmSerialPorts() {
    if (!m_cmbRdmSerial) return;
    const QString keep = m_cmbRdmSerial->currentData().toString();
    m_cmbRdmSerial->clear();
    const auto ports = QSerialPortInfo::availablePorts();
    for (const QSerialPortInfo &pi : ports)
        m_cmbRdmSerial->addItem(pi.portName() + (pi.description().isEmpty()
                                                     ? QString()
                                                     : "  (" + pi.description() + ")"),
                                pi.portName());
    if (m_cmbRdmSerial->count() == 0)
        m_cmbRdmSerial->addItem(tr("(无可用串口)"), QString());
    const int idx = m_cmbRdmSerial->findData(keep);
    if (idx >= 0) m_cmbRdmSerial->setCurrentIndex(idx);
}

// ============================================================
// RDM 接收测试: 模拟灯具应答器 (被动接收控制器请求并自动应答)
//   支持请求: DISC_UNIQUE_BRANCH/DISC_MUTE, GET/SET DMX512_ADDRESS,
//   GET DEVICE_INFO, GET STATUS_MESSAGES; 其余 GET/SET 回 NACK
// ============================================================
quint64 ArtNetRecorderMainWindow::rdmFixtureUid() const {
    QString s = m_editRdmFixUid ? m_editRdmFixUid->text() : QString();
    s.remove(QLatin1Char(':')).remove(QLatin1Char(' ')).remove(QLatin1Char('-'));
    bool ok = false;
    const quint64 v = s.toULongLong(&ok, 16);
    return ok ? (v & 0xFFFFFFFFFFFFull) : 0x475301000001ull;
}

// UID → 发现应答 12 字节掩码: 84bit 流 (48bit UID 高位在前 + 36bit 交替填充),
// 每字节 7 数据位 + 低 1 位偶校验
void ArtNetRecorderMainWindow::rdmMaskedUid(quint64 uid, uchar *out12) {
    const quint64 stream = (uid << 36) | 0x55555555ull;
    for (int k = 0; k < 12; ++k) {
        const uchar bits = uchar((stream >> (83 - 7 * k)) & 0x7F);
        int p = 0;
        for (int b = 0; b < 7; ++b) p += (bits >> b) & 1;
        out12[k] = uchar((bits << 1) | (p & 1));
    }
}

// E1.20 线上帧: 起始码 + 长度(24+PDL) + 头 + 数据 + 校验和 (大端)
QByteArray ArtNetRecorderMainWindow::rdmWireFrame(quint8 startCode, quint64 destUid, quint64 srcUid,
                                                 quint8 cc, quint16 pid, const QByteArray &params) {
    const int pdl = params.size();
    QByteArray w(23 + pdl, 0);
    w[0] = char(startCode);
    w[1] = char(24 + pdl);
    for (int i = 0; i < 6; ++i) w[2 + i] = char((destUid >> (40 - i * 8)) & 0xFF);
    for (int i = 0; i < 6; ++i) w[8 + i] = char((srcUid >> (40 - i * 8)) & 0xFF);
    w[14] = 0; w[15] = 1;                             // Version Number = 0x0001
    w[16] = 0;                                        // Flags
    w[17] = char(cc);                                 // Command Class
    w[18] = char(pid >> 8); w[19] = char(pid & 0xFF);
    w[20] = char(pdl);
    if (pdl > 0) std::memcpy(w.data() + 21, params.constData(), pdl);
    quint16 sum = 0;
    for (int i = 0; i < 21 + pdl; ++i) sum = quint16(sum + uchar(w[i]));
    w[21 + pdl] = char(sum >> 8);
    w[22 + pdl] = char(sum & 0xFF);
    return w;
}

// 构造 ArtRDM 布局应答 (来源 UID = 模拟灯具)
QByteArray ArtNetRecorderMainWindow::rdmFixtureResponse(quint8 cc, quint16 pid,
                                                        const QByteArray &params,
                                                        quint64 destUid, quint8 txn, quint8 sub) {
    const quint64 src = rdmFixtureUid();
    const int pdl = params.size();
    QByteArray r(25 + pdl, 0);
    r[0] = char(0xCC); r[1] = char(sub);
    r[2] = char((21 + pdl) >> 8); r[3] = char((21 + pdl) & 0xFF);
    for (int i = 0; i < 6; ++i) {
        r[4 + i]  = char((destUid >> (40 - i * 8)) & 0xFF);
        r[10 + i] = char((src >> (40 - i * 8)) & 0xFF);
    }
    r[16] = char(txn);
    r[21] = char(cc);
    r[22] = char(pid >> 8); r[23] = char(pid & 0xFF);
    r[24] = char(pdl);
    if (pdl > 0) std::memcpy(r.data() + 25, params.constData(), pdl);
    return r;
}

// 解析请求并自动应答 (r 为 ArtRDM 布局); 返回 true 表示该帧是发给本模拟灯具的请求
bool ArtNetRecorderMainWindow::rdmHandleRequest(const uchar *r, int size, bool viaSerial,
                                                const QHostAddress &peer) {
    if (size < 25) return false;
    const quint64 dest = rdmParseUid(r + 4);
    const quint64 src  = rdmParseUid(r + 10);
    const quint8  txn  = r[16];
    const quint8  cc   = r[21];
    const quint16 pid  = quint16((r[22] << 8) | r[23]);
    const int     pdl  = qMin(int(r[24]), size - 25);
    if (cc != kCcGet && cc != kCcSet && cc != kCcDiscovery) return false;   // 应答帧不处理
    const quint64 fixUid = rdmFixtureUid();
    if (dest != fixUid && dest != 0xFFFFFFFFFFFFull) return false;          // 非发给本灯具

    m_rdmReqCount++;
    QString desc;
    QByteArray rp;
    quint8 rcc = kCcGetAck;
    quint8 rsub = 0x01;
    bool discResp = false;
    if (cc == kCcDiscovery && pid == kPidDiscUniqueBranch) {
        if (pdl >= 12) {
            const quint64 lo = rdmParseUid(r + 25), hi = rdmParseUid(r + 31);
            if (fixUid < lo || fixUid > hi) {
                desc = tr("发现 UNIQUE_BRANCH: 不在 [%1, %2] 区间, 不应答")
                           .arg(rdmUidStr(lo), rdmUidStr(hi));
                if (m_lblRdmReqCount) m_lblRdmReqCount->setText(QString::number(m_rdmReqCount));
                if (m_lblRdmReqInfo) m_lblRdmReqInfo->setText(desc);
                return true;
            }
        }
        discResp = true; rsub = 0x20; rcc = kCcDiscResponse;
        desc = tr("发现 UNIQUE_BRANCH: 命中, 应答掩码 UID");
    } else if (cc == kCcDiscovery && pid == 0x0002) {
        rcc = kCcDiscResponse;
        desc = tr("发现 MUTE: 应答");
    } else if (cc == kCcGet && pid == kPidDmx512Address) {
        const quint16 a = quint16(m_spinRdmFixAddr->value());
        rp = QByteArray(2, 0);
        rp[0] = char(a >> 8); rp[1] = char(a & 0xFF);
        desc = tr("GET 地址 → %1").arg(a);
    } else if (cc == kCcSet && pid == kPidDmx512Address) {
        rcc = kCcSetAck;
        if (pdl >= 2) {
            const quint16 a = quint16((uchar(r[25]) << 8) | uchar(r[26]));
            m_spinRdmFixAddr->setValue(a);
            desc = tr("SET 地址 → %1 (已生效)").arg(a);
        } else {
            rcc = kCcSetNak;
            desc = tr("SET 地址: 参数长度不足, NACK");
        }
    } else if (cc == kCcGet && pid == kPidDeviceInfo) {
        rp = QByteArray::fromHex("0102000001001000");   // 主1.2 / 0子设备 / 1端口 / footprint 16
        desc = tr("GET DEVICE_INFO: 应答固件 1.2");
    } else if (cc == kCcGet && pid == kPidStatusMessages) {
        desc = tr("GET STATUS_MESSAGES: 应答无故障");
    } else if (cc == kCcGet) {
        rcc = kCcGetNak;
        desc = tr("GET pid=0x%1: 不支持, NACK").arg(pid, 4, 16, QChar('0')).toUpper();
    } else {
        rcc = kCcSetNak;
        desc = tr("SET pid=0x%1: 不支持, NACK").arg(pid, 4, 16, QChar('0')).toUpper();
    }

    if (m_lblRdmReqCount) m_lblRdmReqCount->setText(QString::number(m_rdmReqCount));
    if (m_lblRdmReqInfo)  m_lblRdmReqInfo->setText(desc);
    if (m_lblRdmReqHex)
        m_lblRdmReqHex->setText(QByteArray(reinterpret_cast<const char*>(r), size)
                                    .toHex(' ').toUpper());

    bool sent = false;
    if (viaSerial) {
        if (m_rdmSerialSender && m_rdmSerialSender->isOpen()) {
            QByteArray w;
            if (discResp) {
                w = QByteArray(16, 0);
                w[0] = char(0xFF); w[1] = char(0x18);
                rdmMaskedUid(fixUid, reinterpret_cast<uchar*>(w.data()) + 2);
                quint16 sum = 0;
                for (int i = 0; i < 14; ++i) sum = quint16(sum + uchar(w[i]));
                w[14] = char(sum >> 8); w[15] = char(sum & 0xFF);
                sent = m_rdmSerialSender->sendRdmFrame(w, 200);
            } else {
                sent = m_rdmSerialSender->sendRdmFrame(
                    rdmWireFrame(0xCC, src, fixUid, rcc, pid, rp), 100);
            }
        }
    } else if (m_rdmReqSock) {
        const QByteArray payload = rdmFixtureResponse(
            rcc, pid, discResp ? QByteArray() : rp, src, txn, rsub);
        sent = m_rdmReqSock->writeDatagram(buildArtRdmPacket(payload),
                                          peer, quint16(ArtNet::DEFAULT_PORT)) > 0;
    }
    if (sent) {
        m_rdmRespSent++;
        if (m_lblRdmRespSent) m_lblRdmRespSent->setText(QString::number(m_rdmRespSent));
    }
    return true;
}

void ArtNetRecorderMainWindow::onRdmReqRx() {
    if (!m_rdmReqSock) return;
    while (m_rdmReqSock->hasPendingDatagrams()) {
        const QNetworkDatagram dg = m_rdmReqSock->receiveDatagram();
        const QByteArray data = dg.data();
        if (data.size() < 16 || data.left(8) != QByteArray("Art-Net", 8)) continue;
        const quint16 op = quint16(uchar(data[8]) | (uchar(data[9]) << 8));
        if (op != 0x6000 && op != 0x6100) continue;
        int off = 13;
        if (op == 0x6100) off += 2;
        if (data.size() < off + 3) continue;
        if (uchar(data[off]) != 0xCC) continue;
        const uchar sub = uchar(data[off + 1]);
        if (sub != 0x01 && sub != 0x20) continue;
        rdmHandleRequest(reinterpret_cast<const uchar*>(data.constData()) + off,
                         data.size() - off, false, dg.senderAddress());
    }
}

void ArtNetRecorderMainWindow::startRdmResponder() {
    if (m_rdmRespActive) return;
    const bool serial = m_cmbRdmTransport && m_cmbRdmTransport->currentIndex() == 1;
    if (serial) {
        // 串口应答器与主控端共用同一读写串口 (半双工同线)
        if (!rdmSerialOpen()) return;
        m_rdmRespActive = true;
        m_rdmReqCount = m_rdmRespSent = 0;
        if (m_btnRdmResp) m_btnRdmResp->setText(tr("■ 停止应答"));
        if (m_lblRdmRespState)
            m_lblRdmRespState->setText(tr("<span style='color:#00d4ff'>应答中 ← 串口 %1</span>")
                                           .arg(m_rdmSerialSender->portName()));
        appendLog(tr("RDM 接收测试: 模拟灯具 %1 在串口 %2 应答")
                      .arg(rdmUidStr(rdmFixtureUid()), m_rdmSerialSender->portName()), "info");
        return;
    }
    m_rdmReqSock = new QUdpSocket(this);
    const quint16 port = quint16(m_spinRdmRespPort->value());
    if (!m_rdmReqSock->bind(QHostAddress(QHostAddress::AnyIPv4), port,
                            QUdpSocket::ShareAddress | QUdpSocket::ReuseAddressHint)) {
        appendLog(tr("RDM 接收测试: 绑定 UDP %1 失败 (%2)")
                      .arg(port).arg(m_rdmReqSock->errorString()), "error");
        m_rdmReqSock->deleteLater();
        m_rdmReqSock = nullptr;
        return;
    }
    connect(m_rdmReqSock, &QUdpSocket::readyRead, this, [this]{ onRdmReqRx(); });
    m_rdmRespActive = true;
    m_rdmReqCount = m_rdmRespSent = 0;
    if (m_btnRdmResp) m_btnRdmResp->setText(tr("■ 停止应答"));
    if (m_lblRdmRespState)
        m_lblRdmRespState->setText(tr("<span style='color:#00d4ff'>应答中 ← UDP %1</span>").arg(port));
    appendLog(tr("RDM 接收测试: 模拟灯具 %1 监听 UDP %2, 应答发回请求方 6454")
                  .arg(rdmUidStr(rdmFixtureUid())).arg(port), "info");
}

void ArtNetRecorderMainWindow::stopRdmResponder() {
    if (!m_rdmRespActive) return;
    if (m_rdmReqSock) {
        m_rdmReqSock->close();
        m_rdmReqSock->deleteLater();
        m_rdmReqSock = nullptr;
    }
    m_rdmRespActive = false;
    if (m_btnRdmResp) m_btnRdmResp->setText(tr("▶ 开始应答"));
    if (m_lblRdmRespState)
        m_lblRdmRespState->setText(tr("<span style='color:#8fb3d9'>已停止 (请求 %1 / 应答 %2)</span>")
                                       .arg(m_rdmReqCount).arg(m_rdmRespSent));
    appendLog(tr("RDM 接收测试: 停止应答 (请求 %1 / 应答 %2)")
                  .arg(m_rdmReqCount).arg(m_rdmRespSent), "info");
}

void ArtNetRecorderMainWindow::updateRdmTestStats() {
    if (m_lblRdmTxCount) m_lblRdmTxCount->setText(QString::number(m_rdmTxCount));
    if (m_lblRdmRxCount) m_lblRdmRxCount->setText(QString::number(m_rdmRxCount));
    if (m_lblRdmInterval)
        m_lblRdmInterval->setText(m_rdmRespIntervalUs > 0
                                      ? QString("%1 ms").arg(m_rdmRespIntervalUs / 1000.0, 0, 'f', 1)
                                      : QString("-- ms"));
}

QWidget *ArtNetRecorderMainWindow::buildPageRdmTest() {
    auto *page = new QWidget();
    auto *root = new QVBoxLayout(page);
    root->setContentsMargins(0, 0, 0, 0);
    root->setSpacing(10);

    auto *hint = new QLabel(tr("RDM 测试 — 支持两种传输：ArtRDM (OpCode 0x6000, UDP 6454, 经网关) 与 "
                               "DMX512 串口 (USB-DMX/RS-485 直连灯具线, E1.20 线上格式, 同一串口半双工"
                               "发请求收应答; 常规包起始码 0xCC, 发现请求/应答 0xFF)。发送发现 / 设备信息 / "
                               "地址设置 / 故障查询请求并接收应答。「发现灯具」用 DISC_UNIQUE_BRANCH 二分搜索"
                               "统计数量与种类 (厂商 ID/协议版本)，随后自动 GET DMX512_ADDRESS (0x0120) "
                               "与 STATUS_MESSAGES (0x0131)；可单选/全选灯具修改地址码与查询故障。"
                               "接收测试: 可启动模拟灯具应答器, 被动接收外部控制器的 RDM 请求"
                               " (发现/地址读写/设备信息/故障) 并自动应答, 无真实设备也能完整回环验证。"
                               "没有真实 RDM 设备时主控端只会增加发送请求数。"));
    hint->setWordWrap(true);
    hint->setStyleSheet("color:#8fb3d9; font-size:12px;");
    root->addWidget(hint);

    // ---- 目标与操作 ----
    auto *cfgBody = new QWidget;
    auto *cfg = new QGridLayout(cfgBody);
    cfg->setContentsMargins(0, 0, 0, 0);
    cfg->setHorizontalSpacing(12);
    cfg->setVerticalSpacing(8);

    m_rdmTestIp = new QLineEdit("127.0.0.1");
    m_rdmTestIp->setMinimumWidth(150);
    m_rdmTestPort = new QSpinBox;
    m_rdmTestPort->setRange(1, 65535);
    m_rdmTestPort->setValue(ArtNet::DEFAULT_PORT);

    m_btnRdmListen = new QPushButton(tr("▶ 开始监听"));
    m_btnRdmListen->setProperty("action", "tool");
    m_btnRdmDisc = new QPushButton(tr("🔨 发送 DISC_UNIQUE_BRANCH"));
    m_btnRdmDisc->setProperty("action", "icon");
    m_btnRdmGetInfo = new QPushButton(tr("🔨 发送 GET DEVICE_INFO"));
    m_btnRdmGetInfo->setProperty("action", "icon");
    m_lblRdmState = new QLabel(tr("<span style='color:#8fb3d9'>已停止</span>"));

    cfg->addWidget(new QLabel(tr("网关 IP:")), 0, 0);
    cfg->addWidget(m_rdmTestIp, 0, 1);
    cfg->addWidget(new QLabel(tr("端口:")), 0, 2);
    cfg->addWidget(m_rdmTestPort, 0, 3);
    cfg->setColumnStretch(4, 1);

    // 传输方式: ArtRDM 网口 / DMX512 串口 (E1.20 线上格式, 半双工)
    auto *rowTx = new QHBoxLayout;
    rowTx->setContentsMargins(0, 0, 0, 0);
    m_cmbRdmTransport = new QComboBox;
    m_cmbRdmTransport->addItem(tr("ArtRDM (UDP 网口)"));
    m_cmbRdmTransport->addItem(tr("DMX512 (串口)"));
    m_cmbRdmTransport->setMinimumWidth(150);
    m_cmbRdmTransport->setToolTip(tr("ArtRDM: 经 Art-Net RDM 网关 (UDP 6454)<br>"
                                     "DMX512 串口: USB-DMX/RS-485 直连灯具线, 同一串口发请求收应答<br>"
                                     "(需适配器支持收发, 如 FT232 半双工方案)"));
    m_cmbRdmSerial = new QComboBox;
    m_cmbRdmSerial->setMinimumWidth(170);
    m_cmbRdmSerial->setEnabled(false);
    m_btnRdmSerialRefresh = new QPushButton(tr("刷新端口"));
    m_btnRdmSerialRefresh->setProperty("action", "tool");
    m_btnRdmSerialRefresh->setEnabled(false);
    rowTx->addWidget(new QLabel(tr("传输方式:")));
    rowTx->addWidget(m_cmbRdmTransport);
    rowTx->addSpacing(12);
    rowTx->addWidget(new QLabel(tr("串口:")));
    rowTx->addWidget(m_cmbRdmSerial);
    rowTx->addSpacing(8);
    rowTx->addWidget(m_btnRdmSerialRefresh);
    rowTx->addStretch();
    cfg->addLayout(rowTx, 1, 0, 1, 5);

    auto *rowBtns = new QHBoxLayout;
    rowBtns->setContentsMargins(0, 0, 0, 0);
    rowBtns->addWidget(m_btnRdmListen);
    rowBtns->addWidget(m_btnRdmDisc);
    rowBtns->addWidget(m_btnRdmGetInfo);
    rowBtns->addWidget(m_lblRdmState);
    rowBtns->addStretch();
    cfg->addLayout(rowBtns, 2, 0, 1, 5);
    root->addWidget(createCard(tr("目标与操作"), cfgBody), 0);

    // ---- 接收测试 (模拟灯具应答器) ----
    auto *respBody = new QWidget;
    auto *resp = new QGridLayout(respBody);
    resp->setContentsMargins(12, 8, 12, 10);
    resp->setHorizontalSpacing(10);
    resp->setVerticalSpacing(6);
    m_btnRdmResp = new QPushButton(tr("▶ 开始应答"));
    m_btnRdmResp->setProperty("action", "icon");
    m_lblRdmRespState = new QLabel(tr("<span style='color:#8fb3d9'>已停止</span>"));
    m_spinRdmRespPort = new QSpinBox;
    m_spinRdmRespPort->setRange(1, 65535);
    m_spinRdmRespPort->setValue(ArtNet::DEFAULT_PORT);
    m_spinRdmRespPort->setToolTip(tr("应答器监听端口 (真实灯具默认监听 6454).<br>"
                                     "应用内回环: 设为 6455 并把主控端「端口」也改为 6455,<br>"
                                     "应答自动发回请求方 6454, 由主控端监听接收."));
    m_editRdmFixUid = new QLineEdit(QStringLiteral("4753:01000001"));
    m_editRdmFixUid->setToolTip(tr("模拟灯具 UID (十六进制 48bit, 厂商ID:设备编号, 冒号/空格可选)"));
    m_spinRdmFixAddr = new QSpinBox;
    m_spinRdmFixAddr->setRange(1, 512);
    m_spinRdmFixAddr->setValue(1);
    m_spinRdmFixAddr->setToolTip(tr("GET 地址应答值; 收到 SET 地址请求时自动更新"));
    m_lblRdmReqCount = new QLabel(QStringLiteral("0"));
    m_lblRdmRespSent = new QLabel(QStringLiteral("0"));
    m_lblRdmReqInfo = new QLabel(tr("—"));
    m_lblRdmReqInfo->setStyleSheet("color:#8fb3d9; font-size:12px;");
    m_lblRdmReqHex = new QLabel(tr("—"));
    m_lblRdmReqHex->setTextInteractionFlags(Qt::TextSelectableByMouse);
    m_lblRdmReqHex->setStyleSheet("font-family:Consolas,monospace; font-size:11px; color:#9fd89f;");
    resp->addWidget(new QLabel(tr("监听端口:")), 0, 0);
    resp->addWidget(m_spinRdmRespPort, 0, 1);
    resp->addWidget(new QLabel(tr("灯具 UID:")), 0, 2);
    resp->addWidget(m_editRdmFixUid, 0, 3);
    resp->addWidget(new QLabel(tr("DMX 地址:")), 0, 4);
    resp->addWidget(m_spinRdmFixAddr, 0, 5);
    auto *rowResp = new QHBoxLayout;
    rowResp->setContentsMargins(0, 0, 0, 0);
    rowResp->addWidget(m_btnRdmResp);
    rowResp->addWidget(m_lblRdmRespState);
    rowResp->addStretch();
    resp->addLayout(rowResp, 1, 0, 1, 6);
    resp->addWidget(new QLabel(tr("收到请求:")), 2, 0);
    resp->addWidget(m_lblRdmReqCount, 2, 1);
    resp->addWidget(new QLabel(tr("自动应答:")), 2, 2);
    resp->addWidget(m_lblRdmRespSent, 2, 3);
    resp->addWidget(m_lblRdmReqInfo, 3, 0, 1, 6);
    resp->addWidget(m_lblRdmReqHex, 4, 0, 1, 6);
    resp->setColumnStretch(5, 1);
    root->addWidget(createCard(tr("接收测试 (模拟灯具应答器)"), respBody), 0);

    // ---- 测试结果 ----
    auto *statBody = new QWidget;
    auto *st = new QGridLayout(statBody);
    st->setContentsMargins(0, 0, 0, 0);
    st->setHorizontalSpacing(18);
    st->setVerticalSpacing(10);

    auto makeStat = [](const QString &title, QLabel **out, QGridLayout *lay, int row, int col) {
        auto *cap = new QLabel(title);
        cap->setStyleSheet("color:#8fb3d9; font-size:12px;");
        auto *val = new QLabel("--");
        val->setStyleSheet("color:#00d4ff; font-size:18px; font-weight:bold; font-family:Consolas;");
        auto *box = new QVBoxLayout;
        box->setContentsMargins(0, 0, 0, 0);
        box->setSpacing(2);
        box->addWidget(cap);
        box->addWidget(val);
        lay->addLayout(box, row, col);
        *out = val;
    };

    makeStat(tr("发送请求数"),  &m_lblRdmTxCount, st, 0, 0);
    makeStat(tr("接收 RDM 包"), &m_lblRdmRxCount, st, 0, 1);
    makeStat(tr("响应间隔"),    &m_lblRdmInterval, st, 0, 2);
    makeStat(tr("来源 UID"),    &m_lblRdmSrcUid, st, 0, 3);
    st->setColumnStretch(4, 1);

    auto *hexCap = new QLabel(tr("最近 RDM 负载 (HEX)"));
    hexCap->setStyleSheet("color:#8fb3d9; font-size:12px;");
    m_lblRdmHex = new QLabel("--");
    m_lblRdmHex->setWordWrap(true);
    m_lblRdmHex->setTextInteractionFlags(Qt::TextSelectableByMouse);
    m_lblRdmHex->setStyleSheet("color:#7df0ff; font-size:12px; font-family:Consolas;");
    st->addWidget(hexCap, 1, 0, 1, 5);
    st->addWidget(m_lblRdmHex, 2, 0, 1, 5);

    root->addWidget(createCard(tr("测试结果 (请求 / 应答)"), statBody), 0);

    // ---- 灯具发现列表 ----
    auto *devBody = new QWidget;
    auto *dv = new QVBoxLayout(devBody);
    dv->setContentsMargins(0, 0, 0, 0);
    dv->setSpacing(8);

    auto *rowScan = new QHBoxLayout;
    rowScan->setContentsMargins(0, 0, 0, 0);
    m_btnRdmScan = new QPushButton(tr("🔍 发现灯具 (DISC 二分搜索)"));
    m_btnRdmScan->setProperty("action", "icon");
    m_btnRdmScan->setToolTip(tr("通过 DISC_UNIQUE_BRANCH 二分搜索 UID 全空间, 统计在线 RDM 灯具数量;\n"
                                "发现后自动逐台 GET DMX512_ADDRESS / STATUS_MESSAGES / DEVICE_INFO."));
    auto *capDev = new QLabel(tr("已发现灯具:"));
    capDev->setStyleSheet("color:#8fb3d9; font-size:12px;");
    m_lblRdmDevCount = new QLabel("0");
    m_lblRdmDevCount->setStyleSheet("color:#00d4ff; font-size:16px; font-weight:bold; font-family:Consolas;");
    rowScan->addWidget(m_btnRdmScan);
    rowScan->addSpacing(16);
    rowScan->addWidget(capDev);
    rowScan->addWidget(m_lblRdmDevCount);
    rowScan->addStretch();
    dv->addLayout(rowScan);

    m_tblRdmDevices = new QTableWidget(0, 5);
    m_tblRdmDevices->setHorizontalHeaderLabels(
        { tr("UID"), tr("厂商 ID"), tr("协议版本/子设备"), tr("DMX 地址"), tr("故障状态") });
    m_tblRdmDevices->verticalHeader()->setVisible(false);
    m_tblRdmDevices->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_tblRdmDevices->setSelectionMode(QAbstractItemView::SingleSelection);
    m_tblRdmDevices->horizontalHeader()->setStretchLastSection(true);
    m_tblRdmDevices->setColumnWidth(0, 150);
    m_tblRdmDevices->setColumnWidth(1, 90);
    m_tblRdmDevices->setColumnWidth(2, 150);
    m_tblRdmDevices->setColumnWidth(3, 90);
    m_tblRdmDevices->setMinimumHeight(160);
    m_tblRdmDevices->setMaximumHeight(240);
    dv->addWidget(m_tblRdmDevices);
    root->addWidget(createCard(tr("灯具发现 (数量 / 种类)"), devBody), 0);

    // ---- 地址修改 / 故障查询 ----
    auto *opBody = new QWidget;
    auto *op = new QGridLayout(opBody);
    op->setContentsMargins(0, 0, 0, 0);
    op->setHorizontalSpacing(12);
    op->setVerticalSpacing(8);

    m_cmbRdmUid = new QComboBox;
    m_cmbRdmUid->setMinimumWidth(170);
    m_cmbRdmUid->setToolTip(tr("选择已发现的灯具 UID (先执行「发现灯具」)"));
    m_spinRdmAddr = new QSpinBox;
    m_spinRdmAddr->setRange(1, 512);
    m_spinRdmAddr->setValue(1);
    m_btnRdmSetAddr = new QPushButton(tr("✏ 修改地址码 (SET_DMX512_ADDRESS)"));
    m_btnRdmSetAddr->setProperty("action", "icon");
    m_btnRdmStatus = new QPushButton(tr("⚠ 查询选中灯具故障"));
    m_btnRdmStatus->setProperty("action", "icon");
    m_btnRdmStatusAll = new QPushButton(tr("⚠ 查询全部灯具故障"));
    m_btnRdmStatusAll->setProperty("action", "icon");
    m_lblRdmOpResult = new QLabel(tr("<span style='color:#8fb3d9'>等待操作…</span>"));
    m_lblRdmOpResult->setWordWrap(true);

    op->addWidget(new QLabel(tr("灯具 UID:")), 0, 0);
    op->addWidget(m_cmbRdmUid, 0, 1);
    op->addWidget(new QLabel(tr("新地址:")), 0, 2);
    op->addWidget(m_spinRdmAddr, 0, 3);
    op->addWidget(m_btnRdmSetAddr, 0, 4);
    op->addWidget(m_btnRdmStatus, 1, 1);
    op->addWidget(m_btnRdmStatusAll, 1, 2, 1, 2);
    op->setColumnStretch(5, 1);
    op->addWidget(m_lblRdmOpResult, 2, 0, 1, 6);
    root->addWidget(createCard(tr("地址码修改 / 故障查询"), opBody), 0);

    root->addStretch();

    // 发现/查询步进定时器 (单发, 超时进入下一步)
    m_rdmDiscTimer = new QTimer(this);
    m_rdmDiscTimer->setSingleShot(true);
    connect(m_rdmDiscTimer, &QTimer::timeout, this, [this]{ rdmDiscoveryStep(); });
    m_rdmQueryTimer = new QTimer(this);
    m_rdmQueryTimer->setSingleShot(true);
    connect(m_rdmQueryTimer, &QTimer::timeout, this, [this]{ rdmQueryStep(); });

    // 统计刷新交给调度器统计组 (仅本页可见时执行)
    addStatTask(page, [this]{ updateRdmTestStats(); });

    connect(m_btnRdmListen, &QPushButton::clicked, this, [this]{
        if (m_rdmListening) stopRdmTestRx();
        else startRdmTestRx();
    });
    connect(m_btnRdmResp, &QPushButton::clicked, this, [this]{
        if (m_rdmRespActive) stopRdmResponder();
        else startRdmResponder();
    });
    connect(m_btnRdmSerialRefresh, &QPushButton::clicked, this, [this]{ refreshRdmSerialPorts(); });
    connect(m_cmbRdmTransport, QOverload<int>::of(&QComboBox::currentIndexChanged), this,
            [this](int idx){
        // 切换传输先停当前通道; 串口模式下网关 IP/端口配置禁用
        if (m_rdmListening) stopRdmTestRx();
        if (m_rdmRespActive) stopRdmResponder();
        const bool serial = idx == 1;
        m_rdmTestIp->setEnabled(!serial);
        m_rdmTestPort->setEnabled(!serial);
        m_cmbRdmSerial->setEnabled(serial);
        m_btnRdmSerialRefresh->setEnabled(serial);
        if (m_btnRdmListen)
            m_btnRdmListen->setText(serial ? tr("▶ 打开串口") : tr("▶ 开始监听"));
        if (serial) refreshRdmSerialPorts();
    });
    connect(m_btnRdmDisc, &QPushButton::clicked, this, [this]{ sendRdmTestRequest(true); });
    connect(m_btnRdmGetInfo, &QPushButton::clicked, this, [this]{ sendRdmTestRequest(false); });
    connect(m_btnRdmScan, &QPushButton::clicked, this, [this]{ rdmStartDiscovery(); });
    connect(m_btnRdmSetAddr, &QPushButton::clicked, this, [this]{
        const QVariant v = m_cmbRdmUid->currentData();
        if (!v.isValid()) {
            m_lblRdmOpResult->setText(tr("<span style='color:#ff9040'>请先「发现灯具」并选择 UID</span>"));
            return;
        }
        const quint64 uid = v.toULongLong();
        const quint16 addr = quint16(m_spinRdmAddr->value());
        QByteArray params(2, 0);
        params[0] = char(addr >> 8);
        params[1] = char(addr & 0xFF);
        rdmSendRequest(uid, kCcSet, kPidDmx512Address, params);
        m_lblRdmOpResult->setText(tr("已发送 SET_DMX512_ADDRESS %1 → %2, 等待应答…")
                                      .arg(rdmUidStr(uid)).arg(addr));
    });
    connect(m_btnRdmStatus, &QPushButton::clicked, this, [this]{
        const QVariant v = m_cmbRdmUid->currentData();
        if (!v.isValid()) {
            m_lblRdmOpResult->setText(tr("<span style='color:#ff9040'>请先「发现灯具」并选择 UID</span>"));
            return;
        }
        rdmEnqueueQueries(v.toULongLong(), { kPidStatusMessages });
        if (m_rdmQueryTimer && !m_rdmQueryTimer->isActive()) rdmQueryStep();
        m_lblRdmOpResult->setText(tr("已排队故障查询 (STATUS_MESSAGES)…"));
    });
    connect(m_btnRdmStatusAll, &QPushButton::clicked, this, [this]{
        if (m_rdmFoundUids.isEmpty()) {
            m_lblRdmOpResult->setText(tr("<span style='color:#ff9040'>尚未发现灯具, 请先执行发现</span>"));
            return;
        }
        for (quint64 uid : m_rdmFoundUids)
            rdmEnqueueQueries(uid, { kPidStatusMessages });
        if (m_rdmQueryTimer && !m_rdmQueryTimer->isActive()) rdmQueryStep();
        m_lblRdmOpResult->setText(tr("已为 %1 台灯具排队故障查询…").arg(m_rdmFoundUids.size()));
    });

    if (qEnvironmentVariableIntValue("ARTNET_UI_RDM_AUTOTEST") == 1) {
        QTimer::singleShot(800, this, [this]{ startRdmTestRx(); sendRdmTestRequest(true); });
        QTimer::singleShot(3500, this, [this]{ m_btnRdmScan->click(); });
    }
    // 应用内应答器回环: 模拟灯具监听 UDP 6455 (应答发回请求方 6454), 供外部脚本端到端验证
    if (qEnvironmentVariableIntValue("ARTNET_UI_RDM_RESPONDER") == 1) {
        QTimer::singleShot(600, this, [this]{
            m_spinRdmRespPort->setValue(6455);
            startRdmResponder();
        });
    }

    return page;
}

// ---- RDM 设备管理: UID 工具 ----
QString ArtNetRecorderMainWindow::rdmUidStr(quint64 uid) {
    QString s;
    for (int i = 0; i < 6; ++i)
        s += QString("%1%2").arg((uid >> (40 - i * 8)) & 0xF, 1, 16)
                            .arg((uid >> (36 - i * 8)) & 0xF, 1, 16)
                            .toUpper() + (i < 5 ? ":" : "");
    return s;
}

quint64 ArtNetRecorderMainWindow::rdmParseUid(const uchar *p) {
    quint64 uid = 0;
    for (int i = 0; i < 6; ++i) uid = (uid << 8) | p[i];
    return uid;
}

int ArtNetRecorderMainWindow::rdmDeviceRow(quint64 uid) const {
    if (!m_tblRdmDevices) return -1;
    const QString s = rdmUidStr(uid);
    for (int i = 0; i < m_tblRdmDevices->rowCount(); ++i) {
        const QTableWidgetItem *it = m_tblRdmDevices->item(i, 0);
        if (it && it->text() == s) return i;
    }
    return -1;
}

void ArtNetRecorderMainWindow::rdmRefreshUidCombo() {
    if (!m_cmbRdmUid) return;
    m_cmbRdmUid->clear();
    for (quint64 uid : m_rdmFoundUids)
        m_cmbRdmUid->addItem(rdmUidStr(uid), QVariant::fromValue(uid));
}

// ---- 发现状态机: DISC_UNIQUE_BRANCH 二分搜索 ----
void ArtNetRecorderMainWindow::rdmStartDiscovery() {
    if (m_rdmDiscRunning) return;
    if (!m_rdmListening) startRdmTestRx();
    if (!m_rdmListening) {
        m_lblRdmOpResult->setText(tr("<span style='color:#ff9040'>监听未启动, 无法发现</span>"));
        return;
    }
    m_rdmDiscStack.clear();
    m_rdmDiscHits.clear();
    m_rdmFoundUids.clear();
    m_rdmQueryQueue.clear();
    m_rdmDiscSends = 0;
    m_rdmDiscRunning = true;
    m_rdmDiscStack.push_back({ 0, 0xFFFFFFFFFFFFull });
    if (m_tblRdmDevices) m_tblRdmDevices->setRowCount(0);
    rdmRefreshUidCombo();
    m_lblRdmDevCount->setText("0");
    m_btnRdmScan->setEnabled(false);
    m_btnRdmScan->setText(tr("⏳ 发现中…"));
    m_lblRdmOpResult->setText(tr("二分发现搜索开始 (上限 4000 次 DISC 请求 / 128 台设备)"));
    appendLog(tr("RDM 发现: 开始 DISC_UNIQUE_BRANCH 二分搜索"), "info");
    rdmDiscoveryStep();   // 首次直接发送区间栈顶请求
}

void ArtNetRecorderMainWindow::rdmDiscoveryStep() {
    if (!m_rdmDiscRunning) return;

    // 1) 判定上一轮响应: 0 命中丢弃区间, 1 命中确认设备, ≥2 分裂区间
    if (m_rdmDiscSends > 0) {
        if (m_rdmDiscHits.size() == 1) {
            const quint64 uid = m_rdmDiscHits.first();
            if (!m_rdmFoundUids.contains(uid)) {
                m_rdmFoundUids << uid;
                appendLog(tr("RDM 发现: 命中 UID %1").arg(rdmUidStr(uid)), "info");
            }
        } else if (m_rdmDiscHits.size() >= 2) {
            const quint64 mid = m_rdmDiscLower + (m_rdmDiscUpper - m_rdmDiscLower) / 2;
            m_rdmDiscStack.push_back({ m_rdmDiscLower, mid });
            m_rdmDiscStack.push_back({ mid + 1, m_rdmDiscUpper });
        }
    }
    m_rdmDiscHits.clear();

    // 2) 取下一区间并发送
    if (m_rdmDiscStack.isEmpty() || m_rdmDiscSends >= 4000 || m_rdmFoundUids.size() >= 128) {
        rdmFinishDiscovery();
        return;
    }
    const RdmUidRange rg = m_rdmDiscStack.takeLast();
    m_rdmDiscLower = rg.lower;
    m_rdmDiscUpper = rg.upper;
    QByteArray params(12, 0);
    for (int i = 0; i < 6; ++i) {
        params[i]     = char((rg.lower >> (40 - i * 8)) & 0xFF);
        params[6 + i] = char((rg.upper >> (40 - i * 8)) & 0xFF);
    }
    rdmSendRequest(0xFFFFFFFFFFFFull, kCcDiscovery, kPidDiscUniqueBranch, params);
    m_rdmDiscSends++;
    m_rdmDiscTimer->start(30);   // 等待响应窗口后进入下一步
}

void ArtNetRecorderMainWindow::rdmFinishDiscovery() {
    m_rdmDiscRunning = false;
    if (m_rdmDiscTimer) m_rdmDiscTimer->stop();
    if (m_btnRdmScan) {
        m_btnRdmScan->setEnabled(true);
        m_btnRdmScan->setText(tr("🔍 发现灯具 (DISC 二分搜索)"));
    }
    if (m_lblRdmDevCount) m_lblRdmDevCount->setText(QString::number(m_rdmFoundUids.size()));

    // 填表: UID + 厂商 ID, 其余列由后续 GET 应答更新
    if (m_tblRdmDevices) {
        m_tblRdmDevices->setRowCount(int(m_rdmFoundUids.size()));
        for (int i = 0; i < m_rdmFoundUids.size(); ++i) {
            const quint64 uid = m_rdmFoundUids[i];
            const quint16 mfr = quint16((uid >> 40) & 0xFFFF);
            m_tblRdmDevices->setItem(i, 0, new QTableWidgetItem(rdmUidStr(uid)));
            m_tblRdmDevices->setItem(i, 1,
                new QTableWidgetItem(QString("0x%1").arg(mfr, 4, 16, QChar('0')).toUpper()));
            m_tblRdmDevices->setItem(i, 2, new QTableWidgetItem("--"));
            m_tblRdmDevices->setItem(i, 3, new QTableWidgetItem("--"));
            m_tblRdmDevices->setItem(i, 4, new QTableWidgetItem("--"));
        }
    }
    rdmRefreshUidCombo();
    appendLog(tr("RDM 发现完成: %1 台设备 (%2 次 DISC 请求)")
                  .arg(m_rdmFoundUids.size()).arg(m_rdmDiscSends), "info");
    if (m_lblRdmOpResult)
        m_lblRdmOpResult->setText(tr("发现 %1 台灯具, 开始查询地址/故障/设备信息…")
                                      .arg(m_rdmFoundUids.size()));

    // 逐设备排队 GET: 地址 → 故障 → 设备信息 (种类)
    for (quint64 uid : m_rdmFoundUids)
        rdmEnqueueQueries(uid, { kPidDmx512Address, kPidStatusMessages, kPidDeviceInfo });
    if (!m_rdmQueryQueue.isEmpty()) rdmQueryStep();
    else if (m_lblRdmOpResult)
        m_lblRdmOpResult->setText(tr("未发现灯具 (无 RDM 响应或网关不支持 DISC)"));
}

// ---- 逐设备 GET 查询队列 ----
void ArtNetRecorderMainWindow::rdmEnqueueQueries(quint64 uid, const QVector<quint16> &pids) {
    for (quint16 pid : pids) m_rdmQueryQueue.append({ uid, pid });
}

void ArtNetRecorderMainWindow::rdmQueryStep() {
    if (m_rdmQueryQueue.isEmpty()) {
        if (m_lblRdmOpResult)
            m_lblRdmOpResult->setText(tr("查询完成"));
        return;
    }
    if (!m_rdmListening) startRdmTestRx();
    const RdmQueryJob job = m_rdmQueryQueue.takeFirst();
    rdmSendRequest(job.uid, kCcGet, job.pid);
    if (m_rdmQueryTimer) m_rdmQueryTimer->start(60);
}

// ---- 常规应答解析: 更新设备表 / 操作结果 ----
void ArtNetRecorderMainWindow::rdmHandleResponse(const uchar *r, int payloadSize) {
    const quint64 srcUid = rdmParseUid(r + 10);
    const quint8 cc = r[21];
    const quint16 pid = quint16((r[22] << 8) | r[23]);
    const int pdl = qMin(int(r[24]), payloadSize - 25);
    const QByteArray params(reinterpret_cast<const char*>(r + 25), pdl);
    const int row = rdmDeviceRow(srcUid);

    if (pid == kPidDmx512Address) {
        if (pdl >= 2 && (cc == kCcGetAck || cc == kCcSetAck) && row >= 0) {
            const quint16 addr = quint16((uchar(params[0]) << 8) | uchar(params[1]));
            if (m_tblRdmDevices->item(row, 3))
                m_tblRdmDevices->item(row, 3)->setText(QString::number(addr));
            if (cc == kCcSetAck && m_lblRdmOpResult)
                m_lblRdmOpResult->setText(tr("SET 地址成功: %1 → %2")
                                              .arg(rdmUidStr(srcUid)).arg(addr));
        } else if (cc == kCcSetNak && m_lblRdmOpResult) {
            m_lblRdmOpResult->setText(tr("<span style='color:#ff5050'>SET 地址被拒绝 (NACK): %1</span>")
                                          .arg(rdmUidStr(srcUid)));
        }
    } else if (pid == kPidStatusMessages) {
        QString text;
        if (cc == kCcGetNak) {
            text = tr("NACK (不支持)");
        } else if (pdl == 0) {
            text = tr("无故障");
        } else {
            // 记录长度自适应: 7 字节 (type+id+v1+v2) 或 3 字节 (type+id), 否则原始 HEX
            const int rec = (pdl % 7 == 0) ? 7 : (pdl % 3 == 0 ? 3 : 0);
            QStringList parts;
            if (rec > 0) {
                for (int off = 0; off + rec <= pdl; off += rec) {
                    const quint8 stype = uchar(params[off]);
                    const quint16 mid = quint16((uchar(params[off + 1]) << 8) | uchar(params[off + 2]));
                    parts << tr("类型0x%1/消息0x%2")
                                .arg(stype, 2, 16, QChar('0'))
                                .arg(mid, 4, 16, QChar('0'));
                }
            } else {
                parts << QString(params.toHex(' ').toUpper());
            }
            text = parts.join(", ");
        }
        if (row >= 0 && m_tblRdmDevices->item(row, 4))
            m_tblRdmDevices->item(row, 4)->setText(text);
        if (m_lblRdmOpResult && m_rdmQueryQueue.isEmpty())
            m_lblRdmOpResult->setText(tr("故障查询 %1: %2").arg(rdmUidStr(srcUid), text));
    } else if (pid == kPidDeviceInfo && cc == kCcGetAck && pdl >= 4 && row >= 0) {
        // DEVICE_INFO 应答: [0]主版本 [1]次版本 [2-3]子设备数 [4]端口数 [5-6]footprint [7-8]persona
        const quint16 devCount = quint16((uchar(params[2]) << 8) | uchar(params[3]));
        QString info = tr("%1.%2 / %3 子设备")
                           .arg(uchar(params[0])).arg(uchar(params[1])).arg(devCount);
        if (pdl >= 7) {
            const quint16 fp = quint16((uchar(params[5]) << 8) | uchar(params[6]));
            info += tr(" / %1 槽") .arg(fp);
        }
        if (m_tblRdmDevices->item(row, 2))
            m_tblRdmDevices->item(row, 2)->setText(info);
    }
}

// ============================================================
// 页面: Art-Net → DMX512 转换测试
//   接收 ArtDMX 数据报, 按 8 路输出的域段映射转成 DMX512 串口帧发出.
// ============================================================
// 自动配置串口段: 按 COM 号升序把可用串口映射到连续 Universe (每行 1 域, 0..N-1) 并启用,
// 与 MA2 控台/模拟器默认输出域 0-7 对齐, 避免帧因"未匹配任何串口段"被丢弃
void ArtNetRecorderMainWindow::autoConfigBridgeRows() {
    if (m_brSocket) { appendLog(tr("桥接运行中, 请先停止后再自动配置串口段")); return; }
    const auto ports = QSerialPortInfo::availablePorts();
    if (ports.isEmpty()) { appendLog(tr("未发现任何串口, 无法自动配置")); return; }

    // 系统枚举顺序不固定 (如 COM33, COM48, COM50...), 按端口名尾部数字自然升序,
    // 保证映射结果可预测: 最小 COM 号 → Universe 0, 依此类推
    QStringList names;
    for (const QSerialPortInfo &pi : ports) names << pi.portName();
    std::sort(names.begin(), names.end(), [](const QString &a, const QString &b) {
        const int na = a.section(QRegularExpression("\\D+"), 1).toInt();
        const int nb = b.section(QRegularExpression("\\D+"), 1).toInt();
        return na != nb ? na < nb : a < b;
    });

    int n = 0;
    for (int i = 0; i < kArtToDmxOuts && i < names.size(); ++i) {
        ArtToDmxOutput &row = m_brOuts[i];
        if (!row.cmbPort) continue;
        const int idx = row.cmbPort->findData(names[i]);
        if (idx < 0) continue;
        row.cmbPort->setCurrentIndex(idx);
        if (row.spinStart) row.spinStart->setValue(i);   // 行 i → Universe i
        if (row.spinSpan)  row.spinSpan->setValue(1);    // 每个 DMX 输出口只承载 1 个 Universe
        if (row.chkEnabled) row.chkEnabled->setChecked(true);
        ++n;
    }
    // 未分配串口的行保持禁用, 避免空行干扰
    for (int i = n; i < kArtToDmxOuts; ++i)
        if (m_brOuts[i].chkEnabled) m_brOuts[i].chkEnabled->setChecked(false);

    appendLog(tr("已自动配置 %1 个串口段: 串口 → Universe 0..%2 (每行 1 域, 已启用)")
                  .arg(n).arg(n - 1));

    // 明确输出行→串口映射 (串口打开日志由 worker 线程并发打印, 顺序不代表行序)
    QString map;
    for (int i = 0; i < kArtToDmxOuts; ++i) {
        const ArtToDmxOutput &row = m_brOuts[i];
        if (row.chkEnabled && row.chkEnabled->isChecked() && row.cmbPort && row.spinStart)
            map += QString("%1→域%2 ").arg(row.cmbPort->currentData().toString())
                       .arg(row.spinStart->value());
    }
    LOG_INFO(QString("[桥接] 自动配置串口段: %1").arg(map.trimmed()));
}

void ArtNetRecorderMainWindow::refreshArtToDmxPorts() {
    // 一次枚举, 刷新全部 8 行的串口下拉, 尽量保留各行已选项
    QStringList keeps;
    for (int i = 0; i < kArtToDmxOuts; ++i)
        keeps << (m_brOuts[i].cmbPort ? m_brOuts[i].cmbPort->currentData().toString()
                                      : QString());
    const auto ports = QSerialPortInfo::availablePorts();
    for (int i = 0; i < kArtToDmxOuts; ++i) {
        QComboBox *cmb = m_brOuts[i].cmbPort;
        if (!cmb) continue;
        cmb->clear();
        for (const QSerialPortInfo &pi : ports) {
            cmb->addItem(pi.portName() + (pi.description().isEmpty()
                                              ? QString()
                                              : "  (" + pi.description() + ")"),
                         pi.portName());
        }
        if (cmb->count() == 0)
            cmb->addItem(tr("(无可用串口)"), QString());
        const int idx = cmb->findData(keeps.at(i));
        if (idx >= 0) cmb->setCurrentIndex(idx);
    }
}

void ArtNetRecorderMainWindow::startArtToDmx() {
    stopArtToDmx();
    if (!m_brListenPort) return;

    // 多线程绝对时刻同步发送组: 每个"启用且选了串口"的行对应一个 worker 线程,
    // 全部端口在同一绝对时刻 (QPC) 齐发 BREAK, 端口间偏差从方案1+2 的 ~1ms 降到数十微秒;
    // 单口打开失败只记日志, 不影响其余行
    QStringList syncNames;
    QStringList usedPorts;   // 一个串口只能被一个 worker 独占, 多行选同一口会"拒绝访问"
    for (int i = 0; i < kArtToDmxOuts; ++i) {
        ArtToDmxOutput &row = m_brOuts[i];
        row.slot = -1;
        const QString portName = (row.chkEnabled && row.chkEnabled->isChecked() && row.cmbPort)
                                     ? row.cmbPort->currentData().toString() : QString();
        if (row.chkEnabled && row.chkEnabled->isChecked() && portName.isEmpty())
            appendLog(tr("Art-Net→DMX: 输出 %1 已启用但未选择串口").arg(i + 1), "warn");
        if (!portName.isEmpty() && usedPorts.contains(portName)) {
            appendLog(tr("Art-Net→DMX: 输出 %1 与其他行重复使用串口 %2, 已跳过该行 "
                         "(一个串口只能接一路 DMX 线, 请为多行选择不同串口)")
                          .arg(i + 1).arg(portName), "warn");
            syncNames << QString();
            continue;
        }
        if (!portName.isEmpty())
            usedPorts << portName;
        syncNames << portName;
    }
    // 黑匣子取证: 记录启动瞬间实际会打开哪些行/端口 (只有勾选"启用"的行才出现在这里)
    {
        QString s;
        for (int i = 0; i < kArtToDmxOuts; ++i) {
            if (!syncNames[i].isEmpty())
                s += QString("行%1=%2 域%3×%4; ").arg(i + 1).arg(syncNames[i])
                         .arg(m_brOuts[i].spinStart->value()).arg(m_brOuts[i].spinSpan->value());
        }
        LOG_INFO(QString("[桥接启动 黑匣子] Break方式=%1 将打开: %2")
                     .arg(m_dmxBreakMode ? m_dmxBreakMode->currentIndex() : 0)
                     .arg(s.isEmpty() ? tr("(无启用行)") : s.trimmed()));
    }
    // Break 方式统一跟随 DMX512 测试页的选择
    const QStringList syncFailed =
        m_brGroup.start(syncNames, 250000, m_dmxBreakMode ? m_dmxBreakMode->currentIndex() : 0);
    int opened = 0;
    QStringList openedDesc;
    for (int i = 0; i < kArtToDmxOuts; ++i) {
        if (syncNames[i].isEmpty() || syncFailed.contains(syncNames[i])) {
            if (!syncNames[i].isEmpty() && syncFailed.contains(syncNames[i]))
                appendLog(tr("Art-Net→DMX: 打开串口 %1 失败 (输出 %2) — 端口被占用: "
                             "检查 DMX512 测试页是否正在用同一串口发送/接收, 或关闭其他串口工具")
                              .arg(syncNames[i]).arg(i + 1), "error");
            continue;
        }
        m_brOuts[i].slot = i;
        ++opened;
        openedDesc << tr("输出%1 %2 域%3起×%4")
                      .arg(i + 1).arg(syncNames[i])
                      .arg(m_brOuts[i].spinStart->value()).arg(m_brOuts[i].spinSpan->value());
    }
    if (opened == 0) {
        appendLog(tr("Art-Net→DMX: 没有成功打开的 DMX 输出串口, 请检查启用行与端口选择"), "error");
        m_brGroup.stop();
        return;
    }

    m_brSocket = new QUdpSocket(this);
    const quint16 port = quint16(m_brListenPort->value());
    QHostAddress bindAddr = QHostAddress::AnyIPv4;
    QHostAddress joinGroup;   // 非空 = 监听 IP 填的是组播组地址
    const QString ipText = m_brListenIp ? m_brListenIp->text().trimmed() : QString();
    if (!ipText.isEmpty() && ipText != QLatin1String("0.0.0.0")) {
        QHostAddress specific(ipText);
        if (specific.isNull()) {
            appendLog(tr("Art-Net→DMX: 监听 IP 无效: %1").arg(ipText), "error");
            stopArtToDmx();
            return;
        }
        const quint8 firstOctet = quint8(specific.toIPv4Address() >> 24);
        if (firstOctet >= 224 && firstOctet <= 239) {
            // 组播组地址: 绑 Any + 加组, 只收发往该组的包
            joinGroup = specific;
        } else {
            bindAddr = specific;
        }
    }
    if (!m_brSocket->bind(bindAddr, port,
                          QUdpSocket::ShareAddress | QUdpSocket::ReuseAddressHint)) {
        appendLog(tr("Art-Net→DMX: 绑定 UDP %1:%2 失败 (%3)")
                      .arg(bindAddr.toString()).arg(port).arg(m_brSocket->errorString()),
                  "error");
        m_brSocket->deleteLater(); m_brSocket = nullptr;
        stopArtToDmx();
        return;
    }
    // Art-Net 标准组播 239.255.0.0: 未指定组播组时默认加该组, 否则收不到控台组播包;
    // 绑定单播 IP 时广播 (255.255.255.255) 可能收不到, 建议用 0.0.0.0 或组播组地址
    {
        const QHostAddress group = joinGroup.isNull()
            ? QHostAddress(QStringLiteral("239.255.0.0")) : joinGroup;
        bool joined;
        if (bindAddr == QHostAddress::AnyIPv4) {
            joined = m_brSocket->joinMulticastGroup(group);
        } else {
            // 指定网卡 IP: 在该接口上加组
            QNetworkInterface iface;
            const QList<QNetworkInterface> ifaces = QNetworkInterface::allInterfaces();
            for (const QNetworkInterface &ni : ifaces) {
                const bool hit = std::any_of(ni.addressEntries().constBegin(),
                                             ni.addressEntries().constEnd(),
                                             [&bindAddr](const QNetworkAddressEntry &e) {
                                                 return e.ip() == bindAddr;
                                             });
                if (hit) { iface = ni; break; }
            }
            joined = iface.isValid() ? m_brSocket->joinMulticastGroup(group, iface)
                                     : m_brSocket->joinMulticastGroup(group);
        }
        appendLog(joined
            ? tr("Art-Net→DMX: 已监听 %1:%2, 加入组播组 %3")
                  .arg(bindAddr.toString()).arg(port).arg(group.toString())
            : tr("Art-Net→DMX: 已监听 %1:%2, 但加入组播组 %3 失败 (仅收单播/广播)")
                  .arg(bindAddr.toString()).arg(port).arg(group.toString()),
            joined ? "info" : "warn");
    }
    connect(m_brSocket, &QUdpSocket::readyRead, this, [this]{ onArtToDmxDatagram(); });

    // 统一发送节拍: 与网络包到达解耦, 每 tick 批量非阻塞写全部脏端口,
    // 使各路 BREAK 起始偏差控制在一帧写入耗时内 (~1ms), 而非串行 flush 的 ~21ms/路
    if (!m_brTickTimer) {
        m_brTickTimer = new QTimer(this);
        connect(m_brTickTimer, &QTimer::timeout, this, [this]{ tickArtToDmxBatch(); });
    }
    m_brTickTimer->start(23);   // ~43Hz, 大于 DMX 帧时长 20.7ms 留余量

    m_brRxCount = m_brDropCount = 0;
    m_brLastLatencyUs = 0;
    m_brLastUni = 0;
    m_brLastDmx.clear();
    for (int i = 0; i < kArtToDmxOuts; ++i) {
        m_brOuts[i].dirty = false;
        m_brOuts[i].frame.clear();
        m_brOuts[i].arrivedUs = 0;
    }

    m_btnBrToggle->setText(tr("■ 停止转换"));
    m_lblBrState->setText(tr("<span style='color:#00e676'>转换中</span> "
                             "<span style='color:#8fb3d9'>UDP %1 · %2 路串口输出</span>")
                              .arg(port).arg(opened));
    appendLog(tr("Art-Net→DMX: 已开始 UDP %1 → %2 路串口 (250000 8N2): %3")
                  .arg(port).arg(opened).arg(openedDesc.join(", ")), "info");
}

void ArtNetRecorderMainWindow::stopArtToDmx() {
    if (m_brTickTimer) m_brTickTimer->stop();
    m_brGroup.stop();
    if (m_brSocket) {
        m_brSocket->close();
        m_brSocket->deleteLater();
        m_brSocket = nullptr;
    }
    for (int i = 0; i < kArtToDmxOuts; ++i) {
        m_brOuts[i].slot = -1;
        m_brOuts[i].dirty = false;
        m_brOuts[i].frame.clear();
    }
    if (m_btnBrToggle) m_btnBrToggle->setText(tr("▶ 开始转换"));
    if (m_lblBrState)
        m_lblBrState->setText(tr("<span style='color:#8fb3d9'>未启动</span>"));
}

void ArtNetRecorderMainWindow::onArtToDmxDatagram() {
    if (!m_brSocket) return;

    while (m_brSocket->hasPendingDatagrams()) {
        const qint64 sz = m_brSocket->pendingDatagramSize();
        if (sz <= 0) break;
        QByteArray data;
        data.resize(int(sz));
        const qint64 recvUs = QDateTime::currentMSecsSinceEpoch() * 1000;
        QHostAddress sender;
        quint16 senderPort = 0;
        if (m_brSocket->readDatagram(data.data(), data.size(), &sender, &senderPort) < 0) break;

        // 「记录入包」开关: 每个 UDP 数据报都打印原始 HEX (含非 ArtDMX/畸形包),
        // 限流 30 行/秒, 超出计数汇总, 避免 250 包/秒刷屏
        if (m_brLogAllRx && m_brLogAllRx->isChecked()) {
            const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
            if (nowMs - m_brRxLogWinMs >= 1000) {
                if (m_brRxLogSuppressed > 0)
                    LOG_INFO(QString("[入包] 本秒另有限流抑制的 %1 个包未打印").arg(m_brRxLogSuppressed));
                m_brRxLogWinMs = nowMs;
                m_brRxLogThisSec = 0;
                m_brRxLogSuppressed = 0;
            }
            if (m_brRxLogThisSec < 30) {
                ++m_brRxLogThisSec;
                const int hxLen = qMin<int>(data.size(), 20);
                QString hex = QString(data.left(hxLen).toHex(' ')).toUpper();
                if (data.size() > hxLen) hex += " ...";
                const QString op = data.size() >= 10
                    ? QString("0x%1").arg(quint16(reinterpret_cast<const uchar*>(data.constData())[8] |
                        (quint16(reinterpret_cast<const uchar*>(data.constData())[9]) << 8)), 4, 16, QChar('0'))
                    : QString("短包");
                LOG_INFO(QString("[入包] %1B ← %2:%3 op=%4 | %5")
                             .arg(data.size()).arg(sender.toString()).arg(senderPort).arg(op).arg(hex));
            } else {
                ++m_brRxLogSuppressed;
            }
        }

        if (data.size() < 18) { ++m_brDropCount; continue; }
        if (std::memcmp(data.constData(), "Art-Net\0", 8) != 0) { ++m_brDropCount; continue; }
        const auto *d = reinterpret_cast<const uchar*>(data.constData());
        if (quint16(d[8] | (d[9] << 8)) != ArtNet::OP_DMX) { ++m_brDropCount; continue; }

        const quint16 uni = decodeArtDmxUniverse(d);   // 标准 Net/SubNet/SubUni 解码
        const int len = int((d[16] << 8) | d[17]);   // Art-Net Length 为大端
        if (len <= 0) { ++m_brDropCount; continue; }

        m_brRxCount++;
        m_brLastUni = uni;

        // 真机调试: 出现新 Universe 时输出一次标准解码结果 (每个域仅记录一次)
        if (!m_brLoggedUnis.contains(uni)) {
            m_brLoggedUnis.insert(uni);
            LOG_INFO(QString("[桥接] 收到 Universe=%1 (Net%2/SubNet%3/Uni%4) Length=%5 seq=%6")
                         .arg(uni).arg((uni >> 8) & 0x7F).arg((uni >> 4) & 0x0F)
                         .arg(uni & 0x0F).arg(len).arg(d[12]));
        }

        // 通道数据自 [18] 起: 18 字节固定头后直接跟随 DMX 数据 (无起始码字节)
        m_brLastDmx = data.mid(18, qMin(len, 512));
        if (m_brLastDmx.size() < 512)
            m_brLastDmx.append(QByteArray(512 - m_brLastDmx.size(), 0));

        // 勾选「接收数据 → 实时输入页」时, 收到的帧按原始 Universe 送入实时输入监视
        // (放在路由之前: 未匹配任何串口段的帧也能看到)
        if (m_brFeedIn && m_brFeedIn->isChecked())
            feedLiveUniverse(true, uni, m_brLastDmx, recvUs);

        // 路由: 第一个 启用 && 同步槽位已打开 && universe ∈ [起始, 起始+覆盖数) 的行;
        // 只更新该行的帧缓存并置脏, 实际发送交给统一节拍 tickArtToDmxBatch
        int targetIdx = -1;
        for (int i = 0; i < kArtToDmxOuts; ++i) {
            ArtToDmxOutput &row = m_brOuts[i];
            if (!row.chkEnabled || !row.chkEnabled->isChecked()
                || row.slot < 0 || !m_brGroup.isOpen(row.slot)) continue;
            const int start = row.spinStart ? row.spinStart->value() : 0;
            const int span  = row.spinSpan  ? row.spinSpan->value()  : 1;
            if (int(uni) >= start && int(uni) < start + span) { targetIdx = i; break; }
        }
        if (targetIdx < 0) {
            ++m_brDropCount;
            // 诊断: 每个被丢弃的 Universe 只提示一次, 便于定位串口段配置缺口
            if (!m_brDropUnis.contains(uni)) {
                m_brDropUnis.insert(uni);
                LOG_INFO(QString("[桥接] Universe=%1 未匹配任何启用的串口段, 帧被丢弃 (检查起始域/覆盖数或串口是否已打开)")
                             .arg(uni));
            }
            continue;
        }

        ArtToDmxOutput &row = m_brOuts[targetIdx];
        row.frame = m_brLastDmx;
        row.dirty = true;
        row.arrivedUs = recvUs;
        if (m_brFeedOut && m_brFeedOut->isChecked())
            feedLiveUniverse(false, uni, m_brLastDmx, recvUs);
    }
}

// 统一节拍批量发送: 把全部槽位的最新帧缓存一次性提交给同步发送组,
// 各端口 worker 线程自旋等待到同一绝对时刻 (QPC) 齐发 BREAK, 偏差数十微秒级;
// 提前量 1500μs 吸收线程唤醒延迟, 节拍本身仍与网络包到达解耦
static constexpr quint64 kDmxSyncLeadUs = 1500;

void ArtNetRecorderMainWindow::tickArtToDmxBatch() {
    if (!m_brGroup.isRunning()) return;
    QVector<QByteArray> frames(m_brGroup.count());
    const qint64 nowUs = QDateTime::currentMSecsSinceEpoch() * 1000;
    for (int i = 0; i < kArtToDmxOuts; ++i) {
        ArtToDmxOutput &row = m_brOuts[i];
        if (row.slot < 0) continue;
        frames[row.slot] = row.frame;   // 空缓存 = 发全零帧, 保持 DMX 连续刷新
        if (row.dirty) {
            m_brLastLatencyUs = nowUs - row.arrivedUs;
            row.dirty = false;
        }
    }
    m_brGroup.commit(frames, DmxSyncGroup::nowUs() + kDmxSyncLeadUs);

    // 黑匣子发送日志: 每 2 秒输出各打开槽位的 端口/域/帧数(增量)/帧长/HEX 前缀
    // (参照工业通信黑匣子: timestamp 由 Logger 自带, 此处补 direction=Tx + 原始数据;
    //  frames 增量=0 而 rx 有包 → 发送链路断; isOpen 缺失 → 串口没打开)
    static QElapsedTimer txLogClock;
    static QVector<qint64> txPrev;
    if (!txLogClock.isValid()) {
        txLogClock.start();
    } else if (txLogClock.elapsed() >= 2000) {
        txLogClock.restart();
        txPrev.resize(m_brGroup.count());
        QString s;
        for (int i = 0; i < kArtToDmxOuts; ++i) {
            const int slot = m_brOuts[i].slot;
            if (slot < 0 || !m_brGroup.isOpen(slot)) continue;
            const qint64 cur = m_brGroup.framesSent(slot);
            const qint64 dlt = cur - txPrev.value(slot);
            txPrev[slot] = cur;
            QString hex;
            const QByteArray &fr = m_brOuts[i].frame;
            for (int k = 0; k < qMin(12, fr.size()); ++k)
                hex += QString(" %1").arg(static_cast<quint8>(fr[k]), 2, 16, QChar('0')).toUpper();
            s += QString("port=%1 uni=%2 frames=%3(+%4) len=%5 hex=%6 | ")
                    .arg(m_brOuts[i].cmbPort->currentText())
                    .arg(m_brOuts[i].spinStart->value())
                    .arg(cur).arg(dlt).arg(fr.size()).arg(hex.trimmed());
        }
        if (!s.isEmpty())
            LOG_INFO(QString("[DMX-Tx 黑匣子] %1").arg(s.left(s.size() - 2)));
    }
}

QWidget *ArtNetRecorderMainWindow::buildPageArtToDmx() {
    auto *page = new QWidget();
    auto *root = new QVBoxLayout(page);
    root->setContentsMargins(0, 0, 0, 0);
    root->setSpacing(10);

    auto *hint = new QLabel(tr("Art-Net → DMX512 转换测试 — 监听 ArtDMX 数据报, 支持最多 8 路 DMX 串口输出; "
                               "每行按「起始 Universe + 覆盖域数」划分域段, 收到帧后路由到第一个匹配段所属串口 "
                               "(同一帧只发一路, 不匹配任何启用段的帧计入丢弃). 发送采用多线程绝对时刻同步模式: "
                               "收包只更新各串口帧缓存, 23ms 定时器 (~43Hz) 统一提交目标时刻, "
                               "每口独立 worker 线程自旋到同一 QPC 时刻齐发 BREAK, 8 路偏差数十微秒级, "
                               "与网络包到达时刻解耦. BREAK/MAB 由发送器按 "
                               "250000 8N2 标准自动处理. 可用本机「Art-Net 测试」页发送数据来自环验证."));
    hint->setWordWrap(true);
    hint->setStyleSheet("color:#8fb3d9; font-size:12px;");
    root->addWidget(hint);

    auto *cfgBody = new QWidget;
    auto *cfg = new QVBoxLayout(cfgBody);
    cfg->setContentsMargins(0, 0, 0, 0);
    cfg->setSpacing(8);

    // ---- 顶部: 监听端口 / 输出选项 / 刷新 ----
    auto *rowTop = new QHBoxLayout;
    rowTop->setContentsMargins(0, 0, 0, 0);
    m_brListenIp = new QLineEdit; m_brListenIp->setText("0.0.0.0");
    m_brListenIp->setPlaceholderText(tr("0.0.0.0 / 本机 IP / 组播组 239.255.0.0"));
    m_brListenIp->setToolTip(tr("接收 Art-Net 包的本地监听地址:<br>"
        "0.0.0.0 = 所有网卡 (单播+广播, 并自动加入组播组 239.255.0.0)<br>"
        "本机网卡 IP = 只收发往该地址的单播包<br>"
        "239.x.x.x = 组播组地址, 只收发往该组的组播包<br>"
        "修改后需重启桥接生效"));
    m_brListenIp->setFixedWidth(120);
    m_brListenPort = new QSpinBox; m_brListenPort->setRange(1, 65535); m_brListenPort->setValue(6454);
    m_brFeedOut   = new QCheckBox(tr("转换结果 → 实时输出页"));
    m_brFeedOut->setChecked(true);
    m_brFeedIn    = new QCheckBox(tr("接收数据 → 实时输入页"));
    m_brFeedIn->setChecked(true);
    m_brFeedIn->setToolTip(tr("勾选后, 收到的 ArtDMX 帧 (按原始 Universe) 会同步写入实时输入页, 未匹配串口段的帧也可见"));
    auto *btnRefresh = new QPushButton(tr("刷新端口"));
    btnRefresh->setProperty("action", "tool");
    auto *btnAutoCfg = new QPushButton(tr("自动配置串口段"));
    btnAutoCfg->setProperty("action", "tool");
    btnAutoCfg->setToolTip(tr("按顺序把可用串口映射到连续 Universe (每行 1 域, 0..N-1) 并启用,\n"
                              "匹配 MA2 控台/模拟器默认输出域 0-7, 避免帧因无匹配串口段被丢弃"));
    m_brLogAllRx = new QCheckBox(tr("记录入包"));
    m_brLogAllRx->setToolTip(tr("把每个收到的 UDP 包原始 HEX 写入日志 (含非 ArtDMX/被过滤的包),\n"
                                "用于对照控台/模拟器抓包校准协议字段; 限流 30 行/秒, 诊断完建议关闭"));
    if (qEnvironmentVariableIntValue("ARTNET_UI_BRIDGE_LOGALL") == 1)
        m_brLogAllRx->setChecked(true);   // 自动化冒烟测试钩子
    rowTop->addWidget(new QLabel(tr("监听 IP:")));
    rowTop->addWidget(m_brListenIp);
    rowTop->addSpacing(10);
    rowTop->addWidget(new QLabel(tr("监听 UDP 端口:")));
    rowTop->addWidget(m_brListenPort);
    rowTop->addSpacing(18);
    rowTop->addWidget(m_brFeedOut);
    rowTop->addSpacing(12);
    rowTop->addWidget(m_brFeedIn);
    rowTop->addStretch();
    rowTop->addWidget(m_brLogAllRx);
    rowTop->addWidget(btnAutoCfg);
    rowTop->addWidget(btnRefresh);
    cfg->addLayout(rowTop);

    // ---- 输出配置表: 8 行 (启用 / 串口 / 起始 Universe / 覆盖域数 / 已发帧数) ----
    auto *tbl = new QGridLayout;
    tbl->setContentsMargins(0, 0, 0, 0);
    tbl->setHorizontalSpacing(10);
    tbl->setVerticalSpacing(6);

    auto makeHead = [](const QString &t) {
        auto *l = new QLabel(t);
        l->setStyleSheet("color:#8fb3d9; font-size:12px;");
        return l;
    };
    tbl->addWidget(makeHead(tr("#")),              0, 0);
    tbl->addWidget(makeHead(tr("启用")),           0, 1);
    tbl->addWidget(makeHead(tr("DMX 输出串口")),   0, 2);
    tbl->addWidget(makeHead(tr("起始 Universe")),  0, 3);
    tbl->addWidget(makeHead(tr("覆盖域数")),       0, 4);
    tbl->addWidget(makeHead(tr("已发帧数")),       0, 5);

    for (int i = 0; i < kArtToDmxOuts; ++i) {
        ArtToDmxOutput &row = m_brOuts[i];
        auto *idx = makeHead(QString::number(i + 1));
        idx->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
        row.chkEnabled = new QCheckBox;
        row.chkEnabled->setChecked(false);    // 默认不启用: 避免下拉框恰好指向某口时被误开 (由配置恢复)
        row.cmbPort = new QComboBox; row.cmbPort->setMinimumWidth(170);
        row.spinStart = new QSpinBox; row.spinStart->setRange(0, 32767); row.spinStart->setValue(i);
        row.spinSpan  = new QSpinBox; row.spinSpan->setRange(1, 8);      row.spinSpan->setValue(1);
        row.lblSent = new QLabel("--");
        row.lblSent->setStyleSheet("color:#00d4ff; font-size:13px; font-weight:bold; font-family:Consolas;");
        tbl->addWidget(idx, i + 1, 0);
        tbl->addWidget(row.chkEnabled, i + 1, 1, Qt::AlignCenter);
        tbl->addWidget(row.cmbPort, i + 1, 2);
        tbl->addWidget(row.spinStart, i + 1, 3);
        tbl->addWidget(row.spinSpan, i + 1, 4);
        tbl->addWidget(row.lblSent, i + 1, 5);
    }
    tbl->setColumnStretch(6, 1);
    cfg->addLayout(tbl);

    m_btnBrToggle = new QPushButton(tr("▶ 开始转换"));
    m_btnBrToggle->setProperty("action", "start");
    m_lblBrState = new QLabel(tr("<span style='color:#8fb3d9'>未启动</span>"));
    auto *rowBtn = new QHBoxLayout;
    rowBtn->setContentsMargins(0, 0, 0, 0);
    rowBtn->addWidget(m_btnBrToggle);
    rowBtn->addSpacing(12);
    rowBtn->addWidget(m_lblBrState);
    rowBtn->addStretch();
    cfg->addLayout(rowBtn);

    root->addWidget(createCard(tr("转换参数"), cfgBody), 0);

    // ---- 转换结果 ----
    auto *statBody = new QWidget;
    auto *st = new QGridLayout(statBody);
    st->setContentsMargins(0, 0, 0, 0);
    st->setHorizontalSpacing(18);
    st->setVerticalSpacing(10);

    auto makeStat = [](const QString &title, QLabel **out, QGridLayout *lay, int row, int col) {
        auto *cap = new QLabel(title);
        cap->setStyleSheet("color:#8fb3d9; font-size:12px;");
        auto *val = new QLabel("--");
        val->setStyleSheet("color:#00d4ff; font-size:18px; font-weight:bold; font-family:Consolas;");
        auto *box = new QVBoxLayout;
        box->setContentsMargins(0, 0, 0, 0);
        box->setSpacing(2);
        box->addWidget(cap);
        box->addWidget(val);
        lay->addLayout(box, row, col);
        *out = val;
    };

    makeStat(tr("接收 Art-Net 帧"), &m_lblBrRxFrames, st, 0, 0);
    makeStat(tr("发送 DMX 帧"),    &m_lblBrTxFrames, st, 0, 1);
    makeStat(tr("丢弃帧"),         &m_lblBrDropped,  st, 0, 2);
    makeStat(tr("最近域"),         &m_lblBrLastUni,  st, 1, 0);
    makeStat(tr("转换延迟"),       &m_lblBrLatency,  st, 1, 1);
    makeStat(tr("CH1"),            &m_lblBrCh1,      st, 1, 2);

    root->addWidget(createCard(tr("转换结果"), statBody), 0);
    root->addStretch();

    // 转换结果统计交给调度器统计组 (仅本页可见时执行)
    addStatTask(page, [this]{
        quint64 totalTx = 0;
        for (int i = 0; i < kArtToDmxOuts; ++i) {
            const quint64 sent = m_brGroup.framesSent(m_brOuts[i].slot);
            totalTx += sent;
            if (m_brOuts[i].lblSent)
                m_brOuts[i].lblSent->setText(m_brOuts[i].slot >= 0 ? QString::number(sent)
                                                                   : QStringLiteral("--"));
        }
        if (m_lblBrRxFrames) m_lblBrRxFrames->setText(QString::number(m_brRxCount));
        if (m_lblBrTxFrames) m_lblBrTxFrames->setText(QString::number(totalTx));
        if (m_lblBrDropped)  m_lblBrDropped->setText(QString::number(m_brDropCount));
        if (m_lblBrLastUni)  m_lblBrLastUni->setText(m_brRxCount ? QString::number(m_brLastUni) : "--");
        if (m_lblBrLatency)  m_lblBrLatency->setText(m_brLastLatencyUs > 0
                                                         ? QString("%1 µs").arg(m_brLastLatencyUs)
                                                         : "--");
        if (m_lblBrCh1)      m_lblBrCh1->setText(m_brLastDmx.size() >= 1
                                                     ? QString::number(uchar(m_brLastDmx.at(0)))
                                                     : "--");
    });

    connect(btnRefresh, &QPushButton::clicked, this, [this]{ refreshArtToDmxPorts(); });
    connect(btnAutoCfg, &QPushButton::clicked, this, [this]{ autoConfigBridgeRows(); });
    connect(m_btnBrToggle, &QPushButton::clicked, this, [this]{
        if (m_brSocket) stopArtToDmx();
        else startArtToDmx();
    });

    refreshArtToDmxPorts();
    if (qEnvironmentVariableIntValue("ARTNET_UI_BRIDGE_AUTOCONFIG") == 1)
        QTimer::singleShot(400, this, [this]{ autoConfigBridgeRows(); });
    if (qEnvironmentVariableIntValue("ARTNET_UI_BRIDGE_AUTOSTART") == 1)
        QTimer::singleShot(700, this, [this]{ startArtToDmx(); });

    return page;
}

// ============================================================
// 页面: Art-Net → COM(CDC) 原始包转发测试
//   监听 ArtDmx 数据报, 把完整原始包 (18 字节头 + Length 字节数据) 直接写入
//   CDC 串口 (8N1), 不生成 BREAK/MAB, 由 CDC 接收端自行解析 ArtDmx.
//   与 Art-Net→DMX512 桥接页相互独立, 可同时运行但需占用不同串口.
// ============================================================
QWidget *ArtNetRecorderMainWindow::buildPageArtToCdc() {
    auto *page = new QWidget();
    auto *root = new QVBoxLayout(page);
    root->setContentsMargins(0, 0, 0, 0);
    root->setSpacing(10);

    auto *hint = new QLabel(tr("Art-Net → COM(CDC) 原始包转发测试 — 监听 ArtDmx 数据报, "
                               "把收到的完整原始包 (18 字节固定头 + Length 字节数据, 整包 20–530) "
                               "原样写入所选 CDC 串口. 串口固定 8N1 (8 数据位 / 1 停止位 / 无校验 / 无流控), "
                               "波特率 9600–921600, 不生成 DMX512 BREAK/MAB; 接收端可自行按 ArtDmx 解析. "
                               "串口可不选: 只要勾选「同时保存 ArtRec 文件」即可纯落盘录制, 或只填 UDP 转发 IP 做镜像转发 "
                               "(三者至少启用一项). "
                               "收到控台 ArtPoll 查询时按标准格式回复 ArtPollReply (可关闭). "
                               "可配置 UDP 转发 IP/端口把收到的原始包镜像到其它主机或组播组 (IP 留空 = 不转发). "
                               "勾选下方选项可把收到的数据接入「实时输入」页、把写出的数据接入「实时输出」页; "
                               "勾选「同时保存 ArtRec 文件」会把收到的原始包逐包写入 .artrec (帧率可选)."));
    hint->setWordWrap(true);
    hint->setStyleSheet("color:#8fb3d9; font-size:12px;");
    root->addWidget(hint);

    auto *cfgBody = new QWidget;
    auto *cfg = new QGridLayout(cfgBody);
    cfg->setContentsMargins(0, 0, 0, 0);
    cfg->setHorizontalSpacing(10);
    cfg->setVerticalSpacing(8);

    m_cdcListenIp = new QLineEdit; m_cdcListenIp->setText("0.0.0.0");
    m_cdcListenIp->setPlaceholderText(tr("0.0.0.0 / 本机 IP / 组播组 239.255.0.0"));
    m_cdcListenIp->setFixedWidth(130);
    m_cdcListenPort = new QSpinBox;
    m_cdcListenPort->setRange(1, 65535);
    m_cdcListenPort->setValue(ArtNet::DEFAULT_PORT);

    m_cdcFwdIp = new QLineEdit;
    m_cdcFwdIp->setPlaceholderText(tr("留空 = 不转发; 例: 192.168.1.50 / 255.255.255.255 / 239.255.0.0"));
    m_cdcFwdIp->setFixedWidth(150);
    m_cdcFwdPort = new QSpinBox;
    m_cdcFwdPort->setRange(1, 65535);
    m_cdcFwdPort->setValue(ArtNet::DEFAULT_PORT);

    m_cdcPort = new QComboBox; m_cdcPort->setMinimumWidth(210);
    m_cdcBaud = new QComboBox;
    for (int b : {9600, 19200, 38400, 57600, 115200, 230400, 460800, 921600})
        m_cdcBaud->addItem(QString::number(b), b);
    m_cdcBaud->setEditable(true);   // 允许直接输入 9600–921600 内的任意波特率
    m_cdcBaud->setValidator(new QIntValidator(9600, 921600, m_cdcBaud));
    m_cdcBaud->setCurrentIndex(m_cdcBaud->findData(115200));   // CDC 常用默认
    m_cdcBaud->setMinimumWidth(110);

    auto *fmtHint = new QLabel(tr("8 数据位 / 1 停止位 / 无校验 / 无流控"));
    fmtHint->setStyleSheet("color:#8fb3d9; font-size:12px;");

    auto *btnRefresh = new QPushButton(tr("刷新串口"));
    btnRefresh->setProperty("action", "tool");

    m_btnCdcToggle = new QPushButton(tr("▶ 开始转发"));
    m_btnCdcToggle->setProperty("action", "start");
    m_lblCdcState = new QLabel(tr("<span style='color:#8fb3d9'>未启动</span>"));

    m_cdcFeedIn = new QCheckBox(tr("接收数据 → 实时输入页"));
    m_cdcFeedIn->setChecked(true);
    m_cdcFeedOut = new QCheckBox(tr("转发数据 → 实时输出页"));
    m_cdcFeedOut->setChecked(true);
    m_cdcReplyPoll = new QCheckBox(tr("收到 ArtPoll 时回复 (标准 ArtPollReply)"));
    m_cdcReplyPoll->setChecked(true);

    // ---- 可选: 同时保存 ArtRec (逐包) ----
    m_cdcSaveFile = new QCheckBox(tr("同时保存 ArtRec 文件"));
    const QString defaultPath =
        QStandardPaths::writableLocation(QStandardPaths::DocumentsLocation)
        + QStringLiteral("/ArtNetCDC_")
        + QDateTime::currentDateTime().toString("yyyyMMdd_HHmmss") + QStringLiteral(".artrec");
    m_cdcFilePath = new QLineEdit(defaultPath);
    m_cdcFilePath->setPlaceholderText(tr("选择 .artrec 保存路径"));
    m_cdcFilePath->setMinimumWidth(320);

    m_cdcFps = new QComboBox;
    for (int fps : {24, 25, 30, 40, 50, 60})
        m_cdcFps->addItem(tr("%1 fps").arg(fps), fps);
    m_cdcFps->setCurrentIndex(m_cdcFps->findData(30));   // 与常规录制默认一致

    auto *btnBrowse = new QPushButton(tr("浏览..."));
    btnBrowse->setProperty("action", "tool");
    connect(btnBrowse, &QPushButton::clicked, this, [this]{
        const QString file = QFileDialog::getSaveFileName(
            this, tr("保存 ArtRec 文件"),
            m_cdcFilePath ? m_cdcFilePath->text() : QString(),
            tr("ArtRec 文件 (*.artrec)"));
        if (!file.isEmpty() && m_cdcFilePath) m_cdcFilePath->setText(file);
    });

    cfg->addWidget(new QLabel(tr("监听 IP:")), 0, 0);
    cfg->addWidget(m_cdcListenIp, 0, 1);
    cfg->addWidget(new QLabel(tr("监听 UDP 端口:")), 0, 2);
    cfg->addWidget(m_cdcListenPort, 0, 3);
    cfg->addWidget(new QLabel(tr("目标 CDC 串口:")), 1, 0);
    cfg->addWidget(m_cdcPort, 1, 1);
    cfg->addWidget(new QLabel(tr("波特率:")), 1, 2);
    cfg->addWidget(m_cdcBaud, 1, 3);
    cfg->addWidget(fmtHint, 1, 4);

    cfg->addWidget(new QLabel(tr("UDP 转发 IP:")), 2, 0);
    cfg->addWidget(m_cdcFwdIp, 2, 1);
    cfg->addWidget(new QLabel(tr("UDP 转发端口:")), 2, 2);
    cfg->addWidget(m_cdcFwdPort, 2, 3);

    auto *rowBtn = new QHBoxLayout;
    rowBtn->setContentsMargins(0, 0, 0, 0);
    rowBtn->addWidget(m_btnCdcToggle);
    rowBtn->addSpacing(12);
    rowBtn->addWidget(m_lblCdcState);
    rowBtn->addStretch();
    rowBtn->addWidget(m_cdcFeedIn);
    rowBtn->addSpacing(10);
    rowBtn->addWidget(m_cdcFeedOut);
    rowBtn->addSpacing(10);
    rowBtn->addWidget(m_cdcReplyPoll);
    rowBtn->addSpacing(10);
    rowBtn->addWidget(btnRefresh);
    cfg->addLayout(rowBtn, 3, 0, 1, 5);

    auto *saveRow = new QHBoxLayout;
    saveRow->setContentsMargins(0, 0, 0, 0);
    saveRow->addWidget(m_cdcSaveFile);
    saveRow->addWidget(m_cdcFilePath, 1);
    saveRow->addWidget(new QLabel(tr("帧率:")));
    saveRow->addWidget(m_cdcFps);
    saveRow->addWidget(btnBrowse);
    cfg->addLayout(saveRow, 4, 0, 1, 5);
    cfg->setColumnStretch(4, 1);

    root->addWidget(createCard(tr("转发参数"), cfgBody), 0);

    // ---- 转发结果 ----
    auto *statBody = new QWidget;
    auto *st = new QGridLayout(statBody);
    st->setContentsMargins(0, 0, 0, 0);
    st->setHorizontalSpacing(18);
    st->setVerticalSpacing(10);

    auto makeStat = [](const QString &title, QLabel **out, QGridLayout *lay, int row, int col) {
        auto *cap = new QLabel(title);
        cap->setStyleSheet("color:#8fb3d9; font-size:12px;");
        auto *val = new QLabel("--");
        val->setStyleSheet("color:#00d4ff; font-size:18px; font-weight:bold; font-family:Consolas;");
        auto *box = new QVBoxLayout;
        box->setContentsMargins(0, 0, 0, 0);
        box->setSpacing(2);
        box->addWidget(cap);
        box->addWidget(val);
        lay->addLayout(box, row, col);
        *out = val;
    };

    makeStat(tr("接收 ArtDmx 包"), &m_lblCdcRx,      st, 0, 0);
    makeStat(tr("写入串口包"),     &m_lblCdcTx,      st, 0, 1);
    makeStat(tr("丢弃包"),         &m_lblCdcDropped, st, 0, 2);
    makeStat(tr("UDP 转发包"),     &m_lblCdcUdpFwd,  st, 0, 3);
    makeStat(tr("ArtPoll 应答"),   &m_lblCdcPoll,    st, 0, 4);
    makeStat(tr("写入字节"),       &m_lblCdcBytes,   st, 1, 0);
    makeStat(tr("最近 Universe"),  &m_lblCdcLastUni, st, 1, 1);
    makeStat(tr("已存 ArtRec 包"), &m_lblCdcSaved,   st, 1, 2);

    root->addWidget(createCard(tr("转发结果"), statBody), 0);
    root->addStretch();

    // ---- 共享转发器: UDP ArtDmx → 原始包写 CDC ----
    m_cdcBridge = new ArtNetCdcBridge(this);
    m_cdcRecorder = new ArtRecPacketRecorder(this);
    connect(m_cdcRecorder, &ArtRecPacketRecorder::errorOccurred, this,
            [this](const QString &message) {
        appendLog(tr("Art-Net→CDC: %1").arg(message), "error");
    });
    connect(m_cdcBridge, &ArtNetCdcBridge::packetReceived, this,
            [this](quint16 uni, int len, const QByteArray &dmx, const QByteArray &rawPacket) {
        Q_UNUSED(len);
        // 先落盘 (勾选保存时), 与实时输入/输出开关无关
        if (m_cdcRecorder && m_cdcRecorder->isRecording())
            m_cdcRecorder->recordPacket(rawPacket, QDateTime::currentMSecsSinceEpoch() * 1000);
        if (!(m_cdcFeedIn && m_cdcFeedIn->isChecked())) return;
        QByteArray channels = dmx;   // 实时输入: 收到的通道数据, 不足 512 补 0
        if (channels.size() < ArtNet::DMX_CHANNEL_COUNT)
            channels.append(ArtNet::DMX_CHANNEL_COUNT - channels.size(), 0);
        feedLiveUniverse(true, uni, channels, QDateTime::currentMSecsSinceEpoch() * 1000);
    });
    connect(m_cdcBridge, &ArtNetCdcBridge::packetForwarded, this,
            [this](quint16 uni, int len, const QByteArray &dmx) {
        m_cdcLastUni = uni;
        if (m_lblCdcLastUni)
            m_lblCdcLastUni->setText(QString("u%1 / %2B").arg(uni).arg(len));
        if (!(m_cdcFeedOut && m_cdcFeedOut->isChecked())) return;
        QByteArray channels = dmx;   // 实时输出: 实际写入串口的通道数据
        if (channels.size() < ArtNet::DMX_CHANNEL_COUNT)
            channels.append(ArtNet::DMX_CHANNEL_COUNT - channels.size(), 0);
        feedLiveUniverse(false, uni, channels, QDateTime::currentMSecsSinceEpoch() * 1000);
    });
    connect(m_cdcBridge, &ArtNetCdcBridge::packetDropped, this, [this](const QString &reason) {
        const qint64 now = QDateTime::currentMSecsSinceEpoch();
        if (reason == m_cdcDropReason && now - m_cdcDropLogMs < 1000) return;   // 同类限流 1 行/秒
        m_cdcDropLogMs = now;
        m_cdcDropReason = reason;
        appendLog(tr("Art-Net→CDC: 丢弃 %1").arg(reason), "warn");
    });
    connect(m_cdcBridge, &ArtNetCdcBridge::errorOccurred, this, [this](const QString &message) {
        appendLog(tr("Art-Net→CDC: %1").arg(message), "error");
    });
    connect(m_cdcBridge, &ArtNetCdcBridge::statusChanged, this, [this](const QString &status) {
        if (m_lblCdcState)
            m_lblCdcState->setText(QString("<span style='color:#00d4ff'>%1</span>")
                                       .arg(status.toHtmlEscaped()));
        appendLog(tr("Art-Net→CDC: %1").arg(status), "info");
    });

    // 每 300ms 刷新计数 (与其它测试页统计任务同一机制, 与当前页是否可见无关)
    addStatTask(page, [this]{
        if (!m_cdcBridge) return;
        if (m_lblCdcRx)      m_lblCdcRx->setText(QString::number(m_cdcBridge->packetsReceived()));
        if (m_lblCdcTx)      m_lblCdcTx->setText(QString::number(m_cdcBridge->packetsForwarded()));
        if (m_lblCdcDropped) m_lblCdcDropped->setText(QString::number(m_cdcBridge->packetsDropped()));
        if (m_lblCdcUdpFwd)  m_lblCdcUdpFwd->setText(QString::number(m_cdcBridge->udpForwarded()));
        if (m_lblCdcPoll)    m_lblCdcPoll->setText(QString::number(m_cdcBridge->pollReplies()));
        if (m_lblCdcBytes)   m_lblCdcBytes->setText(QString::number(m_cdcBridge->bytesForwarded()));
        if (m_lblCdcSaved)
            m_lblCdcSaved->setText(QString::number(m_cdcRecorder ? m_cdcRecorder->packetsWritten() : 0));
    });

    connect(btnRefresh, &QPushButton::clicked, this, [this]{ refreshCdcPorts(); });
    connect(m_btnCdcToggle, &QPushButton::clicked, this, [this]{
        if (m_cdcBridge && m_cdcBridge->isRunning()) stopArtToCdc();
        else startArtToCdc();
    });

    refreshCdcPorts();
    return page;
}

void ArtNetRecorderMainWindow::refreshCdcPorts() {
    if (!m_cdcPort) return;
    const QString keep = m_cdcPort->currentData().toString();
    m_cdcPort->clear();
    for (const QSerialPortInfo &pi : QSerialPortInfo::availablePorts()) {
        m_cdcPort->addItem(pi.portName() + (pi.description().isEmpty()
                                                ? QString()
                                                : "  (" + pi.description() + ")"),
                           pi.portName());
    }
    if (m_cdcPort->count() == 0)
        m_cdcPort->addItem(tr("(无可用串口)"), QString());
    const int idx = m_cdcPort->findData(keep);
    if (idx >= 0) m_cdcPort->setCurrentIndex(idx);
}

void ArtNetRecorderMainWindow::startArtToCdc() {
    stopArtToCdc();
    if (!m_cdcBridge) return;

    const QString portName = m_cdcPort ? m_cdcPort->currentData().toString() : QString();
    const bool saveFile = m_cdcSaveFile && m_cdcSaveFile->isChecked();
    const QString fwdIp = m_cdcFwdIp ? m_cdcFwdIp->text().trimmed() : QString();

    // 串口可选: 串口 / UDP 转发 / 保存文件 至少启用一项
    if (portName.isEmpty() && fwdIp.isEmpty() && !saveFile) {
        appendLog(tr("Art-Net→CDC: 请选择目标 CDC 串口, 或设置 UDP 转发 IP, "
                     "或勾选「同时保存 ArtRec 文件」(三者至少一项)"), "warn");
        return;
    }

    ArtNetCdcBridge::Config cfg;
    cfg.comPort = portName;   // 可为空 = 不写串口

    if (!portName.isEmpty()) {
        bool baudOk = false;
        const int baud = m_cdcBaud ? m_cdcBaud->currentText().trimmed().toInt(&baudOk) : 0;
        if (!baudOk || baud < 9600 || baud > 921600) {
            appendLog(tr("Art-Net→CDC: 波特率需在 9600–921600 之间"), "warn");
            return;
        }
        cfg.baudRate = baud;
    }

    cfg.listenPort = quint16(m_cdcListenPort ? m_cdcListenPort->value() : ArtNet::DEFAULT_PORT);
    cfg.listenAddress = m_cdcListenIp ? m_cdcListenIp->text().trimmed() : QStringLiteral("0.0.0.0");

    // 可选 UDP 镜像转发: IP 留空 = 不转发
    cfg.udpForwardAddress = m_cdcFwdIp ? m_cdcFwdIp->text().trimmed() : QString();
    cfg.udpForwardPort = quint16(m_cdcFwdPort ? m_cdcFwdPort->value() : 0);

    // ArtPoll 标准应答开关
    cfg.replyPoll = !m_cdcReplyPoll || m_cdcReplyPoll->isChecked();

    m_cdcLastUni = 0;
    m_cdcDropReason.clear();
    if (m_lblCdcLastUni) m_lblCdcLastUni->setText("--");
    if (!m_cdcBridge->start(cfg)) return;   // 失败原因经 errorOccurred/statusChanged 记录

    // 可选: 同时把收到的原始 ArtDmx 包逐包保存为 ArtRec
    if (m_cdcSaveFile && m_cdcSaveFile->isChecked()) {
        const QString filePath = m_cdcFilePath ? m_cdcFilePath->text().trimmed() : QString();
        const int fps = m_cdcFps ? m_cdcFps->currentData().toInt() : 30;
        if (filePath.isEmpty()) {
            appendLog(tr("Art-Net→CDC: 已勾选保存 ArtRec, 但未指定文件路径"), "warn");
            m_cdcBridge->stop();
            return;
        }
        if (!m_cdcRecorder || !m_cdcRecorder->start(filePath, fps)) {
            appendLog(tr("Art-Net→CDC: 保存 ArtRec 启动失败, 已停止转发"), "error");
            m_cdcBridge->stop();
            return;
        }
        appendLog(tr("Art-Net→CDC: 开始保存 ArtRec (%1 fps) → %2")
                      .arg(fps).arg(QDir::toNativeSeparators(filePath)), "info");
    }

    if (m_btnCdcToggle) {
        m_btnCdcToggle->setText(tr("■ 停止转发"));
        m_btnCdcToggle->setProperty("action", "stop");
        m_btnCdcToggle->style()->unpolish(m_btnCdcToggle);
        m_btnCdcToggle->style()->polish(m_btnCdcToggle);
    }
}

void ArtNetRecorderMainWindow::stopArtToCdc() {
    if (m_cdcBridge) m_cdcBridge->stop();
    if (m_cdcRecorder && m_cdcRecorder->isRecording()) {
        const qint64 saved = m_cdcRecorder->packetsWritten();
        const qint64 skipped = m_cdcRecorder->packetsSkipped();
        const QString path = m_cdcRecorder->filePath();
        m_cdcRecorder->stop();
        appendLog(tr("Art-Net→CDC: ArtRec 已保存 %1 包, 跳过 %2 包 → %3")
                      .arg(saved).arg(skipped).arg(QDir::toNativeSeparators(path)), "info");
    }
    if (m_btnCdcToggle) {
        m_btnCdcToggle->setText(tr("▶ 开始转发"));
        m_btnCdcToggle->setProperty("action", "start");
        m_btnCdcToggle->style()->unpolish(m_btnCdcToggle);
        m_btnCdcToggle->style()->polish(m_btnCdcToggle);
    }
    if (m_lblCdcState)
        m_lblCdcState->setText(tr("<span style='color:#8fb3d9'>未启动</span>"));
}

// ============================================================
// 页面: sACN (E1.31) → DMX512 转换测试
//   接收 ANSI E1.31 sACN 数据包 (UDP 5568, 组播 239.255.<net>.<uni>, 亦收单播/广播),
//   按 8 路输出的域段映射转成 DMX512 串口帧发出. 结构与 Art-Net→DMX 页同构.
// ============================================================
// E1.31 收包解析: 校验 ACN 包头, 取出 Universe 与 512 通道.
// 包头: [4..15] "ASC-E1.17\0\0\0" 标识, [18..21] Root Vector=0x04, [40..43] Framing
// Vector=0x02, [108] Priority, [113] Sequence, [115..116] Universe (大端), [119] DMP
// Vector=0x02. 兼容两种 DMP 布局:
//   标准 E1.31: [120]=0xA1 地址类型, [126..127] propertyCount (起始码+槽数 512/513),
//               [128] 起始码 0x00, 通道自 [129] 起 (长度 propertyCount-1);
//   简化布局 (与本机 sACN 测试页 buildE131Packet/SacnSourceImpl 一致, 自环互操作):
//               [120] 起始码 0x00, 通道自 [121] 起.
static bool decodeSacnDdp(const QByteArray &pkt, quint16 *universe, QByteArray *dmx, quint8 *seqOut) {
    if (pkt.size() < 126) return false;
    const auto *d = reinterpret_cast<const uchar*>(pkt.constData());
    if (std::memcmp(d + 4, "ASC-E1.17", 9) != 0) return false;              // ACN Packet Identifier
    if (d[21] != 0x04 || d[43] != 0x02 || d[119] != 0x02) return false;      // Root/Framing/DMP Vector
    int offset = 0, len = 0;
    if (d[120] == 0xA1) {
        // 标准 E1.31 DMP 层
        if (pkt.size() < 130 || d[128] != 0x00) return false;                // 仅处理 DMX 起始码 0x00
        const int count = (d[126] << 8) | d[127];                            // propertyCount (大端)
        offset = 129; len = qBound(0, count - 1, 512);
    } else if (d[120] == 0x00) {
        // 简化布局: 起始码紧跟通道数据, DMP 长度字段含起始码
        const int dmpLen = ((d[117] & 0x0F) << 8) | d[118];
        offset = 121; len = qBound(0, dmpLen - 1, 512);
    } else {
        return false;
    }
    len = qMin(len, pkt.size() - offset);
    QByteArray ch = pkt.mid(offset, qMax(0, len));
    if (ch.size() < 512) ch.append(QByteArray(512 - ch.size(), 0));
    *universe = quint16((d[115] << 8) | d[116]);
    *dmx = ch;
    if (seqOut) *seqOut = d[113];
    return true;
}

void ArtNetRecorderMainWindow::refreshSacnToDmxPorts() {
    // 一次枚举, 刷新全部 8 行的串口下拉, 尽量保留各行已选项
    QStringList keeps;
    for (int i = 0; i < kSacnToDmxOuts; ++i)
        keeps << (m_sbrOuts[i].cmbPort ? m_sbrOuts[i].cmbPort->currentData().toString()
                                       : QString());
    const auto ports = QSerialPortInfo::availablePorts();
    for (int i = 0; i < kSacnToDmxOuts; ++i) {
        QComboBox *cmb = m_sbrOuts[i].cmbPort;
        if (!cmb) continue;
        cmb->clear();
        for (const QSerialPortInfo &pi : ports) {
            cmb->addItem(pi.portName() + (pi.description().isEmpty()
                                              ? QString()
                                              : "  (" + pi.description() + ")"),
                         pi.portName());
        }
        if (cmb->count() == 0)
            cmb->addItem(tr("(无可用串口)"), QString());
        const int idx = cmb->findData(keeps.at(i));
        if (idx >= 0) cmb->setCurrentIndex(idx);
    }
}

void ArtNetRecorderMainWindow::startSacnToDmx() {
    stopSacnToDmx();
    if (!m_sbrListenPort) return;

    // 多线程绝对时刻同步发送组 (同 Art→DMX 页): 每个"启用且选了串口"的行对应一个 worker
    // 线程, 全部端口在同一绝对时刻 (QPC) 齐发 BREAK; 单口打开失败只记日志, 不影响其余行
    QStringList syncNames;
    QStringList usedPorts;   // 一个串口只能被一个 worker 独占, 多行选同一口会"拒绝访问"
    for (int i = 0; i < kSacnToDmxOuts; ++i) {
        SacnToDmxOutput &row = m_sbrOuts[i];
        row.slot = -1;
        const QString portName = (row.chkEnabled && row.chkEnabled->isChecked() && row.cmbPort)
                                     ? row.cmbPort->currentData().toString() : QString();
        if (row.chkEnabled && row.chkEnabled->isChecked() && portName.isEmpty())
            appendLog(tr("sACN→DMX: 输出 %1 已启用但未选择串口").arg(i + 1), "warn");
        if (!portName.isEmpty() && usedPorts.contains(portName)) {
            appendLog(tr("sACN→DMX: 输出 %1 与其他行重复使用串口 %2, 已跳过该行 "
                         "(一个串口只能接一路 DMX 线, 请为多行选择不同串口)")
                          .arg(i + 1).arg(portName), "warn");
            syncNames << QString();
            continue;
        }
        if (!portName.isEmpty())
            usedPorts << portName;
        syncNames << portName;
    }
    // 串口输出格式: 下拉 0=自动检测 USB 芯片, 1..3 = breakMode 0..2 (同 NPU→DMX 页)
    int sbrBm = m_sbrBreakMode ? m_sbrBreakMode->currentIndex() - 1 : 0;
    if (sbrBm < 0) {
        static const char *kBmNames[3] = { "串口 Break", "波特率模拟", "不发送 Break" };
        int first = -1;
        for (int i = 0; i < kSacnToDmxOuts; ++i) {
            SacnToDmxOutput &row = m_sbrOuts[i];
            if (!row.chkEnabled || !row.chkEnabled->isChecked() || !row.cmbPort) continue;
            const QString pn = row.cmbPort->currentData().toString();
            if (pn.isEmpty()) continue;
            int sug = 1;
            const QString chip = Dmx512Sender::detectUsbChip(pn, &sug);
            appendLog(tr("sACN→DMX: 芯片检测 %1 = %2 → %3").arg(pn, chip, kBmNames[sug]), "info");
            if (first < 0) first = sug;
            else if (sug != first)
                appendLog(tr("sACN→DMX: 各串口芯片建议不一致, 统一采用 %1 (%2)")
                              .arg(kBmNames[first], pn), "warn");
        }
        sbrBm = first < 0 ? 0 : first;
    }
    // 黑匣子取证: 记录启动瞬间实际会打开哪些行/端口 (只有勾选"启用"的行才出现在这里)
    {
        QString s;
        for (int i = 0; i < kSacnToDmxOuts; ++i) {
            if (!syncNames[i].isEmpty())
                s += QString("行%1=%2 域%3×%4; ").arg(i + 1).arg(syncNames[i])
                         .arg(m_sbrOuts[i].spinStart->value()).arg(m_sbrOuts[i].spinSpan->value());
        }
        LOG_INFO(QString("[sACN桥接启动 黑匣子] Break方式=%1 将打开: %2")
                     .arg(sbrBm).arg(s.isEmpty() ? tr("(无启用行)") : s.trimmed()));
    }
    const QStringList syncFailed = m_sbrGroup.start(syncNames, 250000, sbrBm);
    int opened = 0;
    QStringList openedDesc;
    for (int i = 0; i < kSacnToDmxOuts; ++i) {
        if (syncNames[i].isEmpty() || syncFailed.contains(syncNames[i])) {
            if (!syncNames[i].isEmpty() && syncFailed.contains(syncNames[i]))
                appendLog(tr("sACN→DMX: 打开串口 %1 失败 (输出 %2) — 端口被占用: "
                             "检查 DMX512 测试页或其他桥接页是否正在用同一串口")
                              .arg(syncNames[i]).arg(i + 1), "error");
            continue;
        }
        m_sbrOuts[i].slot = i;
        ++opened;
        openedDesc << tr("输出%1 %2 域%3起×%4")
                      .arg(i + 1).arg(syncNames[i])
                      .arg(m_sbrOuts[i].spinStart->value()).arg(m_sbrOuts[i].spinSpan->value());
    }
    if (opened == 0) {
        appendLog(tr("sACN→DMX: 没有成功打开的 DMX 输出串口, 请检查启用行与端口选择"), "error");
        m_sbrGroup.stop();
        return;
    }

    m_sbrSocket = new QUdpSocket(this);
    const quint16 port = quint16(m_sbrListenPort->value());
    QHostAddress bindAddr = QHostAddress::AnyIPv4;
    QHostAddress joinGroup;   // 非空 = 监听 IP 填的是组播组地址
    const QString ipText = m_sbrListenIp ? m_sbrListenIp->text().trimmed() : QString();
    if (!ipText.isEmpty() && ipText != QLatin1String("0.0.0.0")) {
        QHostAddress specific(ipText);
        if (specific.isNull()) {
            appendLog(tr("sACN→DMX: 监听 IP 无效: %1").arg(ipText), "error");
            stopSacnToDmx();
            return;
        }
        const quint8 firstOctet = quint8(specific.toIPv4Address() >> 24);
        if (firstOctet >= 224 && firstOctet <= 239) {
            joinGroup = specific;   // 组播组地址: 绑 Any + 加组, 只收发往该组的包
        } else {
            bindAddr = specific;    // 网卡单播 IP: 收往该地址的单播/广播包
        }
    }
    if (!m_sbrSocket->bind(bindAddr, port,
                           QUdpSocket::ShareAddress | QUdpSocket::ReuseAddressHint)) {
        appendLog(tr("sACN→DMX: 绑定 UDP %1:%2 失败 (%3)")
                      .arg(bindAddr.toString()).arg(port).arg(m_sbrSocket->errorString()),
                  "error");
        m_sbrSocket->deleteLater(); m_sbrSocket = nullptr;
        stopSacnToDmx();
        return;
    }
    // sACN 每个 Universe 一个组播组 239.255.(uni>>8).(uni&0xFF), 与 Art-Net 固定组不同:
    // 监听 IP 指定组播组时只加该组; 否则按"启用行"的 Universe 段逐域加组 (bind 通收 +
    // 解析后按域路由过滤), 一段都没启用时兜底加 Universe 1 组; 单播/广播到 5568 直接可收
    {
        QList<QHostAddress> groups;
        if (!joinGroup.isNull()) {
            groups << joinGroup;
        } else {
            for (int i = 0; i < kSacnToDmxOuts; ++i) {
                const SacnToDmxOutput &row = m_sbrOuts[i];
                if (!row.chkEnabled || !row.chkEnabled->isChecked() || !row.spinStart) continue;
                const int start = row.spinStart->value();
                const int span  = row.spinSpan ? row.spinSpan->value() : 1;
                for (int u = start; u < start + span; ++u)
                    if (u >= 0 && u <= 63999) groups << sacnMulticastAddress(quint16(u));
            }
            if (groups.isEmpty()) groups << sacnMulticastAddress(1);
        }
        // 绑定指定网卡 IP 时在该接口上加组 (同 Art 页逻辑)
        QNetworkInterface iface;
        if (bindAddr != QHostAddress::AnyIPv4) {
            const QList<QNetworkInterface> ifaces = QNetworkInterface::allInterfaces();
            for (const QNetworkInterface &ni : ifaces) {
                const bool hit = std::any_of(ni.addressEntries().constBegin(),
                                             ni.addressEntries().constEnd(),
                                             [&bindAddr](const QNetworkAddressEntry &e) {
                                                 return e.ip() == bindAddr;
                                             });
                if (hit) { iface = ni; break; }
            }
        }
        int okCnt = 0;
        for (const QHostAddress &g : groups) {
            const bool joined = iface.isValid() ? m_sbrSocket->joinMulticastGroup(g, iface)
                                                : m_sbrSocket->joinMulticastGroup(g);
            if (joined) ++okCnt;
        }
        appendLog(okCnt > 0
            ? tr("sACN→DMX: 已监听 %1:%2, 加入 %3/%4 个组播组 (单播/广播亦可收)")
                  .arg(bindAddr.toString()).arg(port).arg(okCnt).arg(groups.size())
            : tr("sACN→DMX: 已监听 %1:%2, 但组播组加入全部失败 (仅收单播/广播)")
                  .arg(bindAddr.toString()).arg(port),
            okCnt > 0 ? "info" : "warn");
    }
    connect(m_sbrSocket, &QUdpSocket::readyRead, this, [this]{ onSacnToDmxDatagram(); });

    // 统一发送节拍: 与网络包到达解耦, 每 tick 批量非阻塞写全部脏端口,
    // 使各路 BREAK 起始偏差控制在一帧写入耗时内, 而非串行 flush 的逐路累加
    if (!m_sbrTickTimer) {
        m_sbrTickTimer = new QTimer(this);
        connect(m_sbrTickTimer, &QTimer::timeout, this, [this]{ tickSacnToDmxBatch(); });
    }
    m_sbrTickTimer->start(23);   // ~43Hz, 大于 DMX 帧时长 20.7ms 留余量

    m_sbrRxCount = m_sbrDropCount = 0;
    m_sbrLastLatencyUs = 0;
    m_sbrLastUni = 0;
    m_sbrLastDmx.clear();
    m_sbrLoggedUnis.clear();
    m_sbrDropUnis.clear();
    for (int i = 0; i < kSacnToDmxOuts; ++i) {
        m_sbrOuts[i].dirty = false;
        m_sbrOuts[i].frame.clear();
        m_sbrOuts[i].arrivedUs = 0;
    }

    m_btnSbrToggle->setText(tr("■ 停止转换"));
    m_lblSbrState->setText(tr("<span style='color:#00e676'>转换中</span> "
                              "<span style='color:#8fb3d9'>UDP %1 · %2 路串口输出</span>")
                               .arg(port).arg(opened));
    appendLog(tr("sACN→DMX: 已开始 UDP %1 → %2 路串口 (250000 8N2): %3")
                  .arg(port).arg(opened).arg(openedDesc.join(", ")), "info");
}

void ArtNetRecorderMainWindow::stopSacnToDmx() {
    if (m_sbrTickTimer) m_sbrTickTimer->stop();
    m_sbrGroup.stop();
    if (m_sbrSocket) {
        m_sbrSocket->close();
        m_sbrSocket->deleteLater();
        m_sbrSocket = nullptr;
    }
    for (int i = 0; i < kSacnToDmxOuts; ++i) {
        m_sbrOuts[i].slot = -1;
        m_sbrOuts[i].dirty = false;
        m_sbrOuts[i].frame.clear();
    }
    if (m_btnSbrToggle) m_btnSbrToggle->setText(tr("▶ 开始转换"));
    if (m_lblSbrState)
        m_lblSbrState->setText(tr("<span style='color:#8fb3d9'>未启动</span>"));
}

void ArtNetRecorderMainWindow::onSacnToDmxDatagram() {
    if (!m_sbrSocket) return;

    while (m_sbrSocket->hasPendingDatagrams()) {
        const qint64 sz = m_sbrSocket->pendingDatagramSize();
        if (sz <= 0) break;
        QByteArray data;
        data.resize(int(sz));
        const qint64 recvUs = QDateTime::currentMSecsSinceEpoch() * 1000;
        QHostAddress sender;
        quint16 senderPort = 0;
        if (m_sbrSocket->readDatagram(data.data(), data.size(), &sender, &senderPort) < 0) break;

        // 「记录入包」开关: 每个 UDP 数据报都打印原始 HEX (含非 E1.31/畸形包),
        // 限流 30 行/秒, 超出计数汇总, 避免 44 包/秒刷屏
        if (m_sbrLogAllRx && m_sbrLogAllRx->isChecked()) {
            const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
            if (nowMs - m_sbrRxLogWinMs >= 1000) {
                if (m_sbrRxLogSuppressed > 0)
                    LOG_INFO(QString("[sACN入包] 本秒另有限流抑制的 %1 个包未打印").arg(m_sbrRxLogSuppressed));
                m_sbrRxLogWinMs = nowMs;
                m_sbrRxLogThisSec = 0;
                m_sbrRxLogSuppressed = 0;
            }
            if (m_sbrRxLogThisSec < 30) {
                ++m_sbrRxLogThisSec;
                const int hxLen = qMin<int>(data.size(), 20);
                QString hex = QString(data.left(hxLen).toHex(' ')).toUpper();
                if (data.size() > hxLen) hex += " ...";
                const QString op = data.size() >= 117
                    ? QString("uni=%1").arg(quint16((uchar(data.at(115)) << 8) | uchar(data.at(116))))
                    : QString("短包");
                LOG_INFO(QString("[sACN入包] %1B ← %2:%3 %4 | %5")
                             .arg(data.size()).arg(sender.toString()).arg(senderPort).arg(op).arg(hex));
            } else {
                ++m_sbrRxLogSuppressed;
            }
        }

        quint16 uni = 0;
        quint8  seq = 0;
        QByteArray dmx;
        if (!decodeSacnDdp(data, &uni, &dmx, &seq)) { ++m_sbrDropCount; continue; }

        m_sbrRxCount++;
        m_sbrLastUni = uni;

        // 真机调试: 出现新 Universe 时输出一次解码结果 (每个域仅记录一次)
        if (!m_sbrLoggedUnis.contains(uni)) {
            m_sbrLoggedUnis.insert(uni);
            LOG_INFO(QString("[sACN桥接] 收到 Universe=%1 (组播 %2) seq=%3 priority=%4")
                         .arg(uni).arg(sacnMulticastAddress(uni).toString())
                         .arg(seq).arg(uchar(data.at(108))));
        }

        m_sbrLastDmx = dmx;

        // 勾选「接收数据 → 实时输入页」时, 收到的帧按原始 Universe 送入实时输入监视
        // (放在路由之前: 未匹配任何串口段的帧也能看到)
        if (m_sbrFeedIn && m_sbrFeedIn->isChecked())
            feedLiveUniverse(true, uni, m_sbrLastDmx, recvUs);

        // 路由: 第一个 启用 && 同步槽位已打开 && universe ∈ [起始, 起始+覆盖数) 的行;
        // 只更新该行的帧缓存并置脏, 实际发送交给统一节拍 tickSacnToDmxBatch
        int targetIdx = -1;
        for (int i = 0; i < kSacnToDmxOuts; ++i) {
            SacnToDmxOutput &row = m_sbrOuts[i];
            if (!row.chkEnabled || !row.chkEnabled->isChecked()
                || row.slot < 0 || !m_sbrGroup.isOpen(row.slot)) continue;
            const int start = row.spinStart ? row.spinStart->value() : 0;
            const int span  = row.spinSpan  ? row.spinSpan->value()  : 1;
            if (int(uni) >= start && int(uni) < start + span) { targetIdx = i; break; }
        }
        if (targetIdx < 0) {
            ++m_sbrDropCount;
            // 诊断: 每个被丢弃的 Universe 只提示一次, 便于定位串口段配置缺口
            if (!m_sbrDropUnis.contains(uni)) {
                m_sbrDropUnis.insert(uni);
                LOG_INFO(QString("[sACN桥接] Universe=%1 未匹配任何启用的串口段, 帧被丢弃 (检查起始域/覆盖数或串口是否已打开)")
                             .arg(uni));
            }
            continue;
        }

        SacnToDmxOutput &row = m_sbrOuts[targetIdx];
        row.frame = m_sbrLastDmx;
        row.dirty = true;
        row.arrivedUs = recvUs;
        if (m_sbrFeedOut && m_sbrFeedOut->isChecked())
            feedLiveUniverse(false, uni, m_sbrLastDmx, recvUs);
    }
}

// 统一节拍批量发送: 同 Art→DMX 页, 全部槽位的最新帧缓存一次性提交给同步发送组,
// 各端口 worker 线程自旋等待到同一绝对时刻 (QPC) 齐发 BREAK
void ArtNetRecorderMainWindow::tickSacnToDmxBatch() {
    if (!m_sbrGroup.isRunning()) return;
    QVector<QByteArray> frames(m_sbrGroup.count());
    const qint64 nowUs = QDateTime::currentMSecsSinceEpoch() * 1000;
    for (int i = 0; i < kSacnToDmxOuts; ++i) {
        SacnToDmxOutput &row = m_sbrOuts[i];
        if (row.slot < 0) continue;
        frames[row.slot] = row.frame;   // 空缓存 = 发全零帧, 保持 DMX 连续刷新
        if (row.dirty) {
            m_sbrLastLatencyUs = nowUs - row.arrivedUs;
            row.dirty = false;
        }
    }
    m_sbrGroup.commit(frames, DmxSyncGroup::nowUs() + kDmxSyncLeadUs);

    // 黑匣子发送日志: 每 2 秒输出各打开槽位的 端口/域/帧数(增量)/帧长/HEX 前缀
    static QElapsedTimer sbrTxLogClock;
    static QVector<qint64> sbrTxPrev;
    if (!sbrTxLogClock.isValid()) {
        sbrTxLogClock.start();
    } else if (sbrTxLogClock.elapsed() >= 2000) {
        sbrTxLogClock.restart();
        sbrTxPrev.resize(m_sbrGroup.count());
        QString s;
        for (int i = 0; i < kSacnToDmxOuts; ++i) {
            const int slot = m_sbrOuts[i].slot;
            if (slot < 0 || !m_sbrGroup.isOpen(slot)) continue;
            const qint64 cur = m_sbrGroup.framesSent(slot);
            const qint64 dlt = cur - sbrTxPrev.value(slot);
            sbrTxPrev[slot] = cur;
            QString hex;
            const QByteArray &fr = m_sbrOuts[i].frame;
            for (int k = 0; k < qMin(12, fr.size()); ++k)
                hex += QString(" %1").arg(static_cast<quint8>(fr[k]), 2, 16, QChar('0')).toUpper();
            s += QString("port=%1 uni=%2 frames=%3(+%4) len=%5 hex=%6 | ")
                    .arg(m_sbrOuts[i].cmbPort->currentText())
                    .arg(m_sbrOuts[i].spinStart->value())
                    .arg(cur).arg(dlt).arg(fr.size()).arg(hex.trimmed());
        }
        if (!s.isEmpty())
            LOG_INFO(QString("[sACN-DMX-Tx 黑匣子] %1").arg(s.left(s.size() - 2)));
    }
}

// 回环自测: 无外部 sACN 源时, 向 127.0.0.1:5568 自发一帧合法 E1.31 包
// (Universe = 首个启用行的起始域, CH1=255), 验证接收解析/域段路由/串口发送全链路;
// 用独立临时 socket 发送 (接收 socket 收不到自己发出的包)
void ArtNetRecorderMainWindow::sendSacnLoopbackTest() {
    quint16 uni = 1;
    for (int i = 0; i < kSacnToDmxOuts; ++i) {
        const SacnToDmxOutput &row = m_sbrOuts[i];
        if (row.chkEnabled && row.chkEnabled->isChecked() && row.spinStart) {
            uni = quint16(row.spinStart->value());
            break;
        }
    }
    if (m_sbrCid.size() != 16) m_sbrCid = makeTestCid();
    QByteArray dmx(512, 0);
    dmx[0] = char(255);
    const quint16 port = quint16(m_sbrListenPort ? m_sbrListenPort->value() : 5568);
    const QByteArray pkt = buildE131Packet(uni, dmx, m_sbrCid, 100, m_sbrTestSeq++, 0x00);
    QUdpSocket tx;
    const qint64 sent = tx.writeDatagram(pkt, QHostAddress(QHostAddress::LocalHost), port);
    if (sent <= 0) {
        appendLog(tr("sACN→DMX: 回环测试包发送失败 (%1)").arg(tx.errorString()), "error");
        return;
    }
    appendLog(tr("sACN→DMX: 已发送回环测试包 → 127.0.0.1:%1, Universe=%2, CH1=255%3")
                  .arg(port).arg(uni)
                  .arg(m_sbrSocket ? QString()
                                   : tr(" (桥接未启动, 开始转换后才会走串口)")),
              "info");
}

QWidget *ArtNetRecorderMainWindow::buildPageSacnToDmx() {
    auto *page = new QWidget();
    auto *root = new QVBoxLayout(page);
    root->setContentsMargins(0, 0, 0, 0);
    root->setSpacing(10);

    auto *hint = new QLabel(tr("sACN (E1.31) → DMX512 转换测试 — 监听 UDP 5568 上的 E1.31 数据包 "
                               "(组播 239.255.<net>.<uni> 每域一组, 启动时按启用行的域段自动加组; "
                               "单播/广播到 5568 亦可直接接收), 支持最多 8 路 DMX 串口输出; "
                               "每行按「起始 Universe (1..63999) + 覆盖域数」划分域段, 收到帧后路由到"
                               "第一个匹配段所属串口 (同一帧只发一路, 不匹配任何启用段的帧计入丢弃). "
                               "发送采用多线程绝对时刻同步模式: 收包只更新各串口帧缓存, 23ms 定时器 "
                               "(~43Hz) 统一提交目标时刻, 每口独立 worker 线程自旋到同一 QPC 时刻齐发 "
                               "BREAK, 与网络包到达时刻解耦. BREAK/MAB 由发送器按 250000 8N2 标准自动"
                               "处理. 无外部源时可用「发送测试 sACN 包」自环验证, 或配合本机「sACN 测试」页."));
    hint->setWordWrap(true);
    hint->setStyleSheet("color:#8fb3d9; font-size:12px;");
    root->addWidget(hint);

    auto *cfgBody = new QWidget;
    auto *cfg = new QVBoxLayout(cfgBody);
    cfg->setContentsMargins(0, 0, 0, 0);
    cfg->setSpacing(8);

    // ---- 顶部: 监听端口 / 串口输出格式 / 输出选项 / 刷新 ----
    auto *rowTop = new QHBoxLayout;
    rowTop->setContentsMargins(0, 0, 0, 0);
    m_sbrListenIp = new QLineEdit; m_sbrListenIp->setText("0.0.0.0");
    m_sbrListenIp->setPlaceholderText(tr("0.0.0.0 / 本机 IP / 组播组 239.255.x.x"));
    m_sbrListenIp->setToolTip(tr("接收 sACN 包的本地监听地址:<br>"
        "0.0.0.0 = 所有网卡 (单播+广播, 并按启用行的域自动加入对应组播组)<br>"
        "本机网卡 IP = 只收发往该地址的单播包<br>"
        "239.x.x.x = 组播组地址, 只收发往该组的组播包 (universe→组: 239.255.(uni>>8).(uni&0xFF))<br>"
        "修改后需重启桥接生效"));
    m_sbrListenIp->setFixedWidth(120);
    m_sbrListenPort = new QSpinBox; m_sbrListenPort->setRange(1, 65535); m_sbrListenPort->setValue(5568);
    m_sbrListenPort->setToolTip(tr("sACN/E1.31 标准端口 5568; 改端口只能收单播/广播, 组播由发送端固定发往 5568"));
    m_sbrBreakMode = new QComboBox;
    m_sbrBreakMode->addItem(tr("自动 (检测 USB 芯片)"));
    m_sbrBreakMode->addItem(tr("串口 Break（标准 DMX 接口）"));
    m_sbrBreakMode->addItem(tr("波特率模拟（普通 RS485）"));
    m_sbrBreakMode->addItem(tr("不发送 Break"));
    m_sbrBreakMode->setToolTip(tr("DMX 串口输出帧的 BREAK 生成方式:\n"
                                  "自动: 按各启用串口的 USB VID/PID 识别芯片并选择模式 — "
                                  "FTDI/CP210x 用硬件 Break, CH340/PL2303/未知用波特率模拟 (检测结果逐口写入日志);\n"
                                  "串口 Break: EscapeCommFunction SETBREAK, 标准 DMX 接口/USB-DMX 界面盒;\n"
                                  "波特率模拟: 切 57600 发 1 字节 0x00 产生约 156µs 低电平再切回 250000, 普通 USB-RS485 芯片;\n"
                                  "不发送 Break: 直接发起始码+数据, 接收端自行按间隔锁帧。"));
    m_sbrFeedOut   = new QCheckBox(tr("转换结果 → 实时输出页"));
    m_sbrFeedOut->setChecked(true);
    m_sbrFeedIn    = new QCheckBox(tr("接收数据 → 实时输入页"));
    m_sbrFeedIn->setChecked(true);
    m_sbrFeedIn->setToolTip(tr("勾选后, 收到的 E1.31 帧 (按原始 Universe) 会同步写入实时输入页, 未匹配串口段的帧也可见"));
    auto *btnRefresh = new QPushButton(tr("刷新端口"));
    btnRefresh->setProperty("action", "tool");
    auto *btnAutoCfg = new QPushButton(tr("自动配置串口段"));
    btnAutoCfg->setProperty("action", "tool");
    btnAutoCfg->setToolTip(tr("按 COM 号升序把可用串口映射到连续 Universe (每行 1 域, 1..N) 并启用,\n"
                              "匹配 sACN 域从 1 开始的惯例, 避免帧因无匹配串口段被丢弃"));
    auto *btnTestPkt = new QPushButton(tr("发送测试 sACN 包"));
    btnTestPkt->setProperty("action", "tool");
    btnTestPkt->setToolTip(tr("无外部 sACN 源时自发自收: 向 127.0.0.1:5568 发一帧合法 E1.31 包\n"
                              "(Universe = 首个启用行的起始域, CH1=255), 验证接收解析与全链路"));
    m_sbrLogAllRx = new QCheckBox(tr("记录入包"));
    m_sbrLogAllRx->setToolTip(tr("把每个收到的 UDP 包原始 HEX 写入日志 (含非 E1.31/被过滤的包),\n"
                                 "用于对照控台/抓包校准协议字段; 限流 30 行/秒, 诊断完建议关闭"));
    rowTop->addWidget(new QLabel(tr("监听 IP:")));
    rowTop->addWidget(m_sbrListenIp);
    rowTop->addSpacing(10);
    rowTop->addWidget(new QLabel(tr("监听 UDP 端口:")));
    rowTop->addWidget(m_sbrListenPort);
    rowTop->addSpacing(10);
    rowTop->addWidget(new QLabel(tr("串口输出格式:")));
    rowTop->addWidget(m_sbrBreakMode);
    rowTop->addSpacing(18);
    rowTop->addWidget(m_sbrFeedOut);
    rowTop->addSpacing(12);
    rowTop->addWidget(m_sbrFeedIn);
    rowTop->addStretch();
    rowTop->addWidget(m_sbrLogAllRx);
    rowTop->addWidget(btnAutoCfg);
    rowTop->addWidget(btnTestPkt);
    rowTop->addWidget(btnRefresh);
    cfg->addLayout(rowTop);

    // ---- 输出配置表: 8 行 (启用 / 串口 / 起始 Universe / 覆盖域数 / 已发帧数) ----
    auto *tbl = new QGridLayout;
    tbl->setContentsMargins(0, 0, 0, 0);
    tbl->setHorizontalSpacing(10);
    tbl->setVerticalSpacing(6);

    auto makeHead = [](const QString &t) {
        auto *l = new QLabel(t);
        l->setStyleSheet("color:#8fb3d9; font-size:12px;");
        return l;
    };
    tbl->addWidget(makeHead(tr("#")),              0, 0);
    tbl->addWidget(makeHead(tr("启用")),           0, 1);
    tbl->addWidget(makeHead(tr("DMX 输出串口")),   0, 2);
    tbl->addWidget(makeHead(tr("起始 Universe")),  0, 3);
    tbl->addWidget(makeHead(tr("覆盖域数")),       0, 4);
    tbl->addWidget(makeHead(tr("已发帧数")),       0, 5);

    for (int i = 0; i < kSacnToDmxOuts; ++i) {
        SacnToDmxOutput &row = m_sbrOuts[i];
        auto *idx = makeHead(QString::number(i + 1));
        idx->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
        row.chkEnabled = new QCheckBox;
        row.chkEnabled->setChecked(false);    // 默认不启用: 避免下拉框恰好指向某口时被误开 (由配置恢复)
        row.cmbPort = new QComboBox; row.cmbPort->setMinimumWidth(170);
        row.spinStart = new QSpinBox; row.spinStart->setRange(0, 63999); row.spinStart->setValue(i + 1);
        row.spinSpan  = new QSpinBox; row.spinSpan->setRange(1, 8);      row.spinSpan->setValue(1);
        row.lblSent = new QLabel("--");
        row.lblSent->setStyleSheet("color:#00d4ff; font-size:13px; font-weight:bold; font-family:Consolas;");
        tbl->addWidget(idx, i + 1, 0);
        tbl->addWidget(row.chkEnabled, i + 1, 1, Qt::AlignCenter);
        tbl->addWidget(row.cmbPort, i + 1, 2);
        tbl->addWidget(row.spinStart, i + 1, 3);
        tbl->addWidget(row.spinSpan, i + 1, 4);
        tbl->addWidget(row.lblSent, i + 1, 5);
    }
    tbl->setColumnStretch(6, 1);
    cfg->addLayout(tbl);

    m_btnSbrToggle = new QPushButton(tr("▶ 开始转换"));
    m_btnSbrToggle->setProperty("action", "start");
    m_lblSbrState = new QLabel(tr("<span style='color:#8fb3d9'>未启动</span>"));
    auto *rowBtn = new QHBoxLayout;
    rowBtn->setContentsMargins(0, 0, 0, 0);
    rowBtn->addWidget(m_btnSbrToggle);
    rowBtn->addSpacing(12);
    rowBtn->addWidget(m_lblSbrState);
    rowBtn->addStretch();
    cfg->addLayout(rowBtn);

    root->addWidget(createCard(tr("转换参数"), cfgBody), 0);

    // ---- 转换结果 ----
    auto *statBody = new QWidget;
    auto *st = new QGridLayout(statBody);
    st->setContentsMargins(0, 0, 0, 0);
    st->setHorizontalSpacing(18);
    st->setVerticalSpacing(10);

    auto makeStat = [](const QString &title, QLabel **out, QGridLayout *lay, int row, int col) {
        auto *cap = new QLabel(title);
        cap->setStyleSheet("color:#8fb3d9; font-size:12px;");
        auto *val = new QLabel("--");
        val->setStyleSheet("color:#00d4ff; font-size:18px; font-weight:bold; font-family:Consolas;");
        auto *box = new QVBoxLayout;
        box->setContentsMargins(0, 0, 0, 0);
        box->setSpacing(2);
        box->addWidget(cap);
        box->addWidget(val);
        lay->addLayout(box, row, col);
        *out = val;
    };

    makeStat(tr("接收 sACN 帧"),  &m_lblSbrRxFrames, st, 0, 0);
    makeStat(tr("发送 DMX 帧"),   &m_lblSbrTxFrames, st, 0, 1);
    makeStat(tr("丢弃帧"),        &m_lblSbrDropped,  st, 0, 2);
    makeStat(tr("最近域"),        &m_lblSbrLastUni,  st, 1, 0);
    makeStat(tr("转换延迟"),      &m_lblSbrLatency,  st, 1, 1);
    makeStat(tr("CH1"),           &m_lblSbrCh1,      st, 1, 2);

    root->addWidget(createCard(tr("转换结果"), statBody), 0);
    root->addStretch();

    // 转换结果统计交给调度器统计组 (仅本页可见时执行)
    addStatTask(page, [this]{
        quint64 totalTx = 0;
        for (int i = 0; i < kSacnToDmxOuts; ++i) {
            const quint64 sent = m_sbrGroup.framesSent(m_sbrOuts[i].slot);
            totalTx += sent;
            if (m_sbrOuts[i].lblSent)
                m_sbrOuts[i].lblSent->setText(m_sbrOuts[i].slot >= 0 ? QString::number(sent)
                                                                     : QStringLiteral("--"));
        }
        if (m_lblSbrRxFrames) m_lblSbrRxFrames->setText(QString::number(m_sbrRxCount));
        if (m_lblSbrTxFrames) m_lblSbrTxFrames->setText(QString::number(totalTx));
        if (m_lblSbrDropped)  m_lblSbrDropped->setText(QString::number(m_sbrDropCount));
        if (m_lblSbrLastUni)  m_lblSbrLastUni->setText(m_sbrRxCount ? QString::number(m_sbrLastUni) : "--");
        if (m_lblSbrLatency)  m_lblSbrLatency->setText(m_sbrLastLatencyUs > 0
                                                          ? QString("%1 µs").arg(m_sbrLastLatencyUs)
                                                          : "--");
        if (m_lblSbrCh1)      m_lblSbrCh1->setText(m_sbrLastDmx.size() >= 1
                                                      ? QString::number(uchar(m_sbrLastDmx.at(0)))
                                                      : "--");
    });

    connect(btnRefresh, &QPushButton::clicked, this, [this]{ refreshSacnToDmxPorts(); });
    connect(btnTestPkt, &QPushButton::clicked, this, [this]{ sendSacnLoopbackTest(); });
    connect(btnAutoCfg, &QPushButton::clicked, this, [this]{
        // 自动配置串口段 (同 Art 页 autoConfigBridgeRows, 域从 1 起对齐 sACN 惯例)
        if (m_sbrSocket) { appendLog(tr("sACN→DMX: 桥接运行中, 请先停止后再自动配置串口段")); return; }
        const auto ports = QSerialPortInfo::availablePorts();
        if (ports.isEmpty()) { appendLog(tr("sACN→DMX: 未发现任何串口, 无法自动配置")); return; }
        // 系统枚举顺序不固定, 按端口名尾部数字自然升序, 保证映射结果可预测
        QStringList names;
        for (const QSerialPortInfo &pi : ports) names << pi.portName();
        std::sort(names.begin(), names.end(), [](const QString &a, const QString &b) {
            const int na = a.section(QRegularExpression("\\D+"), 1).toInt();
            const int nb = b.section(QRegularExpression("\\D+"), 1).toInt();
            return na != nb ? na < nb : a < b;
        });
        int n = 0;
        for (int i = 0; i < kSacnToDmxOuts && i < names.size(); ++i) {
            SacnToDmxOutput &row = m_sbrOuts[i];
            if (!row.cmbPort) continue;
            const int idx = row.cmbPort->findData(names[i]);
            if (idx < 0) continue;
            row.cmbPort->setCurrentIndex(idx);
            if (row.spinStart) row.spinStart->setValue(i + 1);   // 行 i → Universe i+1
            if (row.spinSpan)  row.spinSpan->setValue(1);        // 每个 DMX 输出口只承载 1 个 Universe
            if (row.chkEnabled) row.chkEnabled->setChecked(true);
            ++n;
        }
        // 未分配串口的行保持禁用, 避免空行干扰
        for (int i = n; i < kSacnToDmxOuts; ++i)
            if (m_sbrOuts[i].chkEnabled) m_sbrOuts[i].chkEnabled->setChecked(false);
        appendLog(tr("sACN→DMX: 已自动配置 %1 个串口段: 串口 → Universe 1..%2 (每行 1 域, 已启用)")
                      .arg(n).arg(n));
    });
    connect(m_btnSbrToggle, &QPushButton::clicked, this, [this]{
        if (m_sbrSocket) stopSacnToDmx();
        else startSacnToDmx();
    });

    refreshSacnToDmxPorts();

    return page;
}

// ============================================================
// 页面: DMX512 → Art-Net 转换测试
//   最多 8 路串口接收 DMX512 帧, 各行按目标域转成 ArtDMX 数据报送往全局目标地址.
// ============================================================
void ArtNetRecorderMainWindow::refreshD2aPorts() {
    // 一次枚举, 刷新全部 8 行的串口下拉, 尽量保留各行已选项
    QStringList keeps;
    for (int i = 0; i < kDmxToArtIns; ++i)
        keeps << (m_d2aIns[i].cmbPort ? m_d2aIns[i].cmbPort->currentData().toString()
                                      : QString());
    const auto ports = QSerialPortInfo::availablePorts();
    for (int i = 0; i < kDmxToArtIns; ++i) {
        QComboBox *cmb = m_d2aIns[i].cmbPort;
        if (!cmb) continue;
        cmb->clear();
        for (const QSerialPortInfo &pi : ports) {
            cmb->addItem(pi.portName() + (pi.description().isEmpty()
                                              ? QString()
                                              : "  (" + pi.description() + ")"),
                         pi.portName());
        }
        if (cmb->count() == 0)
            cmb->addItem(tr("(无可用串口)"), QString());
        const int idx = cmb->findData(keeps.at(i));
        if (idx >= 0) cmb->setCurrentIndex(idx);
    }
}

void ArtNetRecorderMainWindow::startDmxToArt() {
    stopDmxToArt();

    // 多线程接收组: 每路一个 worker 线程独占串口 (阻塞读取+组帧), 完整帧经队列信号
    // 回 GUI 线程转换; 单口打开失败只记日志, 不影响其余行
    QStringList rxNames;
    for (int i = 0; i < kDmxToArtIns; ++i) {
        DmxToArtInput &row = m_d2aIns[i];
        row.slot = -1;
        row.rxCount = 0;
        row.seq = 0;
        const QString portName = (row.chkEnabled && row.chkEnabled->isChecked() && row.cmbPort)
                                     ? row.cmbPort->currentData().toString() : QString();
        if (row.chkEnabled && row.chkEnabled->isChecked() && portName.isEmpty())
            appendLog(tr("DMX→Art-Net: 输入 %1 已启用但未选择串口").arg(i + 1), "warn");
        rxNames << portName;
    }
    const int fmt = m_d2aFormat ? m_d2aFormat->currentIndex() : 0;
    const QStringList rxFailed = m_d2aGroup.start(rxNames, fmt);
    int opened = 0;
    QStringList openedDesc;
    for (int i = 0; i < kDmxToArtIns; ++i) {
        if (rxNames[i].isEmpty() || rxFailed.contains(rxNames[i])) {
            if (!rxNames[i].isEmpty() && rxFailed.contains(rxNames[i]))
                appendLog(tr("DMX→Art-Net: 打开串口 %1 失败 (输入 %2)")
                              .arg(rxNames[i]).arg(i + 1), "error");
            continue;
        }
        m_d2aIns[i].slot = i;
        ++opened;
        openedDesc << tr("输入%1 %2 → 域%3")
                      .arg(i + 1).arg(rxNames[i]).arg(m_d2aIns[i].spinUni->value());
    }
    if (opened == 0) {
        appendLog(tr("DMX→Art-Net: 没有成功打开的 DMX 输入串口, 请检查启用行与端口选择"), "error");
        m_d2aGroup.stop();
        return;
    }

    // 帧回调: worker 线程 emit → 接收方在 GUI 线程, 自动队列投递 (只连接一次)
    if (!m_d2aRxConnected) {
        connect(&m_d2aGroup, &DmxRxGroup::frameReady,
                this, &ArtNetRecorderMainWindow::onD2aGroupFrame, Qt::QueuedConnection);
        m_d2aRxConnected = true;
    }

    m_d2aSocket = new QUdpSocket(this);
    if (!m_d2aSocket->bind(QHostAddress(QHostAddress::AnyIPv4), 0)) {
        appendLog(tr("DMX→Art-Net: 创建发送 socket 失败"), "error");
        m_d2aSocket->deleteLater(); m_d2aSocket = nullptr;
        stopDmxToArt();
        return;
    }

    m_d2aLastDmx.clear();
    m_d2aTxCount = m_d2aDropCount = 0;
    m_d2aLatencyUs = 0;
    m_d2aLastUni = 0;

    m_btnD2aToggle->setText(tr("■ 停止转换"));
    m_lblD2aState->setText(tr("<span style='color:#00e676'>转换中</span> "
                              "<span style='color:#8fb3d9'>%1 路串口 → UDP %2:%3</span>")
                               .arg(opened)
                               .arg(m_d2aTargetIp->text().trimmed())
                               .arg(m_d2aTargetPort->value()));
    appendLog(tr("DMX→Art-Net: 已开始 %1 路串口 (250000 8N2) → %2:%3: %4")
                  .arg(opened)
                  .arg(m_d2aTargetIp->text().trimmed())
                  .arg(m_d2aTargetPort->value())
                  .arg(openedDesc.join(", ")), "info");
}

void ArtNetRecorderMainWindow::stopDmxToArt() {
    m_d2aGroup.stop();
    for (int i = 0; i < kDmxToArtIns; ++i)
        m_d2aIns[i].slot = -1;
    if (m_d2aSocket) {
        m_d2aSocket->close();
        m_d2aSocket->deleteLater();
        m_d2aSocket = nullptr;
    }
    if (m_btnD2aToggle) m_btnD2aToggle->setText(tr("▶ 开始转换"));
    if (m_lblD2aState)
        m_lblD2aState->setText(tr("<span style='color:#8fb3d9'>未启动</span>"));
}

// 接收组帧回调: worker 线程组好的完整帧经队列信号到达 GUI 线程,
// 只做计数/回显/UDP 转换, 不再涉及串口字节与帧对齐
void ArtNetRecorderMainWindow::onD2aGroupFrame(int slot, const QByteArray &dmx, qint64 arrivedUs) {
    if (slot < 0 || slot >= kDmxToArtIns || !m_d2aSocket) return;
    DmxToArtInput &in = m_d2aIns[slot];
    if (in.slot != slot) return;   // 已停止/槽位失效, 丢弃在途帧

    const qint64 nowUs = QDateTime::currentMSecsSinceEpoch() * 1000;
    in.rxCount++;
    m_d2aLastDmx = dmx.left(512);
    m_d2aLastUni = quint16(in.spinUni ? in.spinUni->value() : 0);

    if (m_d2aFeedIn && m_d2aFeedIn->isChecked())
        feedLiveUniverse(true, m_d2aLastUni, m_d2aLastDmx, nowUs);

    convertDmxToArt(slot, m_d2aLastDmx);
    // 延迟 = worker 组帧时刻 → GUI 转换完成 (含队列投递与 UDP 写出)
    m_d2aLatencyUs = QDateTime::currentMSecsSinceEpoch() * 1000 - arrivedUs;
}

void ArtNetRecorderMainWindow::convertDmxToArt(int row, const QByteArray &dmx) {
    if (!m_d2aSocket || row < 0 || row >= kDmxToArtIns) return;
    const QHostAddress target(m_d2aTargetIp ? m_d2aTargetIp->text().trimmed() : "127.0.0.1");
    if (target.isNull()) { ++m_d2aDropCount; return; }

    DmxToArtInput &in = m_d2aIns[row];
    const quint16 uni = quint16(in.spinUni ? in.spinUni->value() : 0);
    const QByteArray pkt = buildArtNetTestPacket(uni, dmx, in.seq++);
    const qint64 sent = m_d2aSocket->writeDatagram(
        pkt, target, quint16(m_d2aTargetPort ? m_d2aTargetPort->value() : 6454));
    if (sent <= 0) { ++m_d2aDropCount; return; }

    m_d2aTxCount++;
    if (m_d2aFeedOut && m_d2aFeedOut->isChecked())
        feedLiveUniverse(false, uni, dmx, QDateTime::currentMSecsSinceEpoch() * 1000);
}

QWidget *ArtNetRecorderMainWindow::buildPageDmxToArt() {
    auto *page = new QWidget();
    auto *root = new QVBoxLayout(page);
    root->setContentsMargins(0, 0, 0, 0);
    root->setSpacing(10);

    auto *hint = new QLabel(tr("DMX512 → Art-Net 转换测试 — 支持最多 8 路 DMX 串口同时输入 (250000 8N2), "
                               "每路按各自「目标 Universe」打包成 ArtDMX 数据报, 立即发往全局目标 IP:端口; "
                               "帧格式与目标地址对所有输入行共用. 接收采用多线程模式: 每路独立 worker 线程"
                               "独占串口阻塞读取并组帧, 完整帧经队列信号回主线程转换, GUI 卡顿不影响收帧. "
                               "可用本机「Art-Net 测试 → 接收测试」验证输出."));
    hint->setWordWrap(true);
    hint->setStyleSheet("color:#8fb3d9; font-size:12px;");
    root->addWidget(hint);

    auto *cfgBody = new QWidget;
    auto *cfg = new QVBoxLayout(cfgBody);
    cfg->setContentsMargins(0, 0, 0, 0);
    cfg->setSpacing(8);

    m_d2aFormat = new QComboBox;
    m_d2aFormat->addItem(tr("513 字节（起始码 + 512 数据）"));
    m_d2aFormat->addItem(tr("514 字节（起始码前多 1 字节）"));
    m_d2aFormat->addItem(tr("512 字节（无起始码）"));
    m_d2aTargetIp = new QLineEdit("127.0.0.1"); m_d2aTargetIp->setMinimumWidth(140);
    m_d2aTargetPort = new QSpinBox; m_d2aTargetPort->setRange(1, 65535); m_d2aTargetPort->setValue(6454);
    m_d2aFeedIn = new QCheckBox(tr("接收数据 → 实时输入页"));
    m_d2aFeedIn->setChecked(true);
    m_d2aFeedOut = new QCheckBox(tr("发送数据 → 实时输出页"));
    m_d2aFeedOut->setChecked(true);

    auto *btnRefresh = new QPushButton(tr("刷新端口"));
    btnRefresh->setProperty("action", "tool");
    m_btnD2aToggle = new QPushButton(tr("▶ 开始转换"));
    m_btnD2aToggle->setProperty("action", "start");
    m_lblD2aState = new QLabel(tr("<span style='color:#8fb3d9'>未启动</span>"));

    // ---- 顶部: 全局目标地址 / 帧格式 / 刷新 ----
    auto *rowTop = new QHBoxLayout;
    rowTop->setContentsMargins(0, 0, 0, 0);
    rowTop->addWidget(new QLabel(tr("目标 IP:")));
    rowTop->addWidget(m_d2aTargetIp);
    rowTop->addWidget(new QLabel(tr("目标端口:")));
    rowTop->addWidget(m_d2aTargetPort);
    rowTop->addSpacing(18);
    rowTop->addWidget(new QLabel(tr("帧格式:")));
    rowTop->addWidget(m_d2aFormat);
    rowTop->addStretch();
    rowTop->addWidget(btnRefresh);
    cfg->addLayout(rowTop);

    // ---- 输入配置表: 8 行 (启用 / 串口 / 目标 Universe / 收到帧数) ----
    auto *tbl = new QGridLayout;
    tbl->setContentsMargins(0, 0, 0, 0);
    tbl->setHorizontalSpacing(10);
    tbl->setVerticalSpacing(6);

    auto makeHead = [](const QString &t) {
        auto *l = new QLabel(t);
        l->setStyleSheet("color:#8fb3d9; font-size:12px;");
        return l;
    };
    tbl->addWidget(makeHead(tr("#")),               0, 0);
    tbl->addWidget(makeHead(tr("启用")),            0, 1);
    tbl->addWidget(makeHead(tr("DMX 输入串口")),    0, 2);
    tbl->addWidget(makeHead(tr("目标 Universe")),   0, 3);
    tbl->addWidget(makeHead(tr("收到帧数")),        0, 4);

    for (int i = 0; i < kDmxToArtIns; ++i) {
        DmxToArtInput &row = m_d2aIns[i];
        auto *idx = makeHead(QString::number(i + 1));
        idx->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
        row.chkEnabled = new QCheckBox;
        row.chkEnabled->setChecked(i == 0);   // 第 1 行默认启用, 沿用原单串口逻辑
        row.cmbPort = new QComboBox; row.cmbPort->setMinimumWidth(170);
        row.spinUni = new QSpinBox; row.spinUni->setRange(0, 32767); row.spinUni->setValue(i);
        row.lblRx = new QLabel("--");
        row.lblRx->setStyleSheet("color:#00d4ff; font-size:13px; font-weight:bold; font-family:Consolas;");
        tbl->addWidget(idx, i + 1, 0);
        tbl->addWidget(row.chkEnabled, i + 1, 1, Qt::AlignCenter);
        tbl->addWidget(row.cmbPort, i + 1, 2);
        tbl->addWidget(row.spinUni, i + 1, 3);
        tbl->addWidget(row.lblRx, i + 1, 4);
    }
    tbl->setColumnStretch(5, 1);
    cfg->addLayout(tbl);

    auto *rowOpt = new QHBoxLayout;
    rowOpt->setContentsMargins(0, 0, 0, 0);
    rowOpt->addWidget(m_d2aFeedIn);
    rowOpt->addSpacing(24);
    rowOpt->addWidget(m_d2aFeedOut);
    rowOpt->addStretch();
    cfg->addLayout(rowOpt);

    auto *rowBtn = new QHBoxLayout;
    rowBtn->setContentsMargins(0, 0, 0, 0);
    rowBtn->addWidget(m_btnD2aToggle);
    rowBtn->addWidget(m_lblD2aState);
    rowBtn->addStretch();
    cfg->addLayout(rowBtn);

    root->addWidget(createCard(tr("转换参数"), cfgBody), 0);

    auto *statBody = new QWidget;
    auto *st = new QGridLayout(statBody);
    st->setContentsMargins(0, 0, 0, 0);
    st->setHorizontalSpacing(18);
    st->setVerticalSpacing(10);

    auto makeStat = [](const QString &title, QLabel **out, QGridLayout *lay, int row, int col) {
        auto *cap = new QLabel(title);
        cap->setStyleSheet("color:#8fb3d9; font-size:12px;");
        auto *val = new QLabel("--");
        val->setStyleSheet("color:#00d4ff; font-size:18px; font-weight:bold; font-family:Consolas;");
        auto *box = new QVBoxLayout;
        box->setContentsMargins(0, 0, 0, 0);
        box->setSpacing(2);
        box->addWidget(cap);
        box->addWidget(val);
        lay->addLayout(box, row, col);
        *out = val;
    };

    makeStat(tr("接收 DMX 帧"),    &m_lblD2aRx,      st, 0, 0);
    makeStat(tr("发送 Art-Net 帧"), &m_lblD2aTx,      st, 0, 1);
    makeStat(tr("丢弃帧"),         &m_lblD2aDrop,    st, 0, 2);
    makeStat(tr("目标域"),         &m_lblD2aUni,     st, 1, 0);
    makeStat(tr("转换延迟"),       &m_lblD2aLatency, st, 1, 1);
    makeStat(tr("CH1"),            &m_lblD2aCh1,     st, 1, 2);

    root->addWidget(createCard(tr("转换结果"), statBody), 0);
    root->addStretch();

    // 转换结果统计交给调度器统计组 (仅本页可见时执行)
    addStatTask(page, [this]{
        quint64 totalRx = 0;
        quint64 groupDrops = 0;
        for (int i = 0; i < kDmxToArtIns; ++i) {
            totalRx += m_d2aIns[i].rxCount;
            groupDrops += m_d2aGroup.droppedBytes(i);
            if (m_d2aIns[i].lblRx)
                m_d2aIns[i].lblRx->setText(m_d2aIns[i].slot >= 0
                                               ? QString::number(m_d2aIns[i].rxCount)
                                               : QStringLiteral("--"));
        }
        if (m_lblD2aRx)      m_lblD2aRx->setText(QString::number(totalRx));
        if (m_lblD2aTx)      m_lblD2aTx->setText(QString::number(m_d2aTxCount));
        if (m_lblD2aDrop)    m_lblD2aDrop->setText(QString::number(m_d2aDropCount + groupDrops));
        if (m_lblD2aUni)     m_lblD2aUni->setText(totalRx ? QString::number(m_d2aLastUni) : "--");
        if (m_lblD2aLatency) m_lblD2aLatency->setText(m_d2aLatencyUs > 0
                                                          ? QString("%1 µs").arg(m_d2aLatencyUs)
                                                          : "--");
        if (m_lblD2aCh1)     m_lblD2aCh1->setText(m_d2aLastDmx.size() >= 1
                                                      ? QString::number(uchar(m_d2aLastDmx.at(0)))
                                                      : "--");
    });

    connect(btnRefresh, &QPushButton::clicked, this, [this]{ refreshD2aPorts(); });
    connect(m_btnD2aToggle, &QPushButton::clicked, this, [this]{
        if (m_d2aSocket) stopDmxToArt();
        else startDmxToArt();
    });

    refreshD2aPorts();
    if (qEnvironmentVariableIntValue("ARTNET_UI_D2A_AUTOSTART") == 1)
        QTimer::singleShot(700, this, [this]{ startDmxToArt(); });
    // 自动化验证: 直接注入一帧合成 DMX 数据到帧回调, 验证 回显/转换/UDP 路径
    // (串口字节组帧已移到 worker 线程, 由 DmxRxGroup 内部逻辑覆盖)
    if (qEnvironmentVariableIntValue("ARTNET_UI_D2A_SELFTEST") == 1)
        QTimer::singleShot(1500, this, [this]{
            if (m_d2aIns[0].slot < 0) return;
            QByteArray dmx(512, 0);
            dmx[0] = char(200);
            onD2aGroupFrame(0, dmx, QDateTime::currentMSecsSinceEpoch() * 1000);
        });

    return page;
}

// ============================================================
// 页面: NPU → DMX512 转换测试
//   复用生产 NpuSource 接收 MA NPU (Ma-Net2) DMX 数据包 (单播/广播, 默认 UDP 9999),
//   按 8 路输出的域段映射 (universeRaw 0..255) 转成 DMX512 串口帧发出.
// ============================================================
void ArtNetRecorderMainWindow::refreshNp2dPorts() {
    // 一次枚举, 刷新全部 8 行的串口下拉, 尽量保留各行已选项
    QStringList keeps;
    for (int i = 0; i < kNp2dOuts; ++i)
        keeps << (m_np2dOuts[i].cmbPort ? m_np2dOuts[i].cmbPort->currentData().toString()
                                        : QString());
    const auto ports = QSerialPortInfo::availablePorts();
    for (int i = 0; i < kNp2dOuts; ++i) {
        QComboBox *cmb = m_np2dOuts[i].cmbPort;
        if (!cmb) continue;
        cmb->clear();
        for (const QSerialPortInfo &pi : ports) {
            cmb->addItem(pi.portName() + (pi.description().isEmpty()
                                              ? QString()
                                              : "  (" + pi.description() + ")"),
                         pi.portName());
        }
        if (cmb->count() == 0)
            cmb->addItem(tr("(无可用串口)"), QString());
        const int idx = cmb->findData(keeps.at(i));
        if (idx >= 0) cmb->setCurrentIndex(idx);
    }
}

void ArtNetRecorderMainWindow::startNpuToDmx() {
    stopNpuToDmx();
    if (!m_np2dListenPort) return;

    // 多线程绝对时刻同步发送组 (同 Art→DMX 页): 每口一个 worker 线程, 同一 QPC 时刻齐发 BREAK
    QStringList syncNames;
    for (int i = 0; i < kNp2dOuts; ++i) {
        Np2dOutput &row = m_np2dOuts[i];
        row.slot = -1;
        const QString portName = (row.chkEnabled && row.chkEnabled->isChecked() && row.cmbPort)
                                     ? row.cmbPort->currentData().toString() : QString();
        if (row.chkEnabled && row.chkEnabled->isChecked() && portName.isEmpty())
            appendLog(tr("NPU→DMX: 输出 %1 已启用但未选择串口").arg(i + 1), "warn");
        syncNames << portName;
    }
    // 串口输出格式: 下拉 0=自动检测 USB 芯片, 1..3 = breakMode 0..2
    int np2dBm = m_np2dBreakMode ? m_np2dBreakMode->currentIndex() - 1 : 0;
    if (np2dBm < 0) {
        // 逐启用口识别芯片, 全部建议一致才采用; 混合时取第一个并告警
        static const char *kBmNames[3] = { "串口 Break", "波特率模拟", "不发送 Break" };
        int first = -1;
        for (int i = 0; i < kNp2dOuts; ++i) {
            Np2dOutput &row = m_np2dOuts[i];
            if (!row.chkEnabled || !row.chkEnabled->isChecked() || !row.cmbPort) continue;
            const QString pn = row.cmbPort->currentData().toString();
            if (pn.isEmpty()) continue;
            int sug = 1;
            const QString chip = Dmx512Sender::detectUsbChip(pn, &sug);
            appendLog(tr("NPU→DMX: 芯片检测 %1 = %2 → %3")
                          .arg(pn, chip, kBmNames[sug]), "info");
            if (first < 0) first = sug;
            else if (sug != first)
                appendLog(tr("NPU→DMX: 各串口芯片建议不一致, 统一采用 %1 (%2)")
                              .arg(kBmNames[first], pn), "warn");
        }
        np2dBm = first < 0 ? 0 : first;
    }
    const QStringList syncFailed = m_np2dGroup.start(syncNames, 250000, np2dBm);
    int opened = 0;
    QStringList openedDesc;
    for (int i = 0; i < kNp2dOuts; ++i) {
        if (syncNames[i].isEmpty() || syncFailed.contains(syncNames[i])) {
            if (!syncNames[i].isEmpty() && syncFailed.contains(syncNames[i]))
                appendLog(tr("NPU→DMX: 打开串口 %1 失败 (输出 %2)")
                              .arg(syncNames[i]).arg(i + 1), "error");
            continue;
        }
        m_np2dOuts[i].slot = i;
        ++opened;
        openedDesc << tr("输出%1 %2 域%3起×%4")
                      .arg(i + 1).arg(syncNames[i])
                      .arg(m_np2dOuts[i].spinStart->value()).arg(m_np2dOuts[i].spinSpan->value());
    }
    if (opened == 0) {
        appendLog(tr("NPU→DMX: 没有成功打开的 DMX 输出串口, 请检查启用行与端口选择"), "error");
        m_np2dGroup.stop();
        return;
    }

    // 接收源: 简化模式复用生产 NpuSource; Ma-Net2 模式用假 NPU 设备模拟源
    // (响应 MA2 握手并接收 DMX 推送), 两者均经 frameReceived 送出 LightFrame
    const QString bindIp = m_np2dListenIp && !m_np2dListenIp->text().trimmed().isEmpty()
                               ? m_np2dListenIp->text().trimmed() : QStringLiteral("0.0.0.0");
    ConnectionParams params;
    params.protocol = ProtocolType::Npu;
    params.localBindAddress = bindIp;
    params.localPort = quint16(m_np2dListenPort->value());
    const bool manetMode = m_cmbNp2dProto && m_cmbNp2dProto->currentData().toInt() == 1;
    bool srcOk = false;
    if (manetMode) {
        m_np2dManet = new MaNet2Source(this);
        m_np2dManet->setAnnounceEnabled(true);   // 主动宣告, 让 onPC/控台的 NPU 设备列表发现本机
        if (m_np2dDevName && !m_np2dDevName->text().trimmed().isEmpty())
            m_np2dManet->setDeviceName(m_np2dDevName->text().trimmed());
        if (m_np2dPairPw)
            m_np2dManet->setPairingPassword(m_np2dPairPw->text());   // 空串 = MD5("") 与无密码控台一致
        // MAC 覆盖: onPC 同机共用网卡时真实 MAC 与控台撞身份, 挑战会被控台拒绝
        if (m_np2dMac) {
            QString macTxt = m_np2dMac->text().trimmed();
            macTxt.remove(':').remove('-').remove(' ');
            const QByteArray mac6 = QByteArray::fromHex(macTxt.toLatin1());
            if (macTxt.isEmpty()) {
                appendLog(tr("Ma-Net2: MAC 留空, 使用网卡真实 MAC (与 onPC 同机时可能撞身份)"), "warn");
            } else if (mac6.size() == 6) {
                m_np2dManet->setMacAddress(mac6);
                appendLog(tr("Ma-Net2: 模拟 NPU MAC 覆盖为 %1").arg(QString::fromLatin1(mac6.toHex(':'))), "info");
            } else {
                appendLog(tr("Ma-Net2: MAC 格式无效 \"%1\", 回落网卡真实 MAC").arg(macTxt), "warn");
            }
        }
        // 目标控台 IP: 启动即用, 不等首包学习 (多控台共存环境必填)
        if (m_np2dConsoleIp && !m_np2dConsoleIp->text().trimmed().isEmpty()) {
            const QString cTxt = m_np2dConsoleIp->text().trimmed();
            QHostAddress ca;
            if (ca.setAddress(cTxt)) {
                m_np2dManet->setConsoleHintIp(cTxt);
                appendLog(tr("Ma-Net2: 目标控台 %1 (Presence/Join 控台字段启动即用)").arg(cTxt), "info");
            } else {
                appendLog(tr("Ma-Net2: 目标控台 IP 无效 \"%1\", 回落自动学习").arg(cTxt), "warn");
            }
        }
        connect(m_np2dManet, &MaNet2Source::frameReceived,
                this, [this](const LightFrame &f){ onNp2dFrame(f); });
        // 握手/应答报文 HEX 进日志: 真机联调时对照控制台抓包校准字节布局
        connect(m_np2dManet, &MaNet2Source::packetLogged,
                this, [this](const QString &line){
                    appendLog(tr("Ma-Net2: %1").arg(line), "info");
                    LOG_INFO(QString("Ma-Net2: %1").arg(line));   // 同步到 stdout 便于外部抓日志
                });
        connect(m_np2dManet, &MaNet2Source::statusChanged,
                this, [this](const QString &s){ appendLog(tr("Ma-Net2: %1").arg(s), "info"); });
        srcOk = m_np2dManet->start(params);
    } else {
        m_np2dSource = new NpuSource(this);
        m_np2dSource->setLogRawPackets(m_np2dLogRx && m_np2dLogRx->isChecked());
        connect(m_np2dSource, &NpuSource::frameReceived,
                this, [this](const LightFrame &f){ onNp2dFrame(f); });
        srcOk = m_np2dSource->start(params);
    }
    if (!srcOk) {
        appendLog(tr("NPU→DMX: 绑定监听 %1:%2 失败").arg(bindIp).arg(params.localPort), "error");
        stopNpuToDmx();
        return;
    }

    // 统一发送节拍: 与 NPU 帧到达解耦, 每 tick 批量非阻塞写全部脏端口
    if (!m_np2dTickTimer) {
        m_np2dTickTimer = new QTimer(this);
        connect(m_np2dTickTimer, &QTimer::timeout, this, [this]{ tickNp2dBatch(); });
    }
    m_np2dTickTimer->start(23);   // ~43Hz, 大于 DMX 帧时长 20.7ms 留余量

    m_np2dRxCount = m_np2dDropCount = 0;
    m_np2dLastUni = 0;
    m_np2dLastDmx.clear();
    for (int i = 0; i < kNp2dOuts; ++i) {
        m_np2dOuts[i].dirty = false;
        m_np2dOuts[i].frame.clear();
    }

    m_btnNp2dToggle->setText(tr("■ 停止转换"));
    m_lblNp2dState->setText(tr("<span style='color:#00e676'>转换中</span> "
                               "<span style='color:#8fb3d9'>NPU %1:%2 → %3 路串口输出</span>")
                                .arg(bindIp).arg(params.localPort).arg(opened));
    appendLog(tr("NPU→DMX: 已开始 %1:%2 → %3 路串口 (250000 8N2, 格式: %5): %4")
                  .arg(bindIp).arg(params.localPort).arg(opened)
                  .arg(openedDesc.join(", "))
                  .arg(m_np2dBreakMode ? m_np2dBreakMode->currentText()
                                       : QStringLiteral("串口 Break")),
              "info");
}

void ArtNetRecorderMainWindow::stopNpuToDmx() {
    if (m_np2dTickTimer) m_np2dTickTimer->stop();
    m_np2dGroup.stop();
    if (m_np2dSource) {
        m_np2dSource->stop();
        m_np2dSource->deleteLater();
        m_np2dSource = nullptr;
    }
    if (m_np2dManet) {
        m_np2dManet->stop();
        m_np2dManet->deleteLater();
        m_np2dManet = nullptr;
    }
    for (int i = 0; i < kNp2dOuts; ++i) {
        m_np2dOuts[i].slot = -1;
        m_np2dOuts[i].dirty = false;
        m_np2dOuts[i].frame.clear();
    }
    if (m_btnNp2dToggle) m_btnNp2dToggle->setText(tr("▶ 开始转换"));
    if (m_lblNp2dState)
        m_lblNp2dState->setText(tr("<span style='color:#8fb3d9'>未启动</span>"));
}

void ArtNetRecorderMainWindow::onNp2dFrame(const LightFrame &frame) {
    m_np2dRxCount++;
    const int uni = frame.universeRaw;   // NPU 原始域编号 0..255
    m_np2dLastUni = quint16(uni);
    m_np2dLastDmx = frame.dmxData;
    if (m_np2dLastDmx.size() < 512)
        m_np2dLastDmx.append(QByteArray(512 - m_np2dLastDmx.size(), 0));

    // 勾选「接收数据 → 实时输入页」时, 收到的帧按原始 Universe 送入实时输入监视
    // (放在路由之前: 未匹配任何串口段的帧也能看到)
    if (m_np2dFeedIn && m_np2dFeedIn->isChecked())
        feedLiveUniverse(true, quint16(uni), m_np2dLastDmx, frame.timestampUs);

    // 路由: 第一个 启用 && 同步槽位已打开 && universe ∈ [起始, 起始+覆盖数) 的行;
    // 只更新该行的帧缓存并置脏, 实际发送交给统一节拍 tickNp2dBatch
    int targetIdx = -1;
    for (int i = 0; i < kNp2dOuts; ++i) {
        Np2dOutput &row = m_np2dOuts[i];
        if (!row.chkEnabled || !row.chkEnabled->isChecked()
            || row.slot < 0 || !m_np2dGroup.isOpen(row.slot)) continue;
        const int start = row.spinStart ? row.spinStart->value() : 0;
        const int span  = row.spinSpan  ? row.spinSpan->value()  : 1;
        if (uni >= start && uni < start + span) { targetIdx = i; break; }
    }
    if (targetIdx < 0) { ++m_np2dDropCount; return; }

    Np2dOutput &row = m_np2dOuts[targetIdx];
    row.frame = m_np2dLastDmx;
    row.dirty = true;
    if (m_np2dFeedOut && m_np2dFeedOut->isChecked())
        feedLiveUniverse(false, quint16(uni), m_np2dLastDmx,
                         QDateTime::currentMSecsSinceEpoch() * 1000);
}

// 统一节拍批量发送: 同 Art→DMX 页, 全部槽位在同一绝对时刻齐发 BREAK
void ArtNetRecorderMainWindow::tickNp2dBatch() {
    if (!m_np2dGroup.isRunning()) return;
    QVector<QByteArray> frames(m_np2dGroup.count());
    for (int i = 0; i < kNp2dOuts; ++i) {
        Np2dOutput &row = m_np2dOuts[i];
        if (row.slot < 0) continue;
        frames[row.slot] = row.frame;   // 空缓存 = 发全零帧, 保持 DMX 连续刷新
        row.dirty = false;
    }
    m_np2dGroup.commit(frames, DmxSyncGroup::nowUs() + kDmxSyncLeadUs);
}

QWidget *ArtNetRecorderMainWindow::buildPageNpuToDmx() {
    auto *page = new QWidget();
    auto *root = new QVBoxLayout(page);
    root->setContentsMargins(0, 0, 0, 0);
    root->setSpacing(10);

    auto *hint = new QLabel(tr("NPU → DMX512 转换测试 — 监听 MA NPU (Ma-Net2) DMX 数据包 (单播/广播, 默认 UDP 9999), "
                               "支持最多 8 路 DMX 串口输出; 每行按「起始 Universe (0..255) + 覆盖域数」划分域段, "
                               "收到帧后路由到第一个匹配段所属串口 (同一帧只发一路, 不匹配任何启用段的帧计入丢弃). "
                               "发送采用多线程绝对时刻同步模式: 收帧只更新各串口帧缓存, 23ms 定时器 (~43Hz) "
                               "统一提交目标时刻, 每口独立 worker 线程自旋到同一 QPC 时刻齐发 BREAK, "
                               "8 路偏差数十微秒级. "
                               "BREAK/MAB 由发送器按 250000 8N2 标准自动处理. "
                               "「MA-Net2 (组播·登记)」模式: 本机加入 MA-Net2 组播组 "
                               "236.4.0.0:29998 (会话) + 236.4.0.4~7:29999 (数据), 解析抓包实证的 48B 包头接收 DMX, "
                               "并周期发送 Presence 登记报文, 使控台 MA-Net2 设备列表出现本机."));
    hint->setWordWrap(true);
    hint->setStyleSheet("color:#8fb3d9; font-size:12px;");
    root->addWidget(hint);

    auto *cfgBody = new QWidget;
    auto *cfg = new QVBoxLayout(cfgBody);
    cfg->setContentsMargins(0, 0, 0, 0);
    cfg->setSpacing(8);

    // ---- 顶部: 协议模式 / 监听 IP / 端口 / 输出选项 / 刷新 ----
    auto *rowTop = new QHBoxLayout;
    rowTop->setContentsMargins(0, 0, 0, 0);
    m_cmbNp2dProto = new QComboBox;
    m_cmbNp2dProto->addItem(tr("简化 NPU (UDP 9999)"), 0);
    m_cmbNp2dProto->addItem(tr("MA-Net2 (组播·登记)"), 1);
    m_cmbNp2dProto->setToolTip(tr("MA-Net2 模式: 按真实抓包协议加入组播组 236.4.0.0:29998 + 236.4.0.4~7:29999, "
                                  "解析 48B 包头接收 DMX (0x0092), 并周期发送 Presence(0x0080/0x3f80) 登记进控台. "
                                  "入包 HEX 摘要会打进日志便于对照抓包."));
    m_np2dListenIp = new QLineEdit("0.0.0.0"); m_np2dListenIp->setMinimumWidth(120);
    m_np2dConsoleIp = new QLineEdit; m_np2dConsoleIp->setMinimumWidth(110);
    m_np2dConsoleIp->setPlaceholderText(QStringLiteral("192.168.1.23"));
    m_np2dConsoleIp->setToolTip(tr("MA-Net2 模式: 目标控台 (onPC/grandMA2) 的 IP。\n"
                                   "填写后 Presence/Join 的控台字段与单播应答从启动即用该值, 不必等首个控台报文;\n"
                                   "留空 = 自动从收到的第一个控台包学习。实际学到不同控台时自动切换为真实控台。"));
    m_np2dDevName = new QLineEdit(QStringLiteral("Virtual NPU")); m_np2dDevName->setMinimumWidth(110);
    m_np2dDevName->setToolTip(tr("MA-Net2 模式: 模拟 NPU 在控台设备列表显示的名称 (≤31 字符)"));
    m_np2dPairPw = new QLineEdit; m_np2dPairPw->setMinimumWidth(90);
    m_np2dPairPw->setEchoMode(QLineEdit::Password);
    m_np2dPairPw->setPlaceholderText(tr("无"));
    m_np2dPairPw->setToolTip(tr("MA-Net2 模式: 控台 Setup 里设置的配对密码, 留空 = 未设密码 (密钥=MD5(空))"));
    m_np2dMac = new QLineEdit(QStringLiteral("A0AD9F010203")); m_np2dMac->setMinimumWidth(110);
    m_np2dMac->setToolTip(tr("MA-Net2 模式: 模拟 NPU 的 MAC (12 位十六进制, 可含冒号/横线)。\n"
                              "控台校验 MA Lighting OUI 前缀 a0:ad:9f (真实 NPU .98 = a0ad9f5dc2ac),\n"
                              "非此前缀的 MAC 入会后会被持续 0x0081 轮询而停留红色。\n"
                              "留空 = 用网卡真实 MAC —— 注意 onPC 控台模拟器与本机共用同一网卡时,\n"
                              "两者 MAC 相同会导致控台把模拟 NPU 当成自己而拒绝配对 (永远红色)。\n"
                              "同机跑多个模拟 NPU 实例时每实例必须不同 MAC。"));
    m_np2dListenPort = new QSpinBox; m_np2dListenPort->setRange(1, 65535);
    m_np2dListenPort->setValue(NpuProtocol::DEFAULT_PORT);
    m_np2dBreakMode = new QComboBox;
    m_np2dBreakMode->addItem(tr("自动 (检测 USB 芯片)"));
    m_np2dBreakMode->addItem(tr("串口 Break（标准 DMX 接口）"));
    m_np2dBreakMode->addItem(tr("波特率模拟（普通 RS485）"));
    m_np2dBreakMode->addItem(tr("不发送 Break"));
    m_np2dBreakMode->setToolTip(tr("DMX 串口输出帧的 BREAK 生成方式:\n"
                                   "自动: 按各启用串口的 USB VID/PID 识别芯片并选择模式 — "
                                   "FTDI/CP210x 用硬件 Break, CH340/PL2303/未知用波特率模拟 (检测结果逐口写入日志);\n"
                                   "串口 Break: EscapeCommFunction SETBREAK, 标准 DMX 接口/USB-DMX 界面盒;\n"
                                   "波特率模拟: 切 57600 发 1 字节 0x00 产生约 156µs 低电平再切回 250000, 普通 USB-RS485 芯片;\n"
                                   "不发送 Break: 直接发起始码+数据, 接收端自行按间隔锁帧。"));
    m_np2dFeedOut   = new QCheckBox(tr("转换结果 → 实时输出页"));
    m_np2dFeedOut->setChecked(true);
    m_np2dFeedIn    = new QCheckBox(tr("接收数据 → 实时输入页"));
    m_np2dFeedIn->setChecked(true);
    m_np2dFeedIn->setToolTip(tr("勾选后, 收到的 NPU/Ma-Net2 DMX 帧 (按原始 Universe) 会同步写入实时输入页, 未匹配串口段的帧也可见"));
    m_np2dLogRx = new QCheckBox(tr("记录入包"));
    m_np2dLogRx->setToolTip(tr("把监听端口收到的每个 UDP 包原始 HEX 写入日志 (限流 30 行/秒),\n"
                               "用于确认控台是否真的在推送 (控台须在其 NPU 设置中登记本机 IP)"));
    if (qEnvironmentVariableIntValue("ARTNET_UI_NPU_LOGALL") == 1)
        m_np2dLogRx->setChecked(true);   // 自动化冒烟测试钩子
    auto *btnRefresh = new QPushButton(tr("刷新端口"));
    btnRefresh->setProperty("action", "tool");
    rowTop->addWidget(new QLabel(tr("协议:")));
    rowTop->addWidget(m_cmbNp2dProto);
    rowTop->addWidget(new QLabel(tr("监听 IP:")));
    rowTop->addWidget(m_np2dListenIp);
    rowTop->addWidget(new QLabel(tr("目标控台 IP:")));
    rowTop->addWidget(m_np2dConsoleIp);
    rowTop->addWidget(new QLabel(tr("设备名:")));
    rowTop->addWidget(m_np2dDevName);
    rowTop->addWidget(new QLabel(tr("配对密码:")));
    rowTop->addWidget(m_np2dPairPw);
    rowTop->addWidget(new QLabel(tr("MAC:")));
    rowTop->addWidget(m_np2dMac);
    rowTop->addWidget(new QLabel(tr("监听 UDP 端口:")));
    rowTop->addWidget(m_np2dListenPort);
    rowTop->addWidget(new QLabel(tr("串口输出格式:")));
    rowTop->addWidget(m_np2dBreakMode);
    rowTop->addSpacing(18);
    rowTop->addWidget(m_np2dFeedOut);
    rowTop->addSpacing(12);
    rowTop->addWidget(m_np2dFeedIn);
    rowTop->addStretch();
    rowTop->addWidget(m_np2dLogRx);
    rowTop->addWidget(btnRefresh);
    cfg->addLayout(rowTop);

    // 模式切换联动默认端口 (运行中禁止切换)
    connect(m_cmbNp2dProto, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this](int){
        if (m_np2dSource || m_np2dManet) return;
        const bool manet = m_cmbNp2dProto && m_cmbNp2dProto->currentData().toInt() == 1;
        m_np2dListenPort->setValue(manet ? MaNet2::SESSION_PORT : NpuProtocol::DEFAULT_PORT);
    });

    // ---- 输出配置表: 8 行 (启用 / 串口 / 起始 Universe / 覆盖域数 / 已发帧数) ----
    auto *tbl = new QGridLayout;
    tbl->setContentsMargins(0, 0, 0, 0);
    tbl->setHorizontalSpacing(10);
    tbl->setVerticalSpacing(6);

    auto makeHead = [](const QString &t) {
        auto *l = new QLabel(t);
        l->setStyleSheet("color:#8fb3d9; font-size:12px;");
        return l;
    };
    tbl->addWidget(makeHead(tr("#")),              0, 0);
    tbl->addWidget(makeHead(tr("启用")),           0, 1);
    tbl->addWidget(makeHead(tr("DMX 输出串口")),   0, 2);
    tbl->addWidget(makeHead(tr("起始 Universe")),  0, 3);
    tbl->addWidget(makeHead(tr("覆盖域数")),       0, 4);
    tbl->addWidget(makeHead(tr("已发帧数")),       0, 5);

    for (int i = 0; i < kNp2dOuts; ++i) {
        Np2dOutput &row = m_np2dOuts[i];
        auto *idx = makeHead(QString::number(i + 1));
        idx->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
        row.chkEnabled = new QCheckBox;
        row.chkEnabled->setChecked(i == 0);   // 第 1 行默认启用
        row.cmbPort = new QComboBox; row.cmbPort->setMinimumWidth(170);
        row.spinStart = new QSpinBox; row.spinStart->setRange(0, 255); row.spinStart->setValue(i);
        row.spinSpan  = new QSpinBox; row.spinSpan->setRange(1, 8);    row.spinSpan->setValue(1);
        row.lblSent = new QLabel("--");
        row.lblSent->setStyleSheet("color:#00d4ff; font-size:13px; font-weight:bold; font-family:Consolas;");
        tbl->addWidget(idx, i + 1, 0);
        tbl->addWidget(row.chkEnabled, i + 1, 1, Qt::AlignCenter);
        tbl->addWidget(row.cmbPort, i + 1, 2);
        tbl->addWidget(row.spinStart, i + 1, 3);
        tbl->addWidget(row.spinSpan, i + 1, 4);
        tbl->addWidget(row.lblSent, i + 1, 5);
    }
    tbl->setColumnStretch(6, 1);
    cfg->addLayout(tbl);

    m_btnNp2dToggle = new QPushButton(tr("▶ 开始转换"));
    m_btnNp2dToggle->setProperty("action", "start");
    m_lblNp2dState = new QLabel(tr("<span style='color:#8fb3d9'>未启动</span>"));
    auto *rowBtn = new QHBoxLayout;
    rowBtn->setContentsMargins(0, 0, 0, 0);
    rowBtn->addWidget(m_btnNp2dToggle);
    rowBtn->addWidget(m_lblNp2dState);
    rowBtn->addStretch();
    cfg->addLayout(rowBtn);

    root->addWidget(createCard(tr("转换参数"), cfgBody), 0);

    // ---- 转换结果 ----
    auto *statBody = new QWidget;
    auto *st = new QGridLayout(statBody);
    st->setContentsMargins(0, 0, 0, 0);
    st->setHorizontalSpacing(18);
    st->setVerticalSpacing(10);

    auto makeStat = [](const QString &title, QLabel **out, QGridLayout *lay, int row, int col) {
        auto *cap = new QLabel(title);
        cap->setStyleSheet("color:#8fb3d9; font-size:12px;");
        auto *val = new QLabel("--");
        val->setStyleSheet("color:#00d4ff; font-size:18px; font-weight:bold; font-family:Consolas;");
        auto *box = new QVBoxLayout;
        box->setContentsMargins(0, 0, 0, 0);
        box->setSpacing(2);
        box->addWidget(cap);
        box->addWidget(val);
        lay->addLayout(box, row, col);
        *out = val;
    };

    makeStat(tr("接收 NPU 帧"),  &m_lblNp2dRxFrames, st, 0, 0);
    makeStat(tr("发送 DMX 帧"),  &m_lblNp2dTxFrames, st, 0, 1);
    makeStat(tr("丢弃帧"),       &m_lblNp2dDropped,  st, 0, 2);
    makeStat(tr("最近域"),       &m_lblNp2dLastUni,  st, 1, 0);
    makeStat(tr("CH1"),          &m_lblNp2dCh1,      st, 1, 1);

    // Ma-Net2 握手状态行 (仅 Ma-Net2 模式刷新)
    m_lblNp2dManetInfo = new QLabel(tr("简化模式无握手 (切到 Ma-Net2 模式查看)"));
    m_lblNp2dManetInfo->setStyleSheet("color:#8fb3d9; font-size:12px; font-family:Consolas;");
    m_lblNp2dManetInfo->setTextInteractionFlags(Qt::TextSelectableByMouse);
    st->addWidget(m_lblNp2dManetInfo, 2, 0, 1, 3);

    root->addWidget(createCard(tr("转换结果"), statBody), 0);
    root->addStretch();

    // 转换结果统计交给调度器统计组 (仅本页可见时执行)
    addStatTask(page, [this]{
        quint64 totalTx = 0;
        for (int i = 0; i < kNp2dOuts; ++i) {
            const quint64 sent = m_np2dGroup.framesSent(m_np2dOuts[i].slot);
            totalTx += sent;
            if (m_np2dOuts[i].lblSent)
                m_np2dOuts[i].lblSent->setText(m_np2dOuts[i].slot >= 0 ? QString::number(sent)
                                                                       : QStringLiteral("--"));
        }
        if (m_lblNp2dRxFrames) m_lblNp2dRxFrames->setText(QString::number(m_np2dRxCount));
        if (m_lblNp2dTxFrames) m_lblNp2dTxFrames->setText(QString::number(totalTx));
        if (m_lblNp2dDropped)  m_lblNp2dDropped->setText(QString::number(m_np2dDropCount));
        if (m_lblNp2dLastUni)  m_lblNp2dLastUni->setText(m_np2dRxCount ? QString::number(m_np2dLastUni) : "--");
        if (m_lblNp2dCh1)      m_lblNp2dCh1->setText(m_np2dLastDmx.size() >= 1
                                                        ? QString::number(uchar(m_np2dLastDmx.at(0)))
                                                        : "--");
        if (m_lblNp2dManetInfo && m_np2dManet) {
            QStringList uniStr;
            const auto unis = m_np2dManet->subscribedUniverses();
            for (quint16 u : unis) uniStr << QString::number(u);
            m_lblNp2dManetInfo->setText(tr("MA-Net2: %1 | 控台 %2 | show「%3」| 会话包 %4 / 数据包 %5 / 心跳 %6 | 域 [%7]")
                                            .arg(m_np2dManet->stateName())
                                            .arg(m_np2dManet->consoleAddress().isEmpty() ? tr("未发现") : m_np2dManet->consoleAddress())
                                            .arg(m_np2dManet->showName().isEmpty() ? QStringLiteral("--") : m_np2dManet->showName())
                                            .arg(m_np2dManet->sessionPackets())
                                            .arg(m_np2dManet->dataPackets())
                                            .arg(m_np2dManet->heartbeats())
                                            .arg(uniStr.join(",")));
        }
    });

    connect(btnRefresh, &QPushButton::clicked, this, [this]{ refreshNp2dPorts(); });
    connect(m_btnNp2dToggle, &QPushButton::clicked, this, [this]{
        if (m_np2dSource || m_np2dManet) stopNpuToDmx();
        else startNpuToDmx();
    });

    refreshNp2dPorts();


    return page;
}

QWidget *ArtNetRecorderMainWindow::buildPageDmxTest() {
    auto *page = new QWidget();
    auto *root = new QVBoxLayout(page);
    root->setContentsMargins(0, 0, 0, 0);
    root->setSpacing(10);

    auto *hint = new QLabel(tr("DMX512 独立测试 — 串口发送 (250000 8N2, Break/MAB) + 环回接收比对 + 时序测量 + 走灯。"
                               "环回测试需把发送口与接收口接成环回（或使用两个物理口对连）。"));
    hint->setWordWrap(true);
    hint->setStyleSheet("color:#8fb3d9; font-size:12px;");
    root->addWidget(hint);

    // ---- 端口与参数 ----
    auto *cfgBody = new QWidget;
    auto *cfg = new QGridLayout(cfgBody);
    cfg->setContentsMargins(0, 0, 0, 0);
    cfg->setHorizontalSpacing(12);
    cfg->setVerticalSpacing(8);

    m_dmxTxPort = new QComboBox;  m_dmxTxPort->setMinimumWidth(150);
    m_dmxRxPort = new QComboBox;  m_dmxRxPort->setMinimumWidth(150);
    m_dmxFrameRate = new QSpinBox; m_dmxFrameRate->setRange(1, 44); m_dmxFrameRate->setValue(40);
    m_dmxFrameRate->setSuffix(" fps");
    m_dmxMode = new QComboBox;
    m_dmxMode->addItem(tr("恒值输出"));
    m_dmxMode->addItem(tr("单通道扫描"));
    m_dmxMode->addItem(tr("逐通道走灯"));
    m_dmxChannel = new QSpinBox;   m_dmxChannel->setRange(1, 512); m_dmxChannel->setValue(1);
    m_dmxLevel   = new QSpinBox;   m_dmxLevel->setRange(0, 255);   m_dmxLevel->setValue(255);
    m_dmxStepMs  = new QSpinBox;   m_dmxStepMs->setRange(10, 5000); m_dmxStepMs->setValue(100);
    m_dmxStepMs->setSuffix(" ms");

    auto *btnRefresh = new QPushButton(tr("刷新端口"));
    btnRefresh->setProperty("action", "tool");
    m_btnDmxTx = new QPushButton(tr("▶ 开始发送"));
    m_btnDmxTx->setProperty("action", "start");
    m_btnDmxRxTest = new QPushButton(tr("▶ 接收测试"));
    m_btnDmxRxTest->setProperty("action", "tool");
    m_btnDmxRxTest->setToolTip(tr("只用「接收端口 (环回)」接收外部 DMX512 帧, 不发送; 与开始发送互斥"));

    m_lblDmxState = new QLabel(tr("<span style='color:#8fb3d9'>未启动</span>"));

    cfg->addWidget(new QLabel(tr("发送端口:")), 0, 0);
    cfg->addWidget(m_dmxTxPort, 0, 1);
    cfg->addWidget(btnRefresh, 0, 2);
    cfg->addWidget(new QLabel(tr("接收端口 (环回):")), 0, 3);
    cfg->addWidget(m_dmxRxPort, 0, 4);

    cfg->addWidget(new QLabel(tr("刷新率:")), 1, 0);
    cfg->addWidget(m_dmxFrameRate, 1, 1);
    cfg->addWidget(new QLabel(tr("测试模式:")), 1, 3);
    cfg->addWidget(m_dmxMode, 1, 4);

    cfg->addWidget(new QLabel(tr("通道 / 电平 / 步进:")), 2, 0);
    auto *rowCtl = new QHBoxLayout;
    rowCtl->setContentsMargins(0, 0, 0, 0);
    rowCtl->addWidget(m_dmxChannel); rowCtl->addWidget(m_dmxLevel);
    rowCtl->addWidget(m_dmxStepMs);  rowCtl->addStretch();
    cfg->addLayout(rowCtl, 2, 1, 1, 2);

    // Break 方式 — 普通 RS485 芯片无 Break, 可用低波特率发送 0x00 模拟
    m_dmxBreakMode = new QComboBox;
    m_dmxBreakMode->addItem(tr("串口 Break（标准 DMX 接口）"));
    m_dmxBreakMode->addItem(tr("波特率模拟（普通 RS485）"));
    m_dmxBreakMode->addItem(tr("不发送 Break"));
    m_dmxBreakMode->setToolTip(tr("普通 USB-RS485 芯片没有真 Break：选「波特率模拟」会先切到 57600 发送 1 个 0x00 产生约 156µs 低电平，再切回 250000 发送起始码与数据。\n"
                                  "Art-Net→DMX 桥接发送也统一跟随此处选择"));
    connect(m_dmxBreakMode, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this](int){
        if (m_brGroup.isRunning())
            startArtToDmx();   // 桥接统一跟随测试页 Break 方式: 运行中切换则重启生效
    });
    cfg->addWidget(new QLabel(tr("Break 方式:")), 2, 3);
    cfg->addWidget(m_dmxBreakMode, 2, 4);

    // 接收帧格式固定为标准 DMX512: 起始码 0x00 + 512 通道 = 513 字节
    // (Break 只在发送端定义, 接收端一律 513, 不再提供可选格式)
    cfg->addWidget(new QLabel(tr("接收帧格式:")), 3, 0);
    cfg->addWidget(new QLabel(tr("513 字节（起始码 + 512 数据）")), 3, 1, 1, 2);

    // 数据送入实时监视页 — 在实时输入/输出页可直接看到 512 通道数值
    m_dmxFeedOut = new QCheckBox(tr("发送数据 → 实时输出页（域 0）"));
    m_dmxFeedOut->setChecked(true);
    m_dmxFeedOut->setToolTip(tr("勾选后, 每帧发送的 512 通道数据会同步写入实时输出页, 可在那里查看推子数值"));
    m_dmxFeedIn = new QCheckBox(tr("接收数据 → 实时输入页（域 0）"));
    m_dmxFeedIn->setChecked(true);
    m_dmxFeedIn->setToolTip(tr("勾选后, 环回接收到的 512 通道数据会同步写入实时输入页, 可在那里查看推子数值"));
    m_dmxLoopbackSim = new QCheckBox(tr("软件环回模拟"));
    m_dmxLoopbackSim->setChecked(false);
    m_dmxLoopbackSim->setToolTip(tr("没有可用环回硬件时勾选: 把发送帧直接当作接收帧写入实时输入页, 并计入接收帧数/帧间隔(模拟值, 不验证物理链路)"));
    auto *rowFeed = new QHBoxLayout;
    rowFeed->setContentsMargins(0, 0, 0, 0);
    rowFeed->addWidget(m_dmxFeedOut);
    rowFeed->addSpacing(24);
    rowFeed->addWidget(m_dmxFeedIn);
    rowFeed->addSpacing(24);
    rowFeed->addWidget(m_dmxLoopbackSim);
    rowFeed->addStretch();
    cfg->addLayout(rowFeed, 4, 0, 1, 5);

    auto *rowBtns = new QHBoxLayout;
    rowBtns->setContentsMargins(0, 0, 0, 0);
    rowBtns->addWidget(m_btnDmxTx);
    rowBtns->addWidget(m_btnDmxRxTest);
    rowBtns->addWidget(m_lblDmxState);
    rowBtns->addStretch();
    cfg->addLayout(rowBtns, 5, 0, 1, 5);

    // e2e 钩子: 仅当环境变量置 1 时自动开始发送/接收测试 (正常启动不受影响)
    if (qEnvironmentVariableIntValue("ARTNET_UI_DMXTX_AUTOSTART") == 1)
        QTimer::singleShot(900, this, [this]{ startDmxTestTx(); });
    if (qEnvironmentVariableIntValue("ARTNET_UI_DMCRX_AUTOSTART") == 1)
        QTimer::singleShot(900, this, [this]{ startDmxRxTest(); });

    cfg->setColumnStretch(4, 1);
    root->addWidget(createCard(tr("端口与发送参数"), cfgBody), 0);

    // ---- 测试结果 ----
    auto *statBody = new QWidget;
    auto *st = new QGridLayout(statBody);
    st->setContentsMargins(0, 0, 0, 0);
    st->setHorizontalSpacing(18);
    st->setVerticalSpacing(10);

    auto makeStat = [](const QString &title, QLabel **out, QWidget *parent, QGridLayout *lay,
                       int row, int col) {
        auto *cap = new QLabel(title);
        cap->setStyleSheet("color:#8fb3d9; font-size:12px;");
        auto *val = new QLabel("--");
        val->setStyleSheet("color:#00d4ff; font-size:18px; font-weight:bold; font-family:Consolas;");
        auto *box = new QVBoxLayout;
        box->setContentsMargins(0, 0, 0, 0);
        box->setSpacing(2);
        box->addWidget(cap);
        box->addWidget(val);
        lay->addLayout(box, row, col);
        *out = val;
        Q_UNUSED(parent);
    };

    makeStat(tr("发送帧数"),   &m_lblDmxTxFrames, statBody, st, 0, 0);
    makeStat(tr("接收帧数"),   &m_lblDmxRxFrames, statBody, st, 0, 1);
    makeStat(tr("环回不一致字节"), &m_lblDmxMismatch, statBody, st, 0, 2);
    makeStat(tr("实测帧间隔"), &m_lblDmxInterval, statBody, st, 1, 0);
    makeStat(tr("实测刷新率"), &m_lblDmxRate,     statBody, st, 1, 1);
    makeStat(tr("已发送字节"), &m_lblDmxTxBytes,  statBody, st, 1, 2);

    auto *hexCap = new QLabel(tr("最近接收原始字节 (HEX, 前 64 字节)"));
    hexCap->setStyleSheet("color:#8fb3d9; font-size:12px;");
    m_lblDmxHex = new QLabel("--");
    m_lblDmxHex->setWordWrap(true);
    m_lblDmxHex->setTextInteractionFlags(Qt::TextSelectableByMouse);
    m_lblDmxHex->setStyleSheet("color:#7df0ff; font-size:12px; font-family:Consolas;");
    st->addWidget(hexCap, 2, 0, 1, 5);
    st->addWidget(m_lblDmxHex, 3, 0, 1, 5);

    root->addWidget(createCard(tr("测试结果 (环回 / 时序)"), statBody), 0);
    root->addStretch();

    // ---- 定时任务 (周期发送/统计刷新统一交给分组时间片调度器) ----
    m_dmxTxTaskId = addStreamTask(page, [this]{ writeDmxTestFrame(); });
    addStatTask(page, [this]{ updateDmxTestStats(); });

    connect(btnRefresh, &QPushButton::clicked, this, [this]{ refreshDmxTestPorts(); });
    connect(m_btnDmxTx, &QPushButton::clicked, this, [this]{
        if (m_dmxTxSerial && m_dmxTxSerial->isOpen()) stopDmxTestTx();
        else startDmxTestTx();
    });
    connect(m_btnDmxRxTest, &QPushButton::clicked, this, [this]{
        if (m_dmxRxTestMode) stopDmxRxTest();
        else startDmxRxTest();
    });

    refreshDmxTestPorts();

    // 自动化验证入口: ARTNET_UI_DMX_AUTOSTART=1 时自动开始发送
    if (qEnvironmentVariableIntValue("ARTNET_UI_DMX_SIM_LOOPBACK") == 1 && m_dmxLoopbackSim)
        m_dmxLoopbackSim->setChecked(true);
    if (qEnvironmentVariableIntValue("ARTNET_UI_DMX_AUTOSTART") == 1)
        QTimer::singleShot(600, this, [this]{ startDmxTestTx(); });
    if (qEnvironmentVariableIntValue("ARTNET_UI_DMX_RXTEST") == 1)
        QTimer::singleShot(700, this, [this]{
            if (m_dmxRxPort->count() > 1) {
                m_dmxRxPort->setCurrentIndex(1);
                startDmxRxTest();
            }
        });

    return page;
}

// ============================================================
// 页面 4: 文件管理 — ArtRec 文件验证 + 预览
// ============================================================
QWidget *ArtNetRecorderMainWindow::buildPageFileMgr() {
    auto *page = new QWidget();
    auto *root = new QGridLayout(page);
    root->setContentsMargins(16, 16, 16, 16);
    root->setHorizontalSpacing(14);
    root->setVerticalSpacing(14);

    // === Header 信息卡片 ===
    {
        auto *body = new QWidget();
        auto *form = new QFormLayout(body);
        form->setContentsMargins(0, 0, 0, 0);
        form->setSpacing(6);
        form->setLabelAlignment(Qt::AlignRight);

        auto *openRow = new QHBoxLayout();
        auto *btnOpenArtRec = new QPushButton(tr("📂 打开 .artrec 文件"));
        btnOpenArtRec->setProperty("action", "start");
        openRow->addWidget(btnOpenArtRec);
        openRow->addStretch();
        form->addRow(tr("文件:"), [&]{ auto *w=new QWidget(); w->setLayout(openRow); return w; }());
        connect(btnOpenArtRec, &QPushButton::clicked, this, &ArtNetRecorderMainWindow::onBtnOpenFileClicked);

        m_lblFilePath = new QLabel(tr("-- 未打开 --"));
        m_lblFilePath->setStyleSheet("color: #8899aa;");
        m_lblFilePath->setWordWrap(true);
        form->addRow(tr("路径:"), m_lblFilePath);

        m_lblFileHeaderVersion   = createValLabel(tr("--"));
        m_lblFileFps             = createValLabel(tr("--"));
        m_lblFileTotalFrames     = createValLabel(tr("--"));
        m_lblFileDuration        = createValLabel(tr("--"));
        m_lblFileUniverseCount   = createValLabel(tr("--"));

        form->addRow(tr("版本:"),   m_lblFileHeaderVersion);
        form->addRow(tr("帧率:"),   m_lblFileFps);
        form->addRow(tr("总帧:"),   m_lblFileTotalFrames);
        form->addRow(tr("时长:"),   m_lblFileDuration);
        form->addRow(tr("Universe 数:"), m_lblFileUniverseCount);

        root->addWidget(createCard(tr("ArtRec 文件信息"), body), 0, 0);
    }

    // === 帧预览表格 ===
    {
        auto *body = new QWidget();
        auto *v = new QVBoxLayout(body);
        v->setContentsMargins(0, 0, 0, 0);

        m_tblFileFrames = new QTableWidget(body);
        m_tblFileFrames->setColumnCount(4);
        m_tblFileFrames->setHorizontalHeaderLabels({
            tr("帧号"), tr("时间戳 (us)"), tr("Frame Index"), tr("Universe 数")
        });
        m_tblFileFrames->horizontalHeader()->setStretchLastSection(true);
        m_tblFileFrames->setEditTriggers(QAbstractItemView::NoEditTriggers);
        v->addWidget(m_tblFileFrames);

        root->addWidget(createCard(tr("帧数据预览 (前 200 帧)"), body), 0, 1);
    }

    root->setColumnStretch(0, 1);
    root->setColumnStretch(1, 2);
    return page;
}

// ============================================================
// 页面 5: 系统状态 — 运行环境 / 版本 / 运行时长
// ============================================================
QWidget *ArtNetRecorderMainWindow::buildPageSystem() {
    auto *page = new QWidget();
    auto *root = new QGridLayout(page);
    root->setContentsMargins(16, 16, 16, 16);
    root->setHorizontalSpacing(14);
    root->setVerticalSpacing(14);

    // === 运行环境卡片 ===
    {
        auto *body = new QWidget();
        auto *form = new QFormLayout(body);
        form->setContentsMargins(0, 0, 0, 0);
        form->setSpacing(6);
        form->setLabelAlignment(Qt::AlignRight);

        m_lblAppVersion = createValLabel(tr("v1.2.0"));
        m_lblBuildType  = createValLabel(tr("Release"));
        m_lblPlatform   = createValLabel(tr("Windows x86_64"));
        m_lblQtVersion  = createValLabel(QString::fromLatin1(QT_VERSION_STR));
        m_lblRuntime    = createValLabel(tr("00:00:00"));

        form->addRow(tr("应用版本:"),   m_lblAppVersion);
        form->addRow(tr("构建类型:"),   m_lblBuildType);
        form->addRow(tr("平台:"),       m_lblPlatform);
        form->addRow(tr("Qt 版本:"),    m_lblQtVersion);
        form->addRow(tr("本次运行时长:"), m_lblRuntime);

        root->addWidget(createCard(tr("运行环境"), body), 0, 0);
    }

    // === 模块状态卡片 ===
    {
        auto *body = new QWidget();
        auto *v = new QVBoxLayout(body);
        v->setContentsMargins(0, 0, 0, 0);
        v->setSpacing(10);

        auto makeLine = [](const QString &name, const QString &badge, const QString &color) {
            auto *row = new QHBoxLayout();
            row->addWidget(new QLabel(name));
            row->addStretch();
            auto *b = new QLabel(badge);
            b->setProperty("role", "badge");
            b->setProperty("badge", color);
            row->addWidget(b);
            auto *w = new QWidget(); w->setLayout(row);
            return w;
        };

        v->addWidget(makeLine(tr("RecorderEngine"),  tr("OK"),       "ok"));
        v->addWidget(makeLine(tr("SyncClockFactory"), tr("OK"),       "ok"));
        v->addWidget(makeLine(tr("ArtNetReceiver (仅 CLI/生产路径)"), tr("UI 不使用"), "info"));
        v->addWidget(makeLine(tr("OutputManager"),    tr("OK"),       "ok"));
        v->addWidget(makeLine(tr("ArtRecStorage"),    tr("OK"),       "ok"));
        v->addWidget(makeLine(tr("Logger"),           tr("INFO"),     "info"));
#if defined(ARTNET_WITH_FFMPEG)
        v->addWidget(makeLine(tr("FFmpeg 解码库"),
                              tr("%1 · avcodec %2")
                                  .arg(QString::fromLatin1(av_version_info()))
                                  .arg(LIBAVCODEC_VERSION_MAJOR),
                              "ok"));
#else
        v->addWidget(makeLine(tr("FFmpeg 解码库"), tr("未编译 (NO_FFMPEG)"), "warn"));
#endif
        v->addStretch();

        root->addWidget(createCard(tr("模块状态"), body), 0, 1);
    }

    root->setColumnStretch(0, 1);
    root->setColumnStretch(1, 1);
    return page;
}

// ============================================================
// 槽函数: 时钟 Tick / 引擎状态 / DMX 帧 / UI 定时刷新
// ============================================================
// "实时时间码显示"大数字 (全部时间码源统一显示: SMPTE/时间戳/帧序号/实际帧率/源类型)
void ArtNetRecorderMainWindow::updateClockDisplay(qint64 tsUs, qint64 frameIdx, int fps,
                                                  SyncClockType type) {
    const int rate = qMax(1, fps);
    if (m_lblClockBigTs)    m_lblClockBigTs->setText(QString::number(tsUs));
    if (m_lblClockBigFrame) m_lblClockBigFrame->setText(QString::number(frameIdx));
    if (m_lblClockBigFps)   m_lblClockBigFps->setText(QString::number(rate));
    if (m_lblClockBigType && type != SyncClockType::Unknown)
        m_lblClockBigType->setText(syncClockTypeToString(type));
    if (m_lblClockBigTc) {
        const qint64 totalFrames = qMax<qint64>(0, tsUs * rate / 1000000);
        const int ff = int(totalFrames % rate);
        const qint64 totalSec = totalFrames / rate;
        m_lblClockBigTc->setText(QString("%1:%2:%3:%4")
            .arg(int(totalSec / 3600), 2, 10, QChar('0'))
            .arg(int((totalSec / 60) % 60), 2, 10, QChar('0'))
            .arg(int(totalSec % 60), 2, 10, QChar('0'))
            .arg(ff, 2, 10, QChar('0')));
    }
}

void ArtNetRecorderMainWindow::onClockTick(qint64 frameIdx, qint64 tsUs) {
    m_tickCount++;
    updateClockDisplay(tsUs, frameIdx, m_clock ? m_clock->frameRate() : 0,
                       m_clock ? m_clock->clockType() : SyncClockType::Unknown);

    // 文件重演"采用当前时间源"模式: 每个时间码 tick 推进一帧
    if (m_replayExtActive) replayExtStep(tsUs);

    if (m_tickCount % 30 == 0) {
        logInfo(tr("Clock tick #%1  frame=%2  ts=%3 us")
                    .arg(m_tickCount).arg(frameIdx).arg(tsUs));
    }
}

// 重演专用时钟: 勾选"采用当前时间源"但时间源未运行 (时间源按键=录制一体, 不应代点) 时,
// 按重演文件原始帧率独立逐帧推进重演 + 仪表盘实时时间码, 不触发录制
// (与内建时钟模式一致: 内部时钟帧率跟随文件, 不借用时间源配置帧率)。
// 真实时钟 (录制) 中途启动 → 专用时钟自动让位, 改由 onClockTick 驱动。
void ArtNetRecorderMainWindow::startReplayOwnClock() {
    if (!m_replayClockTimer) {
        m_replayClockTimer = new QTimer(this);
        m_replayClockTimer->setTimerType(Qt::PreciseTimer);
        connect(m_replayClockTimer, &QTimer::timeout, this, [this]{
            if (!m_replayExtActive) { stopReplayOwnClock(); return; }
            if (m_clock && m_clock->isRunning()) { stopReplayOwnClock(); return; }  // 让位真实时钟
            ++m_replayClockFrame;
            const qint64 tsUs = m_replayClockFrame * 1000000 / qMax(1, m_replayClockFps);
            updateClockDisplay(tsUs, m_replayClockFrame, m_replayClockFps,
                               SyncClockType(m_cmbClockType ? m_cmbClockType->currentData().toInt()
                                                            : int(SyncClockType::InternalTimer)));
            replayExtStep(tsUs);
        });
    }
    // 帧率取文件头 (2997/5994 为百倍存储 29.97/59.94), 无效时回落 30
    const quint16 hf = m_replayReader.header().frameRate;
    const double fv  = (hf == 2997) ? 29.97 : (hf == 5994) ? 59.94 : double(hf);
    m_replayClockFps   = fv > 0.0 ? qRound(fv) : 30;
    m_replayClockFrame = 0;
    m_replayClockTimer->start(qMax(4, 1000 / qMax(1, m_replayClockFps)));
    logInfo(tr("重演专用时钟启动: %1 fps (跟随重演文件帧率, 不触发录制)").arg(m_replayClockFps));
}

void ArtNetRecorderMainWindow::stopReplayOwnClock() {
    if (m_replayClockTimer) m_replayClockTimer->stop();
}

// "采用当前时间源"重演步进: 读文件下一帧, 每个 universe 构造 LightFrame (时间码取驱动时钟
// tsUs) 喂给"输入数据"页 ArtRecFile tab — 与内建时钟源同一路径 (显示 + 选定输入源时注入引擎)
void ArtNetRecorderMainWindow::replayExtStep(qint64 tsUs) {
    qint64 frameIndex = 0, fileTs = 0;
    QMap<int, QByteArray> universeData;
    if (!m_replayReader.readNextFrame(frameIndex, fileTs, universeData)) {
        m_replayExtActive = false;
        stopReplayOwnClock();
        m_replayReader.close();
        logInfo(tr("重演文件播放到末尾 (当前时间源)"));
        if (m_mediaPlayer && !m_mediaPlayer->filePath().isEmpty()) m_mediaPlayer->stop();
        refreshReplayUi();
        return;
    }
    m_replayExtFrame = frameIndex;
    auto *tab = m_inputTabsData.value(ProtocolType::ArtRecFile, nullptr);
    const auto &unis = m_replayReader.universes();
    for (auto it = universeData.constBegin(); it != universeData.constEnd(); ++it) {
        LightFrame lf;
        lf.sourceProtocol = ProtocolType::ArtRecFile;
        lf.universe = (it.key() >= 0 && it.key() < unis.size()) ? unis[it.key()].encoded() : 0;
        lf.universeRaw = quint8(lf.universe & 0x0F);
        lf.dmxData = it.value();
        lf.timestampUs = tsUs;                      // 时间码跟随当前时间源
        lf.sequence = quint32(frameIndex & 0xFFFFFFFF);
        if (tab) onInputTabFrameReceived(tab, lf);
    }
}

// 重演文件信息回显: 选中/输入路径后读取 .artrec 文件头, 显示帧率/时长/总帧数
void ArtNetRecorderMainWindow::refreshReplayFileInfo() {
    if (!m_lblReplayFileInfo) return;
    const QString path = m_editReplayFile ? m_editReplayFile->text().trimmed() : QString();
    if (path.isEmpty()) { m_lblReplayFileInfo->setText(tr("文件信息: --")); return; }
    if (!QFileInfo::exists(path)) {
        m_lblReplayFileInfo->setText(tr("文件信息: 文件不存在"));
        return;
    }
    ArtRecReader r;
    if (!r.open(path) || !r.isValid()) {
        m_lblReplayFileInfo->setText(tr("文件信息: 非有效 .artrec 文件"));
        return;
    }
    const ArtRecHeader &h = r.header();
    // 帧率: 2997/5994 为百倍存储 (29.97/59.94), 其余按整数显示
    QString fpsStr;
    double fps = double(h.frameRate);
    if (h.frameRate == 2997)      { fpsStr = QStringLiteral("29.97"); fps = 29.97; }
    else if (h.frameRate == 5994) { fpsStr = QStringLiteral("59.94"); fps = 59.94; }
    else                          { fpsStr = QString::number(h.frameRate); }
    // 时长: 优先头部 totalDurationUs, 缺失时按 总帧数/帧率 推算
    qint64 durUs = qint64(h.totalDurationUs);
    if (durUs <= 0 && fps > 0.0) durUs = qint64(h.totalFrames * 1000000.0 / fps);
    const qint64 totalSec = durUs / 1000000;
    const QString durStr = QString("%1:%2:%3")
        .arg(totalSec / 3600, 2, 10, QChar('0'))
        .arg((totalSec / 60) % 60, 2, 10, QChar('0'))
        .arg(totalSec % 60, 2, 10, QChar('0'));
    m_lblReplayFileInfo->setText(
        tr("文件信息: 帧率 %1 · 时长 %2 · 总帧数 %3").arg(fpsStr).arg(durStr).arg(h.totalFrames));
    // 域信息回填: 文件 Universe 映射表 (编码域值, 与"重演域"过滤匹配口径一致) 填入重演域编辑框
    if (m_editReplayUniverse) {
        const QList<UniverseEntry> &unis = r.universes();
        QStringList us;
        us.reserve(unis.size());
        for (const UniverseEntry &e : unis) us << QString::number(e.encoded());
        m_editReplayUniverse->setText(us.join(", "));
        m_editReplayUniverse->setToolTip(us.isEmpty()
            ? tr("文件无域映射表")
            : tr("来自文件域映射表 (%1 个域), 按编码域值匹配; 删减即过滤, 清空=全部域")
                  .arg(us.size()));
    }
}

// 重演卡 UI 同步: 按钮可用性 + 状态 badge + 进度回显。
// 在开始/停止/播完时即时调用, tickUpdate 周期兜底 (内建模式播完/输入页手动停止
// 导致源自行消失时, 由此处复位 m_replayBuiltinActive, 避免状态失真与按钮卡死)。
void ArtNetRecorderMainWindow::refreshReplayUi() {
    if (!m_btnReplayStart || !m_btnReplayStop) return;
    auto *tab = m_inputTabsData.value(ProtocolType::ArtRecFile, nullptr);
    if (m_replayBuiltinActive && (!tab || !tab->source)) {
        m_replayBuiltinActive = false;
        // 播完/输入页手动停止 → 播放器一同停止 (联动语义与主动停止一致)
        if (m_mediaPlayer && !m_mediaPlayer->filePath().isEmpty()) m_mediaPlayer->stop();
    }
    // 卡死防护: 时间源模式重演但两个驱动 (真实时钟/重演专用时钟) 都不在跑 → 复位为空闲
    if (m_replayExtActive && !(m_clock && m_clock->isRunning())
        && !(m_replayClockTimer && m_replayClockTimer->isActive())) {
        m_replayExtActive = false;
        m_replayReader.close();
    }

    const bool running = m_replayExtActive || m_replayBuiltinActive;
    m_btnReplayStart->setEnabled(!running);
    m_btnReplayStop->setEnabled(running);

    // 重演结束 (主动停止/播完/时间源联动停止/卡死复位) → 恢复重演开始前的输出源选择
    if (m_replayOutFollowed && !running) {
        m_replayOutFollowed = false;
        setSelectedOutputSource(m_replayPrevOutSrc);
    }

    // 重演中锁定配置控件 (文件/浏览/输出/域/两个勾选项), 停止后放开
    if (m_editReplayFile)     m_editReplayFile->setEnabled(!running);
    if (m_btnReplayBrowse)    m_btnReplayBrowse->setEnabled(!running);
    if (m_cmbReplayOut)       m_cmbReplayOut->setEnabled(!running);
    if (m_editReplayUniverse) m_editReplayUniverse->setEnabled(!running);
    if (m_chkReplayExtClock)  m_chkReplayExtClock->setEnabled(!running);
    if (m_chkReplayLiveOut)   m_chkReplayLiveOut->setEnabled(!running);
    if (m_chkReplayLiveIn)    m_chkReplayLiveIn->setEnabled(!running);

    // 重演时间码/帧号回显: 内建=文件原始时码, 时间源模式=驱动时钟时码
    if (m_lblReplayTs && m_lblReplayFrame) {
        if (running && m_replayTsUs >= 0) {
            const int rate = qMax(1, m_replayExtActive
                ? ((m_clock && m_clock->isRunning()) ? m_clock->frameRate() : m_replayClockFps)
                : (tab && tab->fps > 0 ? int(tab->fps + 0.5) : 30));
            const qint64 totalFrames = qMax<qint64>(0, m_replayTsUs * rate / 1000000);
            const qint64 totalSec = totalFrames / rate;
            m_lblReplayTs->setText(QString("SMPTE %1:%2:%3:%4")
                .arg(int(totalSec / 3600), 2, 10, QChar('0'))
                .arg(int((totalSec / 60) % 60), 2, 10, QChar('0'))
                .arg(int(totalSec % 60), 2, 10, QChar('0'))
                .arg(int(totalFrames % rate), 2, 10, QChar('0')));
            m_lblReplayFrame->setText(QString("帧: %1").arg(m_replayFrameIdx));
        } else {
            m_lblReplayTs->setText(tr("SMPTE: --"));
            m_lblReplayFrame->setText(tr("帧: --"));
            if (!running) { m_replayTsUs = -1; m_replayFrameIdx = -1; }
        }
    }

    if (m_lblReplayState) {
        m_lblReplayState->setText(running ? tr("重演中") : tr("空闲"));
        m_lblReplayState->setProperty("badge", running ? "ok" : "idle");
        m_lblReplayState->style()->unpolish(m_lblReplayState);
        m_lblReplayState->style()->polish(m_lblReplayState);
    }
    if (m_lblReplayInfo) {
        if (m_replayExtActive) {
            const bool realClock = (m_clock && m_clock->isRunning());
            const QString fmt = realClock ? tr("帧 %1/%2 · 时间源 %3fps")
                                          : tr("帧 %1/%2 · 重演时钟 %3fps (文件帧率)");
            m_lblReplayInfo->setText(fmt
                .arg(m_replayExtFrame + 1)
                .arg(m_replayReader.header().totalFrames)
                .arg(realClock ? m_clock->frameRate() : m_replayClockFps));
        } else if (m_replayBuiltinActive && tab) {
            m_lblReplayInfo->setText(tr("已吐帧 %1 · 内建时钟 (文件帧率)").arg(tab->frameCount));
        } else {
            m_lblReplayInfo->setText(tr("--"));
        }
    }
}

void ArtNetRecorderMainWindow::onEngineStateChanged(RecordState state) {
    QString s; QString badge;
    switch (state) {
        case RecordState::Idle:        s = "IDLE";      badge = "idle";   break;
        case RecordState::WaitingSync: s = "WAIT SYNC"; badge = "warn";
            if (m_lblClockRecInfo) m_lblClockRecInfo->setText(tr("⏳ 等待同步 (时码 / 输入数据首帧)…"));
            break;
        case RecordState::Recording:   s = "RECORDING"; badge = "ok";
            if (m_lblClockRecInfo) m_lblClockRecInfo->setText(tr("⏺ 录制中"));
            break;
        case RecordState::Stopped:     s = "STOPPED";   badge = "info";   break;
    }
    m_lblEngineState->setText(s);
    m_lblEngineState->setProperty("badge", badge);
    m_lblEngineState->style()->unpolish(m_lblEngineState);
    m_lblEngineState->style()->polish(m_lblEngineState);

    // "实时时间码显示"卡状态 badge (与录制引擎状态同步)
    if (m_lblClockBigState) {
        m_lblClockBigState->setText(s);
        m_lblClockBigState->setProperty("badge", badge);
        m_lblClockBigState->style()->unpolish(m_lblClockBigState);
        m_lblClockBigState->style()->polish(m_lblClockBigState);
    }

    // 录制链路运行中 (等同步/录制中) 锁定播放器 seek 与 播放/暂停 键, 避免跳帧/暂停;
    // 非录制状态放开, 可自由拖动进度条/点波形预览视频或音频
    if (m_mediaPlayer) {
        const bool idle = state != RecordState::WaitingSync &&
                          state != RecordState::Recording;
        m_mediaPlayer->setSeekEnabled(idle);
        m_mediaPlayer->setPlayEnabled(idle);
    }

    if (state == RecordState::Recording) {
        logSuccess(tr("RecorderEngine 进入 RECORDING"));
        setStatusOk(tr("录制中"));
    } else if (state == RecordState::Stopped) {
        logInfo(tr("RecorderEngine 已停止"));
        setStatusNeutral(tr("已停止"));
        // 录制结束: 恢复仪表盘按钮与配置输入, 释放引擎 (下次录制重建)
        if (m_btnStart) m_btnStart->setEnabled(true);
        if (m_btnStop)  m_btnStop->setEnabled(false);
        if (m_editRecFile)     m_editRecFile->setEnabled(true);
        if (m_editRecUniverse) m_editRecUniverse->setEnabled(true);
        if (m_btnClkStart) m_btnClkStart->setEnabled(true);
        if (m_btnClkStop)  m_btnClkStop->setEnabled(false);
        if (m_cmbClockType) m_cmbClockType->setEnabled(true);
        if (m_lblClockRecInfo) m_lblClockRecInfo->setText(tr("⏹ 已停止"));
        // 停录: 停掉由录制自动启动的输出 Sink (手动启动的保留), 输出源卡回显
        if (m_fwdSinkAutoStarted && m_recFwdTab) {
            stopOutputTab(m_recFwdTab);
            m_fwdSinkAutoStarted = false;
        }
        m_recFwdTab = nullptr;
        // 引擎多目标模式: 转发计数取引擎 OutputManager 总发包数 (UI 释放引擎前读取)
        const quint64 fwdTotal = m_fwdEngineMode && m_engine ? m_engine->forwardedPackets()
                                                             : m_fwdSentCount;
        m_fwdEngineMode = false;
        if (m_lblOutputStatus) {
            if (selectedOutputSource() != ProtocolType::Unknown) {
                m_lblOutputStatus->setText(tr("已停止 (转发 %1 包)").arg(fwdTotal));
                m_lblOutputStatus->setProperty("badge", "info");
                m_lblOutputStatus->style()->unpolish(m_lblOutputStatus);
                m_lblOutputStatus->style()->polish(m_lblOutputStatus);
            } else {
                refreshOutputSourceStatus();
            }
        }
        if (m_engine) { m_engine->deleteLater(); m_engine = nullptr; }
        // 停录: 恢复"录制输入源"/"转发输出源"单选钮可用 + 两卡重新回显
        applyInputSourceSelection();
        applyOutputSourceSelection();
        refreshInputSourceStatus();
    }
}

void ArtNetRecorderMainWindow::onEngineFrameRecorded(qint64 frameIdx, qint64 tsUs) {
    m_lblRecordFrames->setText(QString::number(frameIdx + 1));
    m_lblRecordSecs->setText(QString::number(tsUs / 1000000.0, 'f', 1));
    if (m_lblClockRecInfo)
        m_lblClockRecInfo->setText(tr("⏺ 录制中 — %1 帧 / %2 s")
                                       .arg(frameIdx + 1).arg(tsUs / 1000000.0, 0, 'f', 1));
    // 输出源卡: 每个录制帧同步转发最新帧数据给选定 Sink
    forwardRecordedFrame(frameIdx, tsUs);
}

void ArtNetRecorderMainWindow::onEngineFinished(qint64 frames, qint64 durationUs) {
    m_lblRecordFrames->setText(QString::number(frames));
    m_lblRecordSecs->setText(QString::number(durationUs / 1000000.0, 'f', 2));
    logSuccess(tr("录制完成 — %1 帧, %2 ms").arg(frames).arg(durationUs / 1000));
}

void ArtNetRecorderMainWindow::onEngineError(const QString &err) {
    logError(tr("引擎错误: %1").arg(err));
    setStatusError(err);
}

// onArtNetDmxReceived 已删除: 引擎内置接收器不再用于 UI 录制 (dmxFrameCaptured 无连接),
// 输入源实时显示统一走 onInputSourceFrame ("输入数据"页 IProtocolSource 桥接, 含 Art-Net)

// ============================================================
// 仪表盘"输入源 / 输出源"单选卡 — 选择读取、状态回显、帧桥接
// ============================================================

ProtocolType ArtNetRecorderMainWindow::selectedInputSource() const {
    if (!m_grpInputSel) return ProtocolType::Unknown;   // 未选择 (选择入口在输入页各卡片)
    const int id = m_grpInputSel->checkedId();
    return id >= 0 ? ProtocolType(id) : ProtocolType::Unknown;
}

ProtocolType ArtNetRecorderMainWindow::selectedOutputSource() const {
    if (!m_grpOutputSel) return ProtocolType::Unknown;   // 无输出 (仅录制)
    const int id = m_grpOutputSel->checkedId();
    return id >= 0 ? ProtocolType(id) : ProtocolType::Unknown;  // -1 = "无输出 (仅录制)"
}

// 在"输入数据"页各源参数卡顶部插入"录制输入源"单选钮 (唯一选择入口):
// 非独占 QButtonGroup + autoExclusive=false → 再次点击已选中项可取消选择
void ArtNetRecorderMainWindow::addRecSourceRadio(ProtocolInputTab *data, QFormLayout *form) {
    if (!m_grpInputSel) {
        m_grpInputSel = new QButtonGroup(this);
        m_grpInputSel->setExclusive(false);   // 手动管理互斥, 支持取消选择
    }
    data->radioRecSource = new QRadioButton(tr("录制输入源 (选中 = 唯一录制数据源)"));
    data->radioRecSource->setAutoExclusive(false);
    data->radioRecSource->setToolTip(
        tr("选中后: 本源成为录制唯一输入源, 其他源的\"录制输入源\"与启动按钮禁用;\n"
           "再次点击取消选择, 恢复全部可用; 录制进行中不可换源"));
    m_grpInputSel->addButton(data->radioRecSource, int(data->type));
    connect(data->radioRecSource, &QRadioButton::clicked, this,
            [this, data]{ onInputSourceRadioClicked(data->type); });
    form->insertRow(0, tr("录制选择:"), data->radioRecSource);
}

// 单选钮点击: 选中本源 / 再次点击已选中项 = 取消选择 (录制中禁止换源)
void ArtNetRecorderMainWindow::onInputSourceRadioClicked(ProtocolType type) {
    if (m_engine) { applyInputSourceSelection(); return; }   // 双保险: 录制中单选钮已禁用
    ProtocolInputTab *tab = m_inputTabsData.value(type, nullptr);
    // autoExclusive=false: 点击已选中项会自动取消勾选 → 组内无选中 = 未选择
    if (tab && tab->radioRecSource && tab->radioRecSource->isChecked()) {
        for (auto *t : m_inputTabsData)
            if (t != tab && t->radioRecSource) t->radioRecSource->setChecked(false);
    }
    applyInputSourceSelection();
    refreshInputSourceStatus();
}

// 三态禁用规则统一应用:
//   录制中 → 全部单选钮禁用 (不许换源);
//   已选某源 → 其他 tab 单选钮 + 启动按钮禁用 (本源保持可点以取消选择);
//   未选择 → 全部恢复可用
void ArtNetRecorderMainWindow::applyInputSourceSelection() {
    const ProtocolType sel = selectedInputSource();
    const bool noneSel = (sel == ProtocolType::Unknown);
    const bool recording = (m_engine != nullptr);
    for (auto it = m_inputTabsData.begin(); it != m_inputTabsData.end(); ++it) {
        ProtocolInputTab *t = it.value();
        const bool isSel = !noneSel && (it.key() == sel);
        if (t->radioRecSource)
            t->radioRecSource->setEnabled(!recording && (noneSel || isSel));
        // 启动按钮: 运行中本就被 startInputTab 禁用; 停止后按选择规则恢复
        if (t->btnStart)
            t->btnStart->setEnabled(!recording && !t->source && (noneSel || isSel));
    }
}

// 在"输出数据"页各源参数卡顶部插入"转发输出源"单选钮 (唯一选择入口, 镜像输入源模式):
// 非独占 QButtonGroup + autoExclusive=false → 再次点击已选中项取消选择 = 回落"无输出 (仅录制)"
void ArtNetRecorderMainWindow::addFwdSourceRadio(ProtocolOutputTab *data, QFormLayout *form) {
    if (!m_grpOutputSel) {
        m_grpOutputSel = new QButtonGroup(this);
        m_grpOutputSel->setExclusive(false);   // 手动管理互斥, 支持取消选择
    }
    data->radioFwdSource = new QRadioButton(tr("转发输出源 (选中 = 录制转发目标)"));
    data->radioFwdSource->setAutoExclusive(false);
    data->radioFwdSource->setToolTip(
        tr("选中后: 本目标成为录制唯一转发输出, 其他源的\"转发输出源\"与启动按钮禁用;\n"
           "再次点击取消选择 → 自动回落\"无输出 (仅录制)\"; 录制进行中不可换目标"));
    m_grpOutputSel->addButton(data->radioFwdSource, int(data->type));
    connect(data->radioFwdSource, &QRadioButton::clicked, this,
            [this, data]{ onFwdSourceRadioClicked(data->type); });
    form->insertRow(0, tr("转发选择:"), data->radioFwdSource);
}

// 单选钮点击: 选中本目标 / 再次点击已选中项 = 取消选择 → 自动回落"无输出 (仅录制)"
void ArtNetRecorderMainWindow::onFwdSourceRadioClicked(ProtocolType type) {
    if (m_engine) { applyOutputSourceSelection(); return; }   // 双保险: 录制中单选钮已禁用
    ProtocolOutputTab *tab = m_outputTabsData.value(type, nullptr);
    // autoExclusive=false: 点击已选中项会自动取消勾选 → 回落无输出 (组内恒有选中)
    if (tab && tab->radioFwdSource && tab->radioFwdSource->isChecked()) {
        for (auto *t : m_outputTabsData)
            if (t != tab && t->radioFwdSource) t->radioFwdSource->setChecked(false);
        if (m_rbNoOutput) m_rbNoOutput->setChecked(false);   // 选中 tab 目标 → 取消"无输出"
    } else if (m_rbNoOutput) {
        m_rbNoOutput->setChecked(true);                      // 取消 tab 选择 → 等效选中"无输出"
    }
    applyOutputSourceSelection();
    refreshOutputSourceStatus();
}

// "无输出 (仅录制)" 点击: 取消全部 tab 选择; 再点本项 = 保持选中 (组内恒有选中, 不回空态)
void ArtNetRecorderMainWindow::onNoOutputRadioClicked() {
    if (m_engine) { applyOutputSourceSelection(); return; }   // 双保险: 录制中单选钮已禁用
    if (m_rbNoOutput && !m_rbNoOutput->isChecked())
        m_rbNoOutput->setChecked(true);   // autoExclusive=false 点击已选中项会取消勾选 → 强制回选
    for (auto *t : m_outputTabsData)
        if (t->radioFwdSource) t->radioFwdSource->setChecked(false);
    applyOutputSourceSelection();
    refreshOutputSourceStatus();
}

// 三态禁用规则统一应用 (镜像 applyInputSourceSelection):
//   录制中 → 全部单选钮禁用 (不许换目标);
//   已选某目标 → 其他 tab 单选钮 + 启动按钮禁用 (本源保持可点以取消选择);
//   "无输出 (仅录制)"选中 → 不锁任何 tab (全部可用, 手动启动输出仅作测试与录制无关)
void ArtNetRecorderMainWindow::applyOutputSourceSelection() {
    const ProtocolType sel = selectedOutputSource();
    const bool noneSel = (sel == ProtocolType::Unknown);   // = "无输出"选中 (组内恒有选中)
    const bool recording = (m_engine != nullptr);
    if (m_rbNoOutput) m_rbNoOutput->setEnabled(!recording);
    for (auto it = m_outputTabsData.begin(); it != m_outputTabsData.end(); ++it) {
        ProtocolOutputTab *t = it.value();
        const bool isSel = !noneSel && (it.key() == sel);
        if (t->radioFwdSource)
            t->radioFwdSource->setEnabled(!recording && (noneSel || isSel));
        // 启动按钮: 运行中本就被 startOutputTab 禁用; 停止后按选择规则恢复
        if (t->btnStart)
            t->btnStart->setEnabled(!recording && !t->sink && (noneSel || isSel));
    }
}

// 程序化设置输出源选择 (重演联动: 输出源跟随重演输出):
// 镜像单选钮点击逻辑 — Unknown 回落"无输出 (仅录制)", 协议类型选中对应 tab 单选钮;
// 录制进行中禁止换源 (转发目标锁定), 直接忽略
void ArtNetRecorderMainWindow::setSelectedOutputSource(ProtocolType type) {
    if (m_engine) return;
    if (type == ProtocolType::Unknown) {
        for (auto *t : m_outputTabsData)
            if (t->radioFwdSource) t->radioFwdSource->setChecked(false);
        if (m_rbNoOutput) m_rbNoOutput->setChecked(true);
    } else {
        ProtocolOutputTab *tab = m_outputTabsData.value(type, nullptr);
        if (!tab || !tab->radioFwdSource) return;
        for (auto *t : m_outputTabsData)
            if (t != tab && t->radioFwdSource) t->radioFwdSource->setChecked(false);
        tab->radioFwdSource->setChecked(true);
        if (m_rbNoOutput) m_rbNoOutput->setChecked(false);
    }
    applyOutputSourceSelection();
    refreshOutputSourceStatus();
}

// 输入源卡信息行回显: 显示选中了谁 (名称) + 该源真实数据信息 (统一路径, 含 Art-Net)
void ArtNetRecorderMainWindow::refreshInputSourceStatus() {
    if (!m_lblArtNetStatus) return;   // 卡片未构建 (构造期)
    const ProtocolType sel = selectedInputSource();
    // tab->source 非空 = 输入数据页该源运行中 (stopInputTab 置空)
    ProtocolInputTab *tab = m_inputTabsData.value(sel, nullptr);
    // 下拉回显当前选择 (信号阻塞防回环; ArtRec文件重演等下拉外类型回落"未选择"),
    // 接收控制按钮镜像 tab 启动/停止可用性 (录制中禁启动, 运行中禁启动可停止)
    if (m_cmbInputSrc) {
        const QSignalBlocker blk(m_cmbInputSrc);
        const int idx = m_cmbInputSrc->findData(int(sel));
        m_cmbInputSrc->setCurrentIndex(idx >= 0 ? idx : 0);
        m_cmbInputSrc->setEnabled(m_engine == nullptr);
    }
    const bool hasSel = (sel != ProtocolType::Unknown);
    if (m_btnInputStart)
        m_btnInputStart->setEnabled(hasSel && tab && !tab->source && !m_engine);
    if (m_btnInputStop)
        m_btnInputStop->setEnabled(hasSel && tab && tab->source != nullptr);
    QString text; QString badge;
    if (sel == ProtocolType::Unknown) { text = tr("未选择输入源");  badge = "idle"; }
    else if (!tab)               { text = tr("无输入页");        badge = "error"; }
    else if (tab->source)   { text = tr("运行中 (输入页)"); badge = "ok"; }
    else                    { text = tr("未启动");          badge = "warn"; }
    QString loc;
    if (tab && sel != ProtocolType::Unknown) {
        if (tab->editSerialPort && !tab->editSerialPort->text().trimmed().isEmpty())
            loc = tab->editSerialPort->text().trimmed();
        else if (tab->editFilePath && !tab->editFilePath->text().trimmed().isEmpty())
            loc = QFileInfo(tab->editFilePath->text().trimmed()).fileName();
        else if (tab->spinPort)
            loc = QString::number(tab->spinPort->value());
    }
    if (m_lblArtNetPort)
        m_lblArtNetPort->setText(loc.isEmpty() ? tr("--") : loc);
    m_lblArtNetStatus->setText(text);
    m_lblArtNetStatus->setProperty("badge", badge);
    m_lblArtNetStatus->style()->unpolish(m_lblArtNetStatus);
    m_lblArtNetStatus->style()->polish(m_lblArtNetStatus);
    if (m_lblArtNetPkts)
        m_lblArtNetPkts->setText(QString::number(m_extInputPktCount));
}

// 最近发送帧 DMX 前 16 字节 HEX 预览 (与输入源卡"数据预览"同格式)
static QString dmxHexPreview16(const QByteArray &dmx) {
    const int take = qMin<int>(16, dmx.size());
    QString hex;
    for (int i = 0; i < take; ++i)
        hex += QString("%1 ").arg(uchar(dmx[i]), 2, 16, QChar('0')).toUpper();
    return hex.trimmed();
}

// 记录输出 tab 最近发送帧 → 仪表盘输出源卡"最近 Universe/数据预览" (仅当前选定目标即时回显)
void ArtNetRecorderMainWindow::noteOutputSentFrame(ProtocolOutputTab *tab, quint16 universe,
                                                   const QByteArray &dmx) {
    if (!tab) return;
    tab->lastUniverse = universe;
    tab->lastData = dmx;
    if (selectedOutputSource() != tab->type) return;
    if (m_lblOutLastUniverse)
        m_lblOutLastUniverse->setText(QString("0x%1").arg(universe, 0, 16));
    if (m_lblOutDataHex)
        m_lblOutDataHex->setText(dmxHexPreview16(dmx));
}

// 输出源卡状态行回显: 下拉回显 + 转发控制按钮可用性 + 目标 + 运行/未运行; 无输出 = 仅录制不转发
void ArtNetRecorderMainWindow::refreshOutputSourceStatus() {
    if (!m_lblOutputStatus) return;   // 卡片未构建 (构造期)
    const ProtocolType sel = selectedOutputSource();
    // 下拉回显当前选择 (信号阻塞防回环; Unknown = "无输出 (仅录制)" 首项),
    // 转发控制按钮镜像 tab 启动/停止可用性 (录制中禁启动, 运行中禁启动可停止; 无输出全禁用)
    ProtocolOutputTab *selTab = m_outputTabsData.value(sel, nullptr);
    if (m_cmbOutputSrc) {
        const QSignalBlocker blk(m_cmbOutputSrc);
        m_cmbOutputSrc->setCurrentIndex(qMax(0, m_cmbOutputSrc->findData(int(sel))));
        m_cmbOutputSrc->setEnabled(m_engine == nullptr);
    }
    const bool hasSel = (sel != ProtocolType::Unknown);
    if (m_btnOutputStart)
        m_btnOutputStart->setEnabled(hasSel && selTab && !selTab->sink && !m_engine);
    if (m_btnOutputStop)
        m_btnOutputStop->setEnabled(hasSel && selTab && selTab->sink != nullptr);
    // 端口/通道: 串口类显示串口号, 网络类显示 目标IP:端口 (切源时按新 tab 配置回显)
    QString loc;
    if (hasSel && selTab) {
        if (selTab->editSerialPort && !selTab->editSerialPort->text().trimmed().isEmpty())
            loc = selTab->editSerialPort->text().trimmed();
        else if (selTab->key == "dmx512")
            loc = dmxOutputSummary(selTab);   // DMX512 多串口回退: "COM3→u0 COM4→u1"
        else if (selTab->editRemoteAddr && !selTab->editRemoteAddr->text().trimmed().isEmpty())
            loc = selTab->editRemoteAddr->text().trimmed()
                  + (selTab->spinRemotePort ? QString(":%1").arg(selTab->spinRemotePort->value())
                                            : QString());
    }
    if (m_lblOutPort) m_lblOutPort->setText(loc.isEmpty() ? tr("--") : loc);
    // 最近发送帧信息 (各 tab 保留自己的最近帧, 切源回显对应 tab 的)
    const bool hasLast = hasSel && selTab && !selTab->lastData.isEmpty();
    if (m_lblOutLastUniverse)
        m_lblOutLastUniverse->setText(hasLast ? QString("0x%1").arg(selTab->lastUniverse, 0, 16)
                                              : tr("--"));
    if (m_lblOutDataHex)
        m_lblOutDataHex->setText(hasLast ? dmxHexPreview16(selTab->lastData) : tr("--"));
    if (sel == ProtocolType::Unknown) {
        m_lblOutputStatus->setText(tr("不转发"));
        m_lblOutputStatus->setProperty("badge", "idle");
    } else {
        ProtocolOutputTab *tab = m_outputTabsData.value(sel, nullptr);
        QString target;
        if (tab && sel == ProtocolType::ArtNet && !tab->targets.isEmpty()) {
            // 多目标列表非空: 录制转发走引擎侧全部目标 (概要显示)
            target = tr("%1 个目标 [%2:%3%4]")
                         .arg(tab->targets.size())
                         .arg(tab->targets.first().first)
                         .arg(tab->targets.first().second)
                         .arg(tab->targets.size() > 1 ? tr(",…") : QString());
        } else if (tab) {
            if (tab->editSerialPort && !tab->editSerialPort->text().trimmed().isEmpty())
                target = tab->editSerialPort->text().trimmed();
            else if (tab->key == "dmx512")
                target = dmxOutputSummary(tab);   // DMX512 多串口回退: "COM3→u0 COM4→u1"
            else if (tab->editRemoteAddr)
                target = QString("%1:%2")
                    .arg(tab->editRemoteAddr->text().trimmed().isEmpty()
                             ? tr("组播") : tab->editRemoteAddr->text().trimmed())
                    .arg(tab->spinRemotePort ? tab->spinRemotePort->value() : 5568);
        }
        if (!tab) {
            m_lblOutputStatus->setText(tr("无输出页"));
            m_lblOutputStatus->setProperty("badge", "error");
        } else if (tab->sink) {
            m_lblOutputStatus->setText(tr("运行中 → %1").arg(target));
            m_lblOutputStatus->setProperty("badge", "ok");
        } else {
            m_lblOutputStatus->setText(tr("%1 → %2 (未运行)").arg(protocolTypeToString(sel), target));
            m_lblOutputStatus->setProperty("badge", "warn");
        }
    }
    m_lblOutputStatus->style()->unpolish(m_lblOutputStatus);
    m_lblOutputStatus->style()->polish(m_lblOutputStatus);
}

// 输入数据页选定外部源的帧桥接: 更新转发取样缓存 + 仪表盘信息行 + 注入引擎缓存
void ArtNetRecorderMainWindow::onInputSourceFrame(ProtocolType type, const LightFrame &f) {
    if (selectedInputSource() != type) return;   // 仅桥接当前选定外部输入源
    m_recInputCache.insert(f.universe, f.dmxData);
    m_extInputPktCount++;
    if (m_lblArtNetPkts) m_lblArtNetPkts->setText(QString::number(m_extInputPktCount));
    if (m_lblLastUniverse)
        m_lblLastUniverse->setText(QString("0x%1").arg(quint16(f.universe), 0, 16));
    if (m_lblLastUniverseData) {
        const int take = qMin<int>(16, f.dmxData.size());
        QString hex;
        for (int i = 0; i < take; ++i)
            hex += QString("%1 ").arg(uchar(f.dmxData[i]), 2, 16, QChar('0')).toUpper();
        m_lblLastUniverseData->setText(hex.trimmed());
        m_lblLastUniverseData->setToolTip(
            tr("Universe 0x%1, %2 字节有效").arg(quint16(f.universe), 0, 16).arg(f.dmxData.size()));
    }
    if (m_lblArtNetStatus && m_lblArtNetStatus->property("badge").toString() != "ok") {
        m_lblArtNetStatus->setText(tr("收集中 (外部源)"));
        m_lblArtNetStatus->setProperty("badge", "ok");
        m_lblArtNetStatus->style()->unpolish(m_lblArtNetStatus);
        m_lblArtNetStatus->style()->polish(m_lblArtNetStatus);
    }
    // 引擎注入: 录制中更新 Universe 缓存供时钟节拍采样 (useExternalInput=false 时忽略)
    if (m_engine) m_engine->injectExternalInputFrame(f.universe, f.dmxData);
}

// Art-Net 目标列表: 按 targets[idx] 在表格末尾追加一行 (#序号 | ip:端口 | 0)
// (btnAdd 与 loadUiConfig 恢复共用)
void ArtNetRecorderMainWindow::appendArtNetTargetRow(ProtocolOutputTab *tab, int idx) {
    if (!tab || !tab->tblTargets || idx < 0 || idx >= tab->targets.size()) return;
    QTableWidget *tbl = tab->tblTargets;
    const int row = tbl->rowCount();
    tbl->insertRow(row);
    tbl->setItem(row, 0, new QTableWidgetItem(QString("#%1").arg(idx + 1)));
    tbl->setItem(row, 1, new QTableWidgetItem(
        QString("%1:%2").arg(tab->targets[idx].first).arg(tab->targets[idx].second)));
    tbl->setItem(row, 2, new QTableWidgetItem("0"));
}

// 录制中刷新目标列表"已发送"列: 引擎侧多目标转发仅提供总发包数
// (OutputManager::totalPacketsSent), 各目标行显示同一总数
void ArtNetRecorderMainWindow::refreshArtNetTargetsSent() {
    ProtocolOutputTab *tab = m_outputTabsData.value(ProtocolType::ArtNet, nullptr);
    if (!tab || !tab->tblTargets) return;
    const quint64 total = (m_engine && m_fwdEngineMode) ? m_engine->forwardedPackets() : 0;
    for (int i = 0; i < tab->tblTargets->rowCount(); ++i)
        if (auto *it = tab->tblTargets->item(i, 2)) it->setText(QString::number(total));
}

// 每个录制帧回调: 按录制 Universe 列表从取样缓存取最新帧, 发给选定输出 Sink
void ArtNetRecorderMainWindow::forwardRecordedFrame(qint64 frameIndex, qint64 timestampUs) {
    // Art-Net 多目标模式: 转发在引擎侧 OutputManager 完成, UI 仅节流刷新显示
    if (m_fwdEngineMode) {
        if (frameIndex % 10 == 0) {
            refreshArtNetTargetsSent();
            if (m_lblFwdSent)
                m_lblFwdSent->setText(tr("已转发 %1 包").arg(m_engine ? m_engine->forwardedPackets() : 0));
            // "实时输出"页: 引擎侧发送 UI 层无逐帧回调, 用每 Universe 最新缓存帧节流写入
            for (const quint16 u : m_recUniverses) {
                const auto it = m_recInputCache.constFind(u);
                if (it != m_recInputCache.constEnd())
                    feedLiveUniverse(false, u, it.value(), timestampUs);
            }
        }
        return;
    }
    if (!m_recFwdTab || !m_recFwdTab->sink) return;
    for (const quint16 u : m_recUniverses) {
        const auto it = m_recInputCache.constFind(u);
        if (it == m_recInputCache.constEnd()) continue;   // 该 Universe 尚无数据
        LightFrame f;
        f.sourceProtocol = m_recFwdTab->type;
        f.universe       = u;
        f.dmxData        = it.value();
        f.timestampUs    = timestampUs;
        f.sequence       = quint32(frameIndex & 0xFF);
        if (m_recFwdTab->sink->sendFrame(f)) {
            m_fwdSentCount++;
            noteOutputSentFrame(m_recFwdTab, u, f.dmxData);
            // 输出数据页实时显示 (与"测试发送/重演"同路径): 计数 + 柱状图 + 通道信息行
            m_recFwdTab->sentCount++;
            if (m_recFwdTab->lblSentCount)
                m_recFwdTab->lblSentCount->setText(QString::number(m_recFwdTab->sentCount));
            if (m_recFwdTab->bars) m_recFwdTab->bars->setData(f.dmxData);
            updateChannelPanel(m_recFwdTab->lblChanInfo, u,
                               m_clock ? double(m_clock->frameRate()) : 0.0,
                               m_recFwdTab->sentCount, timestampUs);
            // "实时输出"独立页: 转发数据按域写入
            feedLiveUniverse(false, u, f.dmxData, timestampUs);
        }
    }
    if (m_lblFwdSent) m_lblFwdSent->setText(tr("已转发 %1 包").arg(m_fwdSentCount));
}

void ArtNetRecorderMainWindow::onClockLooped(int cnt) {
    logSuccess(tr("时钟循环回零 — 第 %1 次").arg(cnt));
}

// ============================================================
// 启动 / 停止 / 重置 (覆盖 TestWindowBase)
// ============================================================
// ============================================================
// 仪表盘"▶ 开始录制 / ■ 停止录制" → RecorderEngine 生产录制管线
// 配置来源: 输出文件/Universe = 录制引擎卡片; 同步源/帧率/端口/媒体文件 = "时间码源配置"卡
// ============================================================
static QList<quint16> parseRecUniverseList(const QString &str) {
    // 与 CLI parseUniverseList 同规则: 先按 16 进制解析, 失败再按 10 进制
    QList<quint16> result;
    const QStringList parts = str.split(',', Qt::SkipEmptyParts);
    for (const QString &part : parts) {
        const QString t = part.trimmed();
        bool ok = false;
        quint16 u = quint16(t.toInt(&ok, 16));
        if (!ok) u = quint16(t.toInt(&ok, 10));
        if (ok) result.append(u);
    }
    return result;
}

void ArtNetRecorderMainWindow::onRecordStartClicked() {
    if (m_engine) {
        logWarn(tr("录制引擎已在运行, 请先停止"));
        return;
    }

    const QString path = m_editRecFile->text().trimmed();
    if (path.isEmpty()) {
        logError(tr("请先选择录制输出文件 (.artrec)"));
        return;
    }
    const QList<quint16> universes = parseRecUniverseList(m_editRecUniverse->text());
    if (universes.isEmpty()) {
        logError(tr("Universe 列表为空或格式错误 (示例: 0,1,2,3)"));
        return;
    }

    // 同步源取自"时间码源"页的类型选择 (与手动启动时钟共用一套配置)
    const auto clkType = static_cast<SyncClockType>(m_cmbClockType->currentData().toInt());
    RecorderEngine::SyncSource src = RecorderEngine::SyncSource::InternalClock;
    switch (clkType) {
        case SyncClockType::InternalTimer:    src = RecorderEngine::SyncSource::InternalClock;   break;
        case SyncClockType::VideoFile:        src = RecorderEngine::SyncSource::VideoFile;       break;
        case SyncClockType::AudioFile:        src = RecorderEngine::SyncSource::AudioFile;       break;
        case SyncClockType::ArtNetTimeCode:   src = RecorderEngine::SyncSource::ArtNetTimeCode;  break;
        case SyncClockType::MidiMTC:          src = RecorderEngine::SyncSource::MidiMTC;         break;
        case SyncClockType::TimecodeFile:     src = RecorderEngine::SyncSource::TimecodeFile;    break;
        case SyncClockType::Unknown:          src = RecorderEngine::SyncSource::InternalClock;   break;
    }
    QString mediaPath;
    if (src == RecorderEngine::SyncSource::VideoFile
        || src == RecorderEngine::SyncSource::AudioFile) {
        // 时间码源媒体文件 = 本页"媒体文件"行 (音视频源联动录制的主时钟文件, 由播放器播放)
        mediaPath = m_editMediaFile ? m_editMediaFile->text().trimmed() : QString();
        if (mediaPath.isEmpty()) {
            logError(tr("请先选择时间码源的媒体文件"));
            return;
        }
    }

    RecorderEngine::Config cfg;
    cfg.outputFilePath = path;
    cfg.syncSource     = src;
    cfg.mediaFilePath  = mediaPath;
    cfg.universes      = universes;
    // 帧率策略: 只有"内置定时器"允许手动设置帧率 (m_spinFps 仅该类型可见);
    // 视频: 帧率 = 文件实际帧率, FFmpeg 自动探测, 探测不到拒绝启动 (无时间码则提示);
    //       视频文件若无音频轨仅警告不拦截;
    // 音频: 无视频帧率, 录制节拍默认 30fps, 但文件必须含音频轨 (无声音则拒绝启动);
    // MIDI MTC: 实际帧率由外部时码决定 (信号驱动, 首帧到达后引擎采用检测值写文件头),
    //   这里传 m_spinFps 仅作首帧前的占位初值;
    // ArtNet TimeCode: UI 入口已移除 (引擎侧仍支持), 文件头强依赖 cfg.frameRate>0, 同样占位
    const bool isVideoSrc = (clkType == SyncClockType::VideoFile);
    const bool isAudioSrc = (clkType == SyncClockType::AudioFile);
    const bool isMediaSrc = isVideoSrc || isAudioSrc;
    if (isMediaSrc) {
        const MediaProbeResult probe = probeMediaFile(mediaPath);
        if (isVideoSrc) {
            if (probe.fps <= 0) {
                logError(tr("无法探测媒体帧率 (FFmpeg 不可用或文件无有效视频帧率), 已拒绝启动录制"));
                return;
            }
            cfg.frameRate = probe.fps;
#if defined(ARTNET_WITH_FFMPEG)
            if (!probe.hasAudio)
                logWarn(tr("视频文件无音频轨 (仅提示, 不影响录制)"));
#endif
        } else {
#if defined(ARTNET_WITH_FFMPEG)
            if (!probe.hasAudio) {
                logError(tr("该文件没有音频轨, 无法作为音频时间码源, 已拒绝启动录制"));
                return;
            }
#endif
            // 音频文件无帧率概念: 录制节拍默认 30fps (主时钟为播放器位置)
            cfg.frameRate = probe.fps > 0 ? probe.fps : 30;
        }
    } else {
        cfg.frameRate = m_spinFps->value();
    }
    cfg.maxDurationUs  = 0;   // 手动停止
    // Art-Net 接收端口/绑定地址不再透传: UI 统一走外部输入 (useExternalInput=true),
    // 引擎不创建内置接收器; 接收参数由"输入数据"页 Art-Net tab 承担
    // 不存在循环播放 (cfg.loopOnEnd 保持默认 false)

    // MIDI 时间码源: 输入端口必选; 启动=等待 MTC 信号 (信号驱动启停);
    // 勾选"同步输出"→ 收到的 MTC 原样转发到所选输出端口
    const bool isMidiSrc = (clkType == SyncClockType::MidiMTC);
    if (isMidiSrc) {
        const QString midiIn = m_cmbMidiIn ? m_cmbMidiIn->currentText().trimmed() : QString();
        if (midiIn.isEmpty()) {
            logError(tr("未选择 MIDI 输入端口 (本机未枚举到 MIDI 输入设备)"));
            return;
        }
        cfg.midiInputDeviceName = midiIn;
        cfg.midiWaitSignal = true;
        if (m_chkMidiThru && m_chkMidiThru->isChecked()) {
            const QString midiOut = m_cmbMidiOut ? m_cmbMidiOut->currentText().trimmed() : QString();
            if (midiOut.isEmpty()) {
                logError(tr("已勾选\"同步输出\", 但未选择 MIDI 输出端口"));
                return;
            }
            cfg.midiThruEnabled = true;
            cfg.midiOutputDeviceName = midiOut;
        }
    }

    // 输入源 (仪表盘"输入源"卡): 统一单一路径 — 无论选中哪个源 (含 Art-Net),
    // 都录"输入数据"页已启动的 IProtocolSource, 经 injectExternalInputFrame 注入
    // 引擎缓存; 引擎一律不创建内置接收器 (内置接收器仅 CLI/生产路径使用)
    const ProtocolType inSel = selectedInputSource();
    if (inSel == ProtocolType::Unknown) {
        logError(tr("请先在输入数据页选择录制输入源 (各源卡片上的\"录制输入源\"单选钮)"));
        return;
    }
    {
        ProtocolInputTab *inTab = m_inputTabsData.value(inSel, nullptr);
        if (!inTab || !inTab->source) {
            logError(tr("请先在输入数据页启动 %1 源").arg(protocolTypeToString(inSel)));
            return;
        }
    }
    cfg.useExternalInput = true;
    m_extInputPktCount = 0;
    m_recInputCache.clear();
    m_recUniverses = universes;

    // 输出源 (选择入口在"输出数据"页各卡片"转发输出源"单选钮): 未选择 = 不转发;
    // Art-Net 且目标列表非空 → 引擎侧多目标转发 (cfg.outputTargets, 不启动 tab Sink);
    // 其余 (单目标) → 选定 Sink 未运行则用页面现有配置自动启动, 停录同时停掉
    // (手动启动的不动), 转发在 UI 层按录制帧进行 (forwardRecordedFrame)。
    // 自动启动失败仅记错误并继续录制 (不转发)
    m_recFwdTab = nullptr;
    m_fwdSinkAutoStarted = false;
    m_fwdEngineMode = false;
    m_fwdSentCount = 0;
    const ProtocolType outSel = selectedOutputSource();
    if (outSel != ProtocolType::Unknown) {
        ProtocolOutputTab *outTab = m_outputTabsData.value(outSel, nullptr);
        if (!outTab) {
            logError(tr("无 %1 输出页, 本次录制不转发").arg(protocolTypeToString(outSel)));
        } else if (outSel == ProtocolType::ArtNet && !outTab->targets.isEmpty()) {
            // 多目标: 目标列表逐项映射为引擎输出目标 (过滤录制 Universe 列表,
            // 与 UI 层单目标转发过滤一致); 引擎 OutputManager 每帧向全部目标发送
            for (const auto &tp : outTab->targets) {
                OutputTargetConfig t;
                t.type            = OutputType::ArtNet;
                t.artNetIp        = tp.first;
                t.artNetPort      = quint16(tp.second);
                t.filterUniverses = universes;
                t.enabled         = true;
                cfg.outputTargets.append(t);
            }
            cfg.enablePassthrough = true;
            m_fwdEngineMode = true;
            logInfo(tr("录制转发: 引擎侧多目标转发 (%1 个 Art-Net 目标)").arg(outTab->targets.size()));
        } else {
            if (!outTab->sink) {
                startOutputTab(outTab);
                m_fwdSinkAutoStarted = (outTab->sink != nullptr);
            }
            if (outTab->sink) m_recFwdTab = outTab;
            else logError(tr("%1 Sink 启动失败, 本次录制不转发").arg(protocolTypeToString(outSel)));
        }
    }

    // 音视频源: 联动录制 — 以"时间码源配置"卡"媒体文件"为主时钟文件, 由播放器播放,
    // PlayerSyncClock (播放器位置) 注入引擎 externalClock, 时间码与所看/所听严格一致;
    // 启停入口 = 播放器 ▶/■ (页内按钮隐藏), 播完 mediaEnded 自动停录
    m_engine = new RecorderEngine(this);
    if (isMediaSrc) {
        // 录制启动一律以 m_editMediaFile 为准: 播放器当前文件不符则重新载入
        // (允许用户此前在播放器另开文件预览, 但主时钟文件必须是时间码源媒体文件)
        if (m_mediaPlayer->filePath() != mediaPath) {
            m_mediaPlayer->openFile(mediaPath);
        }
        m_mediaPlayer->setTimecodeFrameRate(cfg.frameRate);
        cfg.externalClock = new PlayerSyncClock(m_mediaPlayer, cfg.frameRate, m_engine);
    }
    connect(m_engine, &RecorderEngine::stateChanged,        this, &ArtNetRecorderMainWindow::onEngineStateChanged);
    connect(m_engine, &RecorderEngine::frameRecorded,       this, &ArtNetRecorderMainWindow::onEngineFrameRecorded);
    connect(m_engine, &RecorderEngine::recordingFinished,   this, &ArtNetRecorderMainWindow::onEngineFinished);
    connect(m_engine, &RecorderEngine::errorOccurred,       this, &ArtNetRecorderMainWindow::onEngineError);
    // 引擎状态文本: 仅在引擎已释放后显示 (如 "MIDI 信号中断, 已停止录制"),
    // 录制中的周期状态不覆盖帧数回显
    connect(m_engine, &RecorderEngine::statusUpdate, this, [this](const QString &s){
        if (!m_engine && m_lblClockRecInfo) m_lblClockRecInfo->setText(QString("⏹ %1").arg(s));
    });

    if (!m_engine->start(cfg)) {
        logError(tr("录制启动失败: %1").arg(path));
        m_engine->deleteLater();
        m_engine = nullptr;
        return;
    }
    // 音视频源: 引擎已就绪, 播放器开始播放主时钟文件 (PlayerSyncClock 随即跟位置出帧)
    if (isMediaSrc) m_mediaPlayer->play();

    m_btnStart->setEnabled(false);
    m_btnStop->setEnabled(true);
    m_editRecFile->setEnabled(false);
    m_editRecUniverse->setEnabled(false);
    // "时间码源配置"卡同步进入运行态 (启停按钮共用一套流程)
    if (m_btnClkStart) m_btnClkStart->setEnabled(false);
    if (m_btnClkStop)  m_btnClkStop->setEnabled(true);
    if (m_cmbClockType) m_cmbClockType->setEnabled(false);
    if (m_lblClockRecInfo) {
        m_lblClockRecInfo->setText(isMidiSrc
            ? tr("⏳ 等待 MTC 信号 (到达自动开始录制, 中断 >2s 自动停止)")
            : tr("⏳ 等待输入源首帧 (到达自动开始录制) → %1").arg(QFileInfo(path).fileName()));
    }
    // 仪表盘联动: 引擎内部时钟 tick 计数 (手动时钟在跑时不重复计数);
    // 输入数据显示统一走"输入数据"页源桥接 (onInputSourceFrame), 引擎内置接收器不用于 UI
    connect(m_engine, &RecorderEngine::clockTick, this, [this, clkType](qint64 frameIdx, qint64 tsUs){
        if (m_clock) return;
        m_tickCount++;
        const int fps = m_engine ? m_engine->frameRate() : 30;
        updateClockDisplay(tsUs, frameIdx, fps, clkType);
    });
    // 输入源/输出源卡回显 (录制链路运行态; 输入源显示"运行中 (输入页)")
    applyInputSourceSelection();    // 录制中: "录制输入源"单选钮全部禁用 (不许换源)
    applyOutputSourceSelection();   // 录制中: "转发输出源"单选钮全部禁用 (不许换目标)
    refreshInputSourceStatus();
    refreshOutputSourceStatus();
    if (m_lblFwdSent) m_lblFwdSent->setText(tr("已转发 0 包"));

    if (isMidiSrc) {
        logSuccess(tr("已启动, 等待 MTC 信号 → %1 (输入端口: %2%3, 帧率=信号检测值)")
                       .arg(path).arg(cfg.midiInputDeviceName)
                       .arg(cfg.midiThruEnabled ? QString(", 同步输出: %1").arg(cfg.midiOutputDeviceName)
                                                : QString()));
    } else {
        logSuccess(tr("录制已启动 → %1 (%2 个 Universe @ %3fps, 同步源 %4)")
                       .arg(path).arg(universes.size()).arg(cfg.frameRate)
                       .arg(RecorderEngine::syncSourceToString(src)));
    }
}

void ArtNetRecorderMainWindow::onRecordStopClicked() {
    if (!m_engine) return;
    m_engine->stop();   // 触发 stateChanged(Stopped) → 恢复按钮/释放引擎
}

void ArtNetRecorderMainWindow::onStartClicked() {
    // 统一入口: 启动时间码 = 启动录制 (引擎内部时钟+接收+写文件, 时钟参数透传本页配置)
    onRecordStartClicked();
}

void ArtNetRecorderMainWindow::onStopClicked() {
    // 联动: 时间码源停止 → 时间源模式重演一同停止 (重演专用时钟驱动的一并停表)
    if (m_replayExtActive) {
        m_replayExtActive = false;
        stopReplayOwnClock();
        m_replayReader.close();
        logInfo(tr("时间源停止, 重演联动停止 (当前时间源)"));
        refreshReplayUi();
    }
    // 统一入口: 停止时间码 = 停止录制
    onRecordStopClicked();
}

void ArtNetRecorderMainWindow::onResetClicked() {
    onStopClicked();
    m_tickCount = 0;
    m_lblRecordFrames->setText("0");
    m_lblRecordSecs->setText("0.00");
    m_extInputPktCount = 0;
    m_fwdSentCount = 0;
    m_recInputCache.clear();
    m_recUniverses.clear();
    m_lblLastUniverse->setText("--");
    m_lblLastUniverseData->setText("--");
    // 输入源/输出源卡重新回显 (计数复位 + 当前选择状态)
    refreshInputSourceStatus();
    refreshOutputSourceStatus();
    refreshArtNetTargetsSent();   // Art-Net 目标列表"已发送"列清零
    if (m_lblFwdSent) m_lblFwdSent->setText(tr("已转发 0 包"));
    setStatusNeutral(tr("已重置"));
    logInfo(tr("面板已重置"));
}

// ============================================================
// 文件: 打开 + 预览
// ============================================================
void ArtNetRecorderMainWindow::onBtnOpenFileClicked() {
    auto path = QFileDialog::getOpenFileName(this, tr("选择 .artrec 文件"),
                                             QString(),
                                             tr("ArtRec Files (*.artrec);;All (*)"));
    if (path.isEmpty()) return;

    ArtRecReader reader;
    if (!reader.open(path)) {
        logError(tr("ArtRecReader 打开失败: %1").arg(path));
        setStatusError(tr("文件打开失败"));
        return;
    }

    const auto &h = reader.header();
    m_lblFilePath->setText(path);
    m_lblFileHeaderVersion->setText(QString("0x%1").arg(h.version, 0, 16));
    m_lblFileFps->setText(QString::number(h.frameRate));
    m_lblFileTotalFrames->setText(QString::number(h.totalFrames));
    m_lblFileDuration->setText(tr("%1 ms").arg(h.totalDurationUs / 1000));
    m_lblFileUniverseCount->setText(QString::number(h.universeCount));

    // 帧预览
    m_tblFileFrames->setRowCount(0);
    int row = 0;
    qint64 frameIdx, tsUs;
    QMap<int, QByteArray> data;
    while (row < 200 && reader.readNextFrame(frameIdx, tsUs, data)) {
        m_tblFileFrames->insertRow(row);
        m_tblFileFrames->setItem(row, 0, new QTableWidgetItem(QString::number(frameIdx)));
        m_tblFileFrames->setItem(row, 1, new QTableWidgetItem(QString::number(tsUs)));
        m_tblFileFrames->setItem(row, 2, new QTableWidgetItem(QString::number(row)));
        m_tblFileFrames->setItem(row, 3, new QTableWidgetItem(QString::number(data.size())));
        row++;
    }

    logSuccess(tr("已打开 .artrec — %1 帧, %2 宇宙").arg(h.totalFrames).arg(h.universeCount));
    setStatusOk(tr("已加载 %1").arg(QFileInfo(path).fileName()));
}

// ============================================================
// 页面 3: 输入数据 — 协议 Source Tab
// ============================================================
QWidget *ArtNetRecorderMainWindow::buildPageInputData() {
    auto *page = new QWidget();
    auto *root = new QVBoxLayout(page);
    root->setContentsMargins(16, 16, 16, 16);
    root->setSpacing(14);

    // 说明
    auto *hint = new QLabel(tr("协议输入端测试 — 直接连接 IProtocolSource (ArtNet / NPU / DMX512 / RDM / ArtRecFile) "
                                "实时显示收到的帧、Universe 分布、DMX 通道峰值."));
    hint->setStyleSheet("color: #4b6584; font-size: 11px; padding: 2px 4px;");
    hint->setWordWrap(true);
    root->addWidget(hint);

    m_inputTabs = new QTabWidget(page);
    m_inputTabs->setDocumentMode(true);

    // 5 个 tab
    auto *artnetData = new ProtocolInputTab{ProtocolType::ArtNet};
    auto *npuData    = new ProtocolInputTab{ProtocolType::Npu};
    auto *dmxData    = new ProtocolInputTab{ProtocolType::Dmx512};
    auto *sacnData   = new ProtocolInputTab{ProtocolType::Sacn};
    auto *fileData   = new ProtocolInputTab{ProtocolType::ArtRecFile};

    artnetData->key = "artnet";
    npuData->key    = "npu";
    dmxData->key    = "dmx512";
    sacnData->key   = "sacn";
    fileData->key   = "artrecfile";

    m_inputTabsData[ProtocolType::ArtNet]     = artnetData;
    m_inputTabsData[ProtocolType::Npu]        = npuData;
    m_inputTabsData[ProtocolType::Dmx512]     = dmxData;
    m_inputTabsData[ProtocolType::Sacn]       = sacnData;
    m_inputTabsData[ProtocolType::ArtRecFile] = fileData;

    m_inputTabs->addTab(buildInputTabArtNet(artnetData),     tr("🎨  ArtNet (UDP 6454)"));
    m_inputTabs->addTab(buildInputTabNpu(npuData),           tr("🟠  MA MA-Net2 (组播 29998/29999)"));
    m_inputTabs->addTab(buildInputTabDmx512(dmxData),        tr("🔌  DMX512 (串口)"));
    m_inputTabs->addTab(buildInputTabSacn(sacnData),         tr("🟣  sACN / E1.31 (UDP 5568)"));
    m_inputTabs->addTab(buildInputTabArtRecFile(fileData),   tr("📂  ArtRec File (离线重演)"));

    root->addWidget(m_inputTabs, 1);
    return page;
}

// --- Tab 工厂: 参数配置 + 实时面板 + Universe 峰值表 ---
QWidget *ArtNetRecorderMainWindow::buildInputTabArtNet(ProtocolInputTab *data) {
    auto *page = new QWidget();
    auto *root = new QGridLayout(page);
    root->setContentsMargins(14, 14, 14, 14);
    root->setHorizontalSpacing(12);
    root->setVerticalSpacing(12);

    // === 配置 ===
    {
        auto *body = new QWidget();
        auto *form = new QFormLayout(body);
        form->setContentsMargins(0, 0, 0, 0);
        form->setSpacing(6);
        form->setLabelAlignment(Qt::AlignRight);

        data->editBindAddr = new QLineEdit("0.0.0.0", body);
        data->spinPort     = new QSpinBox(body); data->spinPort->setRange(1024, 65535); data->spinPort->setValue(6454);

        form->addRow(tr("绑定地址:"), data->editBindAddr);
        form->addRow(tr("监听端口:"), data->spinPort);

        auto *btnRow = new QHBoxLayout();
        data->btnStart = new QPushButton(tr("▶ 开始接收")); data->btnStart->setProperty("action", "start");
        data->btnStop  = new QPushButton(tr("■ 停止"));     data->btnStop->setProperty("action", "stop");
        data->btnStop->setEnabled(false);
        btnRow->addWidget(data->btnStart); btnRow->addWidget(data->btnStop); btnRow->addStretch();
        form->addRow(tr("操作:"), [&]{ auto *w=new QWidget(); w->setLayout(btnRow); return w; }());

        connect(data->btnStart, &QPushButton::clicked, this, [this,data]{ startInputTab(data); });
        connect(data->btnStop,  &QPushButton::clicked, this, [this,data]{ stopInputTab(data); });

        addRecSourceRadio(data, form);   // 参数卡顶部: "录制输入源"单选钮 (选择入口)
        root->addWidget(createCard(tr("ArtNet 参数"), body), 0, 0);
    }

    // === 实时面板 ===
    {
        auto *body = new QWidget();
        auto *form = new QFormLayout(body);
        form->setContentsMargins(0, 0, 0, 0);
        form->setSpacing(6);
        form->setLabelAlignment(Qt::AlignRight);

        data->lblStatus = new QLabel(tr("未启动"));
        data->lblStatus->setProperty("role", "badge");
        data->lblStatus->setProperty("badge", "warn");
        form->addRow(createValLabel(tr("状态:")), data->lblStatus);

        auto *c1 = new QHBoxLayout();
        data->lblFrameCount = createValNumber(tr("0"), 18);
        c1->addWidget(data->lblFrameCount); c1->addStretch();
        form->addRow(createValLabel(tr("总帧:")), [&]{ auto *w=new QWidget(); w->setLayout(c1); return w; }());

        auto *c2 = new QHBoxLayout();
        data->lblUniverse = createValNumber(tr("--"), 16);
        c2->addWidget(data->lblUniverse); c2->addStretch();
        form->addRow(createValLabel(tr("最近 Universe:")), [&]{ auto *w=new QWidget(); w->setLayout(c2); return w; }());

        auto *c3 = new QHBoxLayout();
        data->lblTs = createValNumber(tr("--"), 14);
        c3->addWidget(data->lblTs); c3->addStretch();
        form->addRow(createValLabel(tr("时间戳 (us):")), [&]{ auto *w=new QWidget(); w->setLayout(c3); return w; }());

        data->lblDataHex = new QLabel(tr("--"));
        data->lblDataHex->setStyleSheet("font-family: Consolas, monospace; color: #00d4ff; font-size: 11px;");
        data->lblDataHex->setWordWrap(true);
        form->addRow(createValLabel(tr("DMX 前 16B:")), data->lblDataHex);

        root->addWidget(createCard(tr("实时数据"), body), 0, 1);

        // === 数据监视卡片 (512 通道, 跨整行) ===
        auto *dataCard = createCard(tr("输入数据监视 (512 CH)"),
                                    createChannelPanel(&data->lblChanInfo, &data->bars, page));
        dataCard->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
        root->addWidget(dataCard, 1, 0, 1, 2);

    }

    root->setColumnStretch(0, 1);
    root->setColumnStretch(1, 1);
    root->setRowStretch(0, 0);
    root->setRowStretch(1, 1);
    return page;
}

// 其他 4 个输入 tab 结构相同, 只有默认参数和协议名不同 — 简化实现 (占位 + 共享实时面板)
QWidget *ArtNetRecorderMainWindow::buildInputTabDmx512(ProtocolInputTab *data) {
    auto *page = new QWidget();
    auto *root = new QGridLayout(page);
    root->setContentsMargins(14, 14, 14, 14);
    root->setHorizontalSpacing(12);
    root->setVerticalSpacing(12);

    // 配置
    {
        auto *body = new QWidget();
        auto *form = new QFormLayout(body);
        form->setContentsMargins(0, 0, 0, 0);
        form->setSpacing(6);
        form->setLabelAlignment(Qt::AlignRight);

        data->editSerialPort = new QLineEdit("COM3", body);

        auto *baud = new QComboBox(body);
        baud->addItem("250000 (DMX512 默认)", 250000);
        baud->addItem("115200", 115200);

        form->addRow(tr("串口:"), data->editSerialPort);
        form->addRow(tr("波特率:"), baud);

        auto *btnRow = new QHBoxLayout();
        data->btnStart = new QPushButton(tr("▶ 开始接收")); data->btnStart->setProperty("action", "start");
        data->btnStop  = new QPushButton(tr("■ 停止"));     data->btnStop->setProperty("action", "stop");
        data->btnStop->setEnabled(false);
        btnRow->addWidget(data->btnStart); btnRow->addWidget(data->btnStop); btnRow->addStretch();
        form->addRow(tr("操作:"), [&]{ auto *w=new QWidget(); w->setLayout(btnRow); return w; }());

        connect(data->btnStart, &QPushButton::clicked, this, [this,data]{ startInputTab(data); });
        connect(data->btnStop,  &QPushButton::clicked, this, [this,data]{ stopInputTab(data); });

        addRecSourceRadio(data, form);   // 参数卡顶部: "录制输入源"单选钮 (选择入口)
        root->addWidget(createCard(tr("DMX512 参数"), body), 0, 0);
    }

    // 实时面板 (复用 ArtNet 模板)
    auto *rt = new QWidget();
    auto *form = new QFormLayout(rt);
    form->setContentsMargins(0, 0, 0, 0); form->setSpacing(6); form->setLabelAlignment(Qt::AlignRight);
    data->lblStatus=new QLabel(tr("未启动")); data->lblStatus->setProperty("role","badge"); data->lblStatus->setProperty("badge","warn");
    data->lblFrameCount=createValNumber(tr("0"),18); data->lblUniverse=createValNumber(tr("--"),16);
    data->lblTs=createValNumber(tr("--"),14);
    data->lblDataHex=new QLabel(tr("--")); data->lblDataHex->setStyleSheet("font-family: Consolas, monospace; color: #ffa726; font-size: 11px;");
    data->lblDataHex->setWordWrap(true);
    form->addRow(createValLabel(tr("状态:")), data->lblStatus);
    auto *c1=new QHBoxLayout(); c1->addWidget(data->lblFrameCount); c1->addStretch();
    form->addRow(createValLabel(tr("总帧:")), [&]{ auto *w=new QWidget(); w->setLayout(c1); return w; }());
    auto *c2=new QHBoxLayout(); c2->addWidget(data->lblUniverse); c2->addStretch();
    form->addRow(createValLabel(tr("线路号:")), [&]{ auto *w=new QWidget(); w->setLayout(c2); return w; }());
    auto *c3=new QHBoxLayout(); c3->addWidget(data->lblTs); c3->addStretch();
    form->addRow(createValLabel(tr("时间戳 (us):")), [&]{ auto *w=new QWidget(); w->setLayout(c3); return w; }());
    form->addRow(createValLabel(tr("数据预览:")), data->lblDataHex);
    root->addWidget(createCard(tr("实时数据"), rt), 0, 1);

    // === 数据监视卡片 (512 通道, 跨整行) ===
    auto *dataCard = createCard(tr("输入数据监视 (512 CH)"),
                                createChannelPanel(&data->lblChanInfo, &data->bars, page));
    dataCard->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
    root->addWidget(dataCard, 1, 0, 1, 2);

    root->setColumnStretch(0,1); root->setColumnStretch(1,1);
    root->setRowStretch(0,0); root->setRowStretch(1,1);
    return page;
}

QWidget *ArtNetRecorderMainWindow::buildInputTabNpu(ProtocolInputTab *data) {
    auto *page = new QWidget();
    auto *root = new QGridLayout(page);
    root->setContentsMargins(14,14,14,14);
    root->setHorizontalSpacing(12); root->setVerticalSpacing(12);

    // 配置
    {
        auto *body = new QWidget();
        auto *form = new QFormLayout(body);
        form->setContentsMargins(0,0,0,0); form->setSpacing(6); form->setLabelAlignment(Qt::AlignRight);
        data->editBindAddr = new QLineEdit("0.0.0.0", body);
        data->editBindAddr->setToolTip(tr("MA-Net2 组播接收: 建议填本机有线网卡 IP (作为组播出口), 0.0.0.0 由系统选择"));
        data->spinPort = new QSpinBox(body); data->spinPort->setRange(1024,65535); data->spinPort->setValue(29998);
        data->spinPort->setToolTip(tr("MA-Net2 固定使用 29998(会话组播 236.4.0.0) / 29999(数据组播 236.4.0.4~7), 此端口仅展示"));
        form->addRow(tr("绑定地址:"), data->editBindAddr);
        form->addRow(tr("会话端口:"), data->spinPort);

        auto *btnRow = new QHBoxLayout();
        data->btnStart = new QPushButton(tr("▶ 开始接收")); data->btnStart->setProperty("action","start");
        data->btnStop  = new QPushButton(tr("■ 停止"));     data->btnStop->setProperty("action","stop");
        data->btnStop->setEnabled(false);
        btnRow->addWidget(data->btnStart); btnRow->addWidget(data->btnStop); btnRow->addStretch();
        form->addRow(tr("操作:"), [&]{ auto *w=new QWidget(); w->setLayout(btnRow); return w; }());

        connect(data->btnStart, &QPushButton::clicked, this, [this,data]{ startInputTab(data); });
        connect(data->btnStop,  &QPushButton::clicked, this, [this,data]{ stopInputTab(data); });

        addRecSourceRadio(data, form);   // 参数卡顶部: "录制输入源"单选钮 (选择入口)
        root->addWidget(createCard(tr("MA MA-Net2 参数"), body), 0, 0);
    }

    // 实时面板
    auto *rt = new QWidget();
    auto *form = new QFormLayout(rt);
    form->setContentsMargins(0,0,0,0); form->setSpacing(6); form->setLabelAlignment(Qt::AlignRight);
    data->lblStatus=new QLabel(tr("未启动")); data->lblStatus->setProperty("role","badge"); data->lblStatus->setProperty("badge","warn");
    data->lblFrameCount=createValNumber(tr("0"),18); data->lblUniverse=createValNumber(tr("--"),16);
    data->lblTs=createValNumber(tr("--"),14);
    data->lblDataHex=new QLabel(tr("--")); data->lblDataHex->setStyleSheet("font-family: Consolas, monospace; color: #ba68c8; font-size: 11px;");
    data->lblDataHex->setWordWrap(true);
    form->addRow(createValLabel(tr("状态:")), data->lblStatus);
    auto *c1=new QHBoxLayout(); c1->addWidget(data->lblFrameCount); c1->addStretch();
    form->addRow(createValLabel(tr("DMX 包总数:")), [&]{ auto *w=new QWidget(); w->setLayout(c1); return w; }());
    auto *c2=new QHBoxLayout(); c2->addWidget(data->lblUniverse); c2->addStretch();
    form->addRow(createValLabel(tr("最近 Universe:")), [&]{ auto *w=new QWidget(); w->setLayout(c2); return w; }());
    auto *c3=new QHBoxLayout(); c3->addWidget(data->lblTs); c3->addStretch();
    form->addRow(createValLabel(tr("时间戳 (us):")), [&]{ auto *w=new QWidget(); w->setLayout(c3); return w; }());
    form->addRow(createValLabel(tr("DMX 前 16B:")), data->lblDataHex);
    root->addWidget(createCard(tr("实时数据"), rt), 0, 1);

    // === 数据监视卡片 (512 通道, 跨整行) ===
    auto *dataCard = createCard(tr("输入数据监视 (512 CH)"),
                                createChannelPanel(&data->lblChanInfo, &data->bars, page));
    dataCard->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
    root->addWidget(dataCard, 1, 0, 1, 2);

    root->setColumnStretch(0,1); root->setColumnStretch(1,1);
    root->setRowStretch(0,0); root->setRowStretch(1,1);
    return page;
}

QWidget *ArtNetRecorderMainWindow::buildInputTabSacn(ProtocolInputTab *data) {
    auto *page = new QWidget();
    auto *root = new QGridLayout(page);
    root->setContentsMargins(14,14,14,14);
    root->setHorizontalSpacing(12); root->setVerticalSpacing(12);

    // === 配置 ===
    {
        auto *body = new QWidget();
        auto *form = new QFormLayout(body);
        form->setContentsMargins(0,0,0,0); form->setSpacing(6); form->setLabelAlignment(Qt::AlignRight);

        data->editBindAddr = new QLineEdit("0.0.0.0", body);
        data->spinPort = new QSpinBox(body); data->spinPort->setRange(1024,65535); data->spinPort->setValue(5568);
        data->spinUniverse = new QSpinBox(body); data->spinUniverse->setRange(1, 63999); data->spinUniverse->setValue(1);
        data->spinPriority = new QSpinBox(body); data->spinPriority->setRange(0, 200); data->spinPriority->setValue(0);
        data->spinPriority->setSpecialValueText(tr("全部"));

        form->addRow(tr("绑定地址:"), data->editBindAddr);
        form->addRow(tr("UDP 端口:"), data->spinPort);
        form->addRow(tr("Universe:"), data->spinUniverse);
        form->addRow(tr("优先级过滤:"), data->spinPriority);

        auto *btnRow = new QHBoxLayout();
        data->btnStart = new QPushButton(tr("▶ 开始接收")); data->btnStart->setProperty("action","start");
        data->btnStop  = new QPushButton(tr("■ 停止"));     data->btnStop->setProperty("action","stop");
        data->btnStop->setEnabled(false);
        btnRow->addWidget(data->btnStart); btnRow->addWidget(data->btnStop); btnRow->addStretch();
        form->addRow(tr("操作:"), [&]{ auto *w=new QWidget(); w->setLayout(btnRow); return w; }());

        connect(data->btnStart, &QPushButton::clicked, this, [this,data]{ startInputTab(data); });
        connect(data->btnStop,  &QPushButton::clicked, this, [this,data]{ stopInputTab(data); });

        addRecSourceRadio(data, form);   // 参数卡顶部: "录制输入源"单选钮 (选择入口)
        root->addWidget(createCard(tr("sACN (E1.31) 参数"), body), 0, 0);
    }

    // === 实时面板 ===
    {
        auto *body = new QWidget();
        auto *form = new QFormLayout(body);
        form->setContentsMargins(0,0,0,0); form->setSpacing(6); form->setLabelAlignment(Qt::AlignRight);

        data->lblStatus = new QLabel(tr("未启动")); data->lblStatus->setProperty("role","badge"); data->lblStatus->setProperty("badge","warn");
        form->addRow(createValLabel(tr("状态:")), data->lblStatus);

        auto *c1 = new QHBoxLayout(); data->lblFrameCount = createValNumber(tr("0"),18);
        c1->addWidget(data->lblFrameCount); c1->addStretch();
        form->addRow(createValLabel(tr("sACN 包数:")), [&]{ auto *w=new QWidget(); w->setLayout(c1); return w; }());

        auto *c2 = new QHBoxLayout(); data->lblUniverse = createValNumber(tr("--"),16);
        c2->addWidget(data->lblUniverse); c2->addStretch();
        form->addRow(createValLabel(tr("Universe:")), [&]{ auto *w=new QWidget(); w->setLayout(c2); return w; }());

        auto *c3 = new QHBoxLayout(); data->lblTs = createValNumber(tr("--"),14);
        c3->addWidget(data->lblTs); c3->addStretch();
        form->addRow(createValLabel(tr("序列号:")), [&]{ auto *w=new QWidget(); w->setLayout(c3); return w; }());

        data->lblExtra = new QLabel(tr("--"));
        data->lblExtra->setStyleSheet("font-family: Consolas, monospace; color: #ba68c8; font-size: 11px;");
        form->addRow(createValLabel(tr("来源 CID:")), data->lblExtra);

        data->lblDataHex = new QLabel(tr("--"));
        data->lblDataHex->setStyleSheet("font-family: Consolas, monospace; color: #00d4ff; font-size: 11px;");
        data->lblDataHex->setWordWrap(true);
        form->addRow(createValLabel(tr("DMX 前 16B:")), data->lblDataHex);

        root->addWidget(createCard(tr("实时数据"), body), 0, 1);

        // === 数据监视卡片 (512 通道, 跨整行) ===
        auto *dataCard = createCard(tr("输入数据监视 (512 CH)"),
                                    createChannelPanel(&data->lblChanInfo, &data->bars, page));
        dataCard->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
        root->addWidget(dataCard, 1, 0, 1, 2);

    }

    root->setColumnStretch(0,1); root->setColumnStretch(1,1);
    root->setRowStretch(0,0); root->setRowStretch(1,1);
    return page;
}

QWidget *ArtNetRecorderMainWindow::buildInputTabArtRecFile(ProtocolInputTab *data) {
    auto *page = new QWidget();
    auto *root = new QGridLayout(page);
    root->setContentsMargins(14,14,14,14);
    root->setHorizontalSpacing(12); root->setVerticalSpacing(12);

    // 配置
    {
        auto *body = new QWidget();
        auto *form = new QFormLayout(body);
        form->setContentsMargins(0,0,0,0); form->setSpacing(6); form->setLabelAlignment(Qt::AlignRight);

        data->editFilePath = new QLineEdit(body);
        data->editFilePath->setPlaceholderText(tr("选择 .artrec 录制文件"));
        auto *browseRow = new QHBoxLayout();
        data->btnBrowseFile = new QPushButton(tr("浏览...")); data->btnBrowseFile->setProperty("action", "icon");
        browseRow->addWidget(data->editFilePath, 1); browseRow->addWidget(data->btnBrowseFile);
        form->addRow(tr("文件:"), [&]{ auto *w=new QWidget(); w->setLayout(browseRow); return w; }());

        data->spinSpeed = new QDoubleSpinBox(body); data->spinSpeed->setRange(0.1, 10.0); data->spinSpeed->setValue(1.0); data->spinSpeed->setSingleStep(0.1);
        data->chkLoop = new QCheckBox(tr("到末尾循环重演 (loopPlayback)"), body);

        form->addRow(tr("重演速度:"), data->spinSpeed);
        form->addRow(tr("循环:"), data->chkLoop);

        auto *btnRow = new QHBoxLayout();
        data->btnStart = new QPushButton(tr("▶ 开始重演")); data->btnStart->setProperty("action","start");
        data->btnStop  = new QPushButton(tr("■ 停止"));     data->btnStop->setProperty("action","stop");
        data->btnStop->setEnabled(false);
        btnRow->addWidget(data->btnStart); btnRow->addWidget(data->btnStop); btnRow->addStretch();
        form->addRow(tr("操作:"), [&]{ auto *w=new QWidget(); w->setLayout(btnRow); return w; }());

        connect(data->btnBrowseFile, &QPushButton::clicked, body, [this,data]{
            auto p = QFileDialog::getOpenFileName(this, tr("选择 .artrec 文件"), QString(), tr("ArtRec (*.artrec);;All (*)"));
            if (!p.isEmpty()) data->editFilePath->setText(p);
        });
        connect(data->btnStart, &QPushButton::clicked, this, [this,data]{ startInputTab(data); });
        connect(data->btnStop,  &QPushButton::clicked, this, [this,data]{ stopInputTab(data); });

        addRecSourceRadio(data, form);   // 参数卡顶部: "录制输入源"单选钮 (选择入口)
        root->addWidget(createCard(tr("ArtRec File 重演参数"), body), 0, 0);
    }

    // 实时面板
    auto *rt = new QWidget();
    auto *form = new QFormLayout(rt);
    form->setContentsMargins(0,0,0,0); form->setSpacing(6); form->setLabelAlignment(Qt::AlignRight);
    data->lblStatus=new QLabel(tr("未启动")); data->lblStatus->setProperty("role","badge"); data->lblStatus->setProperty("badge","warn");
    data->lblFrameCount=createValNumber(tr("0"),18); data->lblUniverse=createValNumber(tr("--"),16);
    data->lblTs=createValNumber(tr("--"),14);
    data->lblDataHex=new QLabel(tr("--")); data->lblDataHex->setStyleSheet("font-family: Consolas, monospace; color: #66bb6a; font-size: 11px;");
    data->lblDataHex->setWordWrap(true);
    form->addRow(createValLabel(tr("状态:")), data->lblStatus);
    auto *c1=new QHBoxLayout(); c1->addWidget(data->lblFrameCount); c1->addStretch();
    form->addRow(createValLabel(tr("已 emit LightFrame:")), [&]{ auto *w=new QWidget(); w->setLayout(c1); return w; }());
    auto *c2=new QHBoxLayout(); c2->addWidget(data->lblUniverse); c2->addStretch();
    form->addRow(createValLabel(tr("当前 Universe:")), [&]{ auto *w=new QWidget(); w->setLayout(c2); return w; }());
    auto *c3=new QHBoxLayout(); c3->addWidget(data->lblTs); c3->addStretch();
    form->addRow(createValLabel(tr("帧时间戳 (us):")), [&]{ auto *w=new QWidget(); w->setLayout(c3); return w; }());
    form->addRow(createValLabel(tr("DMX 前 16B:")), data->lblDataHex);
    root->addWidget(createCard(tr("重演实时数据"), rt), 0, 1);

    // === 数据监视卡片 (512 通道, 跨整行) ===
    auto *dataCard = createCard(tr("输入数据监视 (512 CH)"),
                                createChannelPanel(&data->lblChanInfo, &data->bars, page));
    dataCard->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
    root->addWidget(dataCard, 1, 0, 1, 2);

    root->setColumnStretch(0,1); root->setColumnStretch(1,1);
    root->setRowStretch(0,0); root->setRowStretch(1,1);
    return page;
}

// --- 输入 tab 启动/停止 ---
void ArtNetRecorderMainWindow::startInputTab(ProtocolInputTab *tab) {
    if (tab->source) { stopInputTab(tab); }

    // ===== 其他协议: ProtocolFactory / 内嵌 sACN =====
    if (tab->key == "sacn")
        tab->source = new SacnSourceImpl();
    else
        tab->source = ProtocolFactory::createSource(tab->type, this);

    if (!tab->source) {
        tab->lblStatus->setText(tr("创建失败"));
        tab->lblStatus->setProperty("badge","error"); tab->lblStatus->style()->unpolish(tab->lblStatus); tab->lblStatus->style()->polish(tab->lblStatus);
        logError(tr("创建 Source 失败, key=%1").arg(tab->key));
        return;
    }

    ConnectionParams params;
    params.protocol = tab->type;
    if (tab->editBindAddr)       params.localBindAddress = tab->editBindAddr->text();
    if (tab->spinPort)           params.localPort = quint16(tab->spinPort->value());
    if (tab->editSerialPort)     params.serialPortName = tab->editSerialPort->text();
    if (tab->editFilePath)       params.filePath = tab->editFilePath->text();
    if (tab->spinSpeed)          params.playbackSpeed = tab->spinSpeed->value();
    if (tab->chkLoop)            params.loopPlayback = tab->chkLoop->isChecked();
    if (tab->spinUniverse)       params.filterUniverses = { quint16(tab->spinUniverse->value()) };

    connect(tab->source, &IProtocolSource::frameReceived, this, [this,tab](const LightFrame &f){
        onInputTabFrameReceived(tab, f);
    });
    // 仪表盘"输入源"卡桥接: 选定外部源帧 → 转发取样缓存 + 引擎外部输入注入
    connect(tab->source, &IProtocolSource::frameReceived, this, [this,tab](const LightFrame &f){
        onInputSourceFrame(tab->type, f);
    });
    connect(tab->source, &IProtocolSource::statusChanged, this, [this,tab](const QString &s){
        onInputTabStatusChanged(tab, s);
    });
    connect(tab->source, &IProtocolSource::errorOccurred, this, [this,tab](const QString &e){
        onInputTabError(tab, e);
    });

    if (!tab->source->start(params)) {
        tab->lblStatus->setText(tr("启动失败"));
        tab->lblStatus->setProperty("badge","error"); tab->lblStatus->style()->unpolish(tab->lblStatus); tab->lblStatus->style()->polish(tab->lblStatus);
        logError(tr("%1 Source start() 失败").arg(protocolTypeToString(tab->type)));
        delete tab->source; tab->source = nullptr;
        return;
    }

    tab->frameCount = 0;
    tab->btnStart->setEnabled(false); tab->btnStop->setEnabled(true);
    tab->lblStatus->setText(tr("运行中"));
    tab->lblStatus->setProperty("badge","ok"); tab->lblStatus->style()->unpolish(tab->lblStatus); tab->lblStatus->style()->polish(tab->lblStatus);
    logSuccess(tr("%1 Source 已启动").arg(protocolTypeToString(tab->type)));
    applyInputSourceSelection();   // 运行态变化 → 按选择规则重算各 tab 启动按钮可用性
    refreshInputSourceStatus();
}

void ArtNetRecorderMainWindow::stopInputTab(ProtocolInputTab *tab) {
    if (!tab->source) return;
    tab->source->stop();
    tab->source->deleteLater();
    tab->source = nullptr;
    tab->btnStart->setEnabled(true); tab->btnStop->setEnabled(false);
    tab->lblStatus->setText(tr("已停止"));
    tab->lblStatus->setProperty("badge","idle"); tab->lblStatus->style()->unpolish(tab->lblStatus); tab->lblStatus->style()->polish(tab->lblStatus);
    logInfo(tr("%1 Source 已停止 — 共接收 %2 帧").arg(protocolTypeToString(tab->type)).arg(tab->frameCount));
    applyInputSourceSelection();   // 本源 btnStart 恢复受选择规则约束 (非选定源保持禁用)
    refreshInputSourceStatus();
}

// --- 输入 tab 槽函数 (实时数据驱动) ---
void ArtNetRecorderMainWindow::onInputTabFrameReceived(ProtocolInputTab *tab, const LightFrame &frame) {
    // 文件重演发送: 重演进行中的 ArtRecFile 帧按"重演输出/域过滤"发往所选输出协议
    // (与录制输入源选择无关; 内建时钟模式与时间源模式共用此路径)
    if (tab->type == ProtocolType::ArtRecFile && (m_replayExtActive || m_replayBuiltinActive)
        && (m_replayUniFilter.isEmpty() || m_replayUniFilter.contains(frame.universe))) {
      if (m_replayOutTab && m_replayOutTab->sink && m_replayOutTab->sink->sendFrame(frame)) {
            noteOutputSentFrame(m_replayOutTab, frame.universe, frame.dmxData);
            // 输出数据页实时显示: 已发帧计数 + 通道电平柱 (与"测试发送"同显示, 此前只刷新仪表盘卡)
            m_replayOutTab->sentCount++;
            if (m_replayOutTab->lblSentCount)
                m_replayOutTab->lblSentCount->setText(QString::number(m_replayOutTab->sentCount));
            if (m_replayOutTab->bars) m_replayOutTab->bars->setData(frame.dmxData);
            // 通道信息行 (域/子网/Universe/帧率/总帧/时间码) — 与"测试发送"同显示
            const double rFps = m_replayExtActive
                ? double((m_clock && m_clock->isRunning()) ? m_clock->frameRate() : m_replayClockFps)
                : (tab->fps > 0.05 ? tab->fps : 30.0);
            updateChannelPanel(m_replayOutTab->lblChanInfo, frame.universe, rFps,
                               m_replayOutTab->sentCount, frame.timestampUs);
            // 仪表盘输出源卡"转发计数": 重演输出 = 当前选定输出源时回显
            if (m_lblFwdSent && selectedOutputSource() == m_replayOutTab->type)
                m_lblFwdSent->setText(tr("已转发 %1 包").arg(m_replayOutTab->sentCount));
      }
      // "实时数据输出"选项: 播放帧按域写入"实时输出"页 (与重演输出发送无关, 受域过滤约束)
      if (m_chkReplayLiveOut && m_chkReplayLiveOut->isChecked())
          feedLiveUniverse(false, frame.universe, frame.dmxData, frame.timestampUs);
      // "实时输入数据"选项: 勾选后重演文件当作实时输入源, 帧同时写入"实时输入"页
      if (m_chkReplayLiveIn && m_chkReplayLiveIn->isChecked())
          feedLiveUniverse(true, frame.universe, frame.dmxData, frame.timestampUs);
    }
    // 重演时间码/帧号跟踪 (两模式共用: 内建=文件原始时码, 时间源模式=驱动时钟时码)
    if (tab->type == ProtocolType::ArtRecFile && (m_replayExtActive || m_replayBuiltinActive)) {
        m_replayTsUs     = frame.timestampUs;
        m_replayFrameIdx = frame.sequence;
    }
    // sACN 专属: 优先级过滤 + 来源 CID 显示
    bool isSacn = (tab->key == "sacn");
    SacnSourceImpl *sacnImpl = isSacn ? static_cast<SacnSourceImpl*>(tab->source) : nullptr;
    if (sacnImpl) {
        if (tab->spinPriority && tab->spinPriority->value() > 0
            && sacnImpl->lastPriority < quint8(tab->spinPriority->value()))
            return;   // 低于过滤阈值, 丢弃

        QString cidHex;
        for (int i = 0; i < qMin<int>(8, sacnImpl->lastCid.size()); ++i)
            cidHex += QString("%1").arg(uchar(sacnImpl->lastCid[i]), 2, 16, QChar('0')).toUpper();
        tab->lblExtra->setText(cidHex + "…");
        tab->lblTs->setText(QString::number(frame.sequence));
    }

    tab->frameCount++;
    tab->lblFrameCount->setText(QString::number(tab->frameCount));
    if (isSacn)
        tab->lblUniverse->setText(QString::number(frame.universe));
    else
        tab->lblUniverse->setText(QString("0x%1").arg(quint16(frame.universe), 0, 16));
    if (!isSacn)
        tab->lblTs->setText(QString::number(frame.timestampUs));

    // HEX 预览
    int take = qMin<int>(16, frame.dmxData.size());
    QString hex;
    const auto *d = reinterpret_cast<const uchar*>(frame.dmxData.constData());
    for (int i = 0; i < take; ++i) hex += QString("%1 ").arg(d[i], 2, 16, QChar('0')).toUpper();
    tab->lblDataHex->setText(hex.trimmed());

    // 通道电平面板 (柱状图 + 域/子网/Universe/帧率/总帧/时间码)
    if (tab->bars) tab->bars->setData(frame.dmxData);
    if (tab->firstTsUs == 0) tab->firstTsUs = frame.timestampUs;
    if (tab->lastTsUs > 0) {
        const double dt = (frame.timestampUs - tab->lastTsUs) / 1e6;
        if (dt > 1e-6) {
            const double inst = 1.0 / dt;
            tab->fps = (tab->fps <= 0.001) ? inst : tab->fps * 0.9 + inst * 0.1;
        }
    }
    tab->lastTsUs = frame.timestampUs;
    updateChannelPanel(tab->lblChanInfo, frame.universe, tab->fps, tab->frameCount,
                       frame.timestampUs - tab->firstTsUs);

    // 同步到"实时输入"独立页 (按域缓存, 可在页面上切换域)
    // 例外: 重演进行中的 ArtRecFile tab 帧是"重演播放数据"(属输出方向, 已由重演钩子
    // 写入实时输出页), 不应计为实时输入, 否则导航"实时输入 ● 有数据"被重演误点亮
    if (!(tab->type == ProtocolType::ArtRecFile && (m_replayExtActive || m_replayBuiltinActive)))
        feedLiveUniverse(true, frame.universe, frame.dmxData, frame.timestampUs);
}
void ArtNetRecorderMainWindow::onInputTabStatusChanged(ProtocolInputTab *tab, const QString &s) {
    logInfo(tr("[%1] %2").arg(protocolTypeToString(tab->type), s));
}
void ArtNetRecorderMainWindow::onInputTabError(ProtocolInputTab *tab, const QString &e) {
    logError(tr("[%1] %2").arg(protocolTypeToString(tab->type), e));
    tab->lblStatus->setText(tr("错误"));
    tab->lblStatus->setProperty("badge","error"); tab->lblStatus->style()->unpolish(tab->lblStatus); tab->lblStatus->style()->polish(tab->lblStatus);
}

// ============================================================
// 页面 4: 输出数据 — 协议 Sink Tab
// ============================================================
QWidget *ArtNetRecorderMainWindow::buildPageOutputData() {
    auto *page = new QWidget();
    auto *root = new QVBoxLayout(page);
    root->setContentsMargins(16,16,16,16);
    root->setSpacing(14);

    auto *hint = new QLabel(tr("协议输出端测试 — 连接 IProtocolSink (ArtNet / NPU / DMX512 / sACN / RDM) "
                                "实时显示发送计数、目标状态. 可配合 Source 页面做 Source→Sink 回环测试."));
    hint->setStyleSheet("color: #4b6584; font-size: 11px; padding: 2px 4px;");
    hint->setWordWrap(true);
    root->addWidget(hint);

    // 显式"无输出 (仅录制)"选项: 与 4 个 tab 卡片顶部"转发输出源"单选钮同组互斥
    // (id=-1, 组内恒有选中; 取消 tab 选择自动回落本项), 默认勾选 = 只录制不转发
    {
        auto *noOutRow = new QWidget(page);
        auto *h = new QHBoxLayout(noOutRow);
        h->setContentsMargins(2, 0, 2, 0); h->setSpacing(8);
        auto *lbl = new QLabel(tr("录制转发目标:"), noOutRow);
        lbl->setStyleSheet("color: #4b6584; font-size: 11px;");
        if (!m_grpOutputSel) {
            m_grpOutputSel = new QButtonGroup(this);
            m_grpOutputSel->setExclusive(false);   // 手动管理互斥
        }
        m_rbNoOutput = new QRadioButton(tr("无输出 (仅录制)"), noOutRow);
        m_rbNoOutput->setAutoExclusive(false);
        m_rbNoOutput->setToolTip(
            tr("选中后: 录制只写文件, 不向任何输出源转发;\n"
               "各 tab 的\"转发输出源\"与启动按钮全部可用 (手动启动输出仅用于测试, 与录制无关);\n"
               "选中某 tab 的\"转发输出源\"会自动取消本项; 再点取消 tab 选择会自动回到本项"));
        m_grpOutputSel->addButton(m_rbNoOutput, -1);
        connect(m_rbNoOutput, &QRadioButton::clicked,
                this, &ArtNetRecorderMainWindow::onNoOutputRadioClicked);
        m_rbNoOutput->setChecked(true);   // 默认态: 无保存选择 = 无输出 (loadUiConfig 可覆盖)
        h->addWidget(lbl); h->addWidget(m_rbNoOutput); h->addStretch();
        root->addWidget(noOutRow);
    }

    m_outputTabs = new QTabWidget(page);
    m_outputTabs->setDocumentMode(true);

    auto *artnet = new ProtocolOutputTab{ProtocolType::ArtNet};
    auto *npu    = new ProtocolOutputTab{ProtocolType::Npu};
    auto *dmx    = new ProtocolOutputTab{ProtocolType::Dmx512};
    auto *sacn   = new ProtocolOutputTab{ProtocolType::Sacn};

    artnet->key = "artnet";
    npu->key    = "npu";
    dmx->key    = "dmx512";
    sacn->key   = "sacn";

    m_outputTabsData[ProtocolType::ArtNet] = artnet;
    m_outputTabsData[ProtocolType::Npu]    = npu;
    m_outputTabsData[ProtocolType::Dmx512] = dmx;
    m_outputTabsData[ProtocolType::Sacn]   = sacn;

    m_outputTabs->addTab(buildOutputTabArtNet(artnet),  tr("🎨  ArtNet (目标 IP:端口)"));
    m_outputTabs->addTab(buildOutputTabNpu(npu),        tr("🟠  MA NPU (目标 IP:9999)"));
    m_outputTabs->addTab(buildOutputTabDmx512(dmx),     tr("🔌  DMX512 (COM 口)"));
    m_outputTabs->addTab(buildOutputTabSacn(sacn),      tr("🟣  sACN / E1.31 (UDP 5568)"));

    root->addWidget(m_outputTabs, 1);
    return page;
}

QWidget *ArtNetRecorderMainWindow::buildOutputTabArtNet(ProtocolOutputTab *data) {
    auto *page = new QWidget();
    auto *root = new QGridLayout(page);
    root->setContentsMargins(14,14,14,14); root->setHorizontalSpacing(12); root->setVerticalSpacing(12);

    // 配置
    {
        auto *body = new QWidget();
        auto *form = new QFormLayout(body);
        form->setContentsMargins(0,0,0,0); form->setSpacing(6); form->setLabelAlignment(Qt::AlignRight);

        data->editRemoteAddr = new QLineEdit("127.0.0.1", body);
        data->spinRemotePort = new QSpinBox(body); data->spinRemotePort->setRange(1024,65535); data->spinRemotePort->setValue(6454);

        auto *targetRow = new QHBoxLayout();
        auto *btnAdd = new QPushButton(tr("+ 添加目标")); btnAdd->setProperty("action","icon");
        targetRow->addWidget(btnAdd); targetRow->addStretch();
        form->addRow(tr("目标:"), [&]{ auto *w=new QWidget(); w->setLayout(targetRow); return w; }());
        // "+ 添加目标": 读取当前"目标 IP/端口"→ 校验/去重 → 追加到多目标列表与表格
        connect(btnAdd, &QPushButton::clicked, this, [this, data]{
            const QString ip = data->editRemoteAddr ? data->editRemoteAddr->text().trimmed() : QString();
            QHostAddress addr;
            if (ip.isEmpty() || !addr.setAddress(ip)) {
                logWarn(tr("目标 IP 无效, 未添加: %1").arg(ip));
                return;
            }
            const int port = data->spinRemotePort ? data->spinRemotePort->value() : 6454;
            for (const auto &tp : data->targets)
                if (tp.first == ip && tp.second == port) {
                    logWarn(tr("目标已存在: %1:%2").arg(ip).arg(port));
                    return;
                }
            data->targets.append(qMakePair(ip, port));
            appendArtNetTargetRow(data, data->targets.size() - 1);
            logSuccess(tr("已添加转发目标 %1:%2 (共 %3 个)").arg(ip).arg(port).arg(data->targets.size()));
        });

        form->addRow(tr("目标 IP:"), data->editRemoteAddr);
        form->addRow(tr("目标端口:"), data->spinRemotePort);

        auto *btnRow = new QHBoxLayout();
        data->btnStart = new QPushButton(tr("▶ 启动输出")); data->btnStart->setProperty("action","start");
        data->btnStop  = new QPushButton(tr("■ 停止"));     data->btnStop->setProperty("action","stop");
        data->btnStop->setEnabled(false);
        btnRow->addWidget(data->btnStart); btnRow->addWidget(data->btnStop); btnRow->addStretch();
        form->addRow(tr("操作:"), [&]{ auto *w=new QWidget(); w->setLayout(btnRow); return w; }());

        connect(data->btnStart, &QPushButton::clicked, this, [this,data]{ startOutputTab(data); });
        connect(data->btnStop,  &QPushButton::clicked, this, [this,data]{ stopOutputTab(data); });

        addOutputBlackoutRow(data, form);  // 参数卡: "黑场"按钮 (全通道置 0)
        addFwdSourceRadio(data, form);   // 参数卡顶部: "转发输出源"单选钮 (选择入口)
        root->addWidget(createCard(tr("ArtNet 输出目标"), body), 0, 0);
    }

    // 实时面板
    {
        auto *body = new QWidget();
        auto *form = new QFormLayout(body);
        form->setContentsMargins(0,0,0,0); form->setSpacing(6); form->setLabelAlignment(Qt::AlignRight);
        data->lblStatus=new QLabel(tr("未启动")); data->lblStatus->setProperty("role","badge"); data->lblStatus->setProperty("badge","warn");
        auto *c1=new QHBoxLayout(); data->lblSentCount=createValNumber(tr("0"),18); c1->addWidget(data->lblSentCount); c1->addStretch();
        data->lblTarget=new QLabel(tr("—"));

        form->addRow(createValLabel(tr("状态:")), data->lblStatus);
        form->addRow(createValLabel(tr("已发送帧:")), [&]{ auto *w=new QWidget(); w->setLayout(c1); return w; }());
        form->addRow(createValLabel(tr("目标地址:")), data->lblTarget);

        // (512 通道数据在下方独立卡片中显示)

        // 测试发送按钮 (发一帧默认 DMX 数据, 方便验证链路)
        auto *testRow = new QHBoxLayout();
        auto *btnTestSend = new QPushButton(tr("🔨 测试发 1 帧 (全 0)")); btnTestSend->setProperty("action","icon");
        auto *btnTestSendMax = new QPushButton(tr("🔨 测试发 1 帧 (全 255)")); btnTestSendMax->setProperty("action","icon");
        testRow->addWidget(btnTestSend); testRow->addWidget(btnTestSendMax); testRow->addStretch();
        form->addRow(tr("测试发送:"), [&]{ auto *w=new QWidget(); w->setLayout(testRow); return w; }());

        connect(btnTestSend, &QPushButton::clicked, this, [this, data]{
            if (!data->sink) return;
            LightFrame f; f.universe = 0; f.sourceProtocol = ProtocolType::ArtNet;
            f.dmxData = QByteArray(512, 0); f.timestampUs = QDateTime::currentMSecsSinceEpoch() * 1000;
            data->sink->sendFrame(f);
            noteOutputSentFrame(data, f.universe, f.dmxData);
            if (data->bars) data->bars->setData(f.dmxData);
            updateChannelPanel(data->lblChanInfo,
                               quint16(data->spinUniverse ? data->spinUniverse->value() : f.universe),
                               0.0, data->sentCount, 0);
            // 同步到"实时输出"独立页 (按域缓存, 可切换域)
            feedLiveUniverse(false,
                             quint16(data->spinUniverse ? data->spinUniverse->value() : f.universe),
                             f.dmxData, f.timestampUs);
        });
        connect(btnTestSendMax, &QPushButton::clicked, this, [this, data]{
            if (!data->sink) return;
            LightFrame f; f.universe = 0; f.sourceProtocol = ProtocolType::ArtNet;
            f.dmxData = QByteArray(512, 0xFF); f.timestampUs = QDateTime::currentMSecsSinceEpoch() * 1000;
            data->sink->sendFrame(f);
            noteOutputSentFrame(data, f.universe, f.dmxData);
            if (data->bars) data->bars->setData(f.dmxData);
            updateChannelPanel(data->lblChanInfo,
                               quint16(data->spinUniverse ? data->spinUniverse->value() : f.universe),
                               0.0, data->sentCount, 0);
            // 同步到"实时输出"独立页 (按域缓存, 可切换域)
            feedLiveUniverse(false,
                             quint16(data->spinUniverse ? data->spinUniverse->value() : f.universe),
                             f.dmxData, f.timestampUs);
        });

        root->addWidget(createCard(tr("发送状态"), body), 0, 1);

        // === 数据监视卡片 (512 通道, 跨整行) ===
        auto *dataCard = createCard(tr("输出数据监视 (512 CH)"),
                                    createChannelPanel(&data->lblChanInfo, &data->bars, page));
        dataCard->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
        root->addWidget(dataCard, 2, 0, 1, 2);
        root->setRowStretch(2, 1);

    }

    // 目标列表 (多目标转发: 录制时映射为引擎 cfg.outputTargets 逐目标发送;
    // 列表为空则回落上方"目标 IP/端口"单目标 UI 层转发)
    {
        auto *body = new QWidget();
        auto *v = new QVBoxLayout(body); v->setContentsMargins(0,0,0,0); v->setSpacing(6);
        auto *tbl = new QTableWidget(body);
        tbl->setColumnCount(3); tbl->setHorizontalHeaderLabels({tr("#"), tr("IP:端口"), tr("已发送")});
        tbl->horizontalHeader()->setStretchLastSection(true); tbl->setEditTriggers(QAbstractItemView::NoEditTriggers);
        tbl->setSelectionBehavior(QAbstractItemView::SelectRows);
        tbl->verticalHeader()->setVisible(false);
        tbl->horizontalHeader()->setToolTip(tr("录制多目标转发由引擎统一发送, 引擎仅提供总发包数,\n"
                                               "各目标行显示同一总数 (非分目标计数)"));
        data->tblTargets = tbl;
        v->addWidget(tbl);
        auto *btnRemove = new QPushButton(tr("− 移除选中")); btnRemove->setProperty("action","icon");
        connect(btnRemove, &QPushButton::clicked, this, [this, data]{
            if (!data->tblTargets) return;
            const int row = data->tblTargets->currentRow();
            if (row < 0 || row >= data->targets.size()) {
                logWarn(tr("请先在目标列表中选中要移除的行"));
                return;
            }
            const QString removed = QString("%1:%2").arg(data->targets[row].first).arg(data->targets[row].second);
            data->targets.removeAt(row);
            data->tblTargets->removeRow(row);
            for (int i = 0; i < data->targets.size(); ++i)   // 重排 "#" 序号列
                if (auto *it = data->tblTargets->item(i, 0)) it->setText(QString("#%1").arg(i + 1));
            logInfo(tr("已移除转发目标 %1 (剩 %2 个)").arg(removed).arg(data->targets.size()));
        });
        v->addWidget(btnRemove);
        root->addWidget(createCard(tr("目标列表 (录制多目标转发)"), body), 1, 0, 1, 2);
    }

    root->setColumnStretch(0,1); root->setColumnStretch(1,1);
    root->setRowStretch(0,0); root->setRowStretch(1,1);
    return page;
}

// NPU / DMX / RDM 输出 tab — 复用 ArtNet 结构, 只换默认参数
QWidget *ArtNetRecorderMainWindow::buildOutputTabNpu(ProtocolOutputTab *data) {
    auto *page = new QWidget();
    auto *root = new QGridLayout(page);
    root->setContentsMargins(14,14,14,14); root->setHorizontalSpacing(12); root->setVerticalSpacing(12);

    {
        auto *body = new QWidget();
        auto *form = new QFormLayout(body);
        form->setContentsMargins(0,0,0,0); form->setSpacing(6); form->setLabelAlignment(Qt::AlignRight);
        data->editRemoteAddr = new QLineEdit("127.0.0.1", body);
        data->spinRemotePort = new QSpinBox(body); data->spinRemotePort->setRange(1024,65535); data->spinRemotePort->setValue(9999);
        form->addRow(tr("目标 IP:"), data->editRemoteAddr);
        form->addRow(tr("目标端口:"), data->spinRemotePort);
        auto *btnRow = new QHBoxLayout();
        data->btnStart = new QPushButton(tr("▶ 启动输出")); data->btnStart->setProperty("action","start");
        data->btnStop  = new QPushButton(tr("■ 停止"));     data->btnStop->setProperty("action","stop");
        data->btnStop->setEnabled(false);
        btnRow->addWidget(data->btnStart); btnRow->addWidget(data->btnStop); btnRow->addStretch();
        form->addRow(tr("操作:"), [&]{ auto *w=new QWidget(); w->setLayout(btnRow); return w; }());
        connect(data->btnStart, &QPushButton::clicked, this, [this,data]{ startOutputTab(data); });
        connect(data->btnStop,  &QPushButton::clicked, this, [this,data]{ stopOutputTab(data); });
        addOutputBlackoutRow(data, form);  // 参数卡: "黑场"按钮 (全通道置 0)
        addFwdSourceRadio(data, form);   // 参数卡顶部: "转发输出源"单选钮 (选择入口)
        root->addWidget(createCard(tr("MA NPU 输出目标"), body), 0, 0);
    }
    {
        auto *body = new QWidget();
        auto *form = new QFormLayout(body);
        form->setContentsMargins(0,0,0,0); form->setSpacing(6); form->setLabelAlignment(Qt::AlignRight);
        data->lblStatus=new QLabel(tr("未启动")); data->lblStatus->setProperty("role","badge"); data->lblStatus->setProperty("badge","warn");
        auto *c1=new QHBoxLayout(); data->lblSentCount=createValNumber(tr("0"),18); c1->addWidget(data->lblSentCount); c1->addStretch();
        data->lblTarget=new QLabel(tr("—"));
        form->addRow(createValLabel(tr("状态:")), data->lblStatus);
        form->addRow(createValLabel(tr("已发送帧:")), [&]{ auto *w=new QWidget(); w->setLayout(c1); return w; }());
        form->addRow(createValLabel(tr("目标地址:")), data->lblTarget);

        // (512 通道数据在下方独立卡片中显示)

        auto *testRow = new QHBoxLayout();
        auto *btnTest = new QPushButton(tr("🔨 测试发 1 帧")); btnTest->setProperty("action","icon");
        testRow->addWidget(btnTest); testRow->addStretch();
        form->addRow(tr("测试:"), [&]{ auto *w=new QWidget(); w->setLayout(testRow); return w; }());
        connect(btnTest, &QPushButton::clicked, this, [this, data]{
            if (!data->sink) return;
            LightFrame f; f.universe = 0; f.sourceProtocol = ProtocolType::Npu;
            f.dmxData = QByteArray(512, 0x80); f.timestampUs = QDateTime::currentMSecsSinceEpoch()*1000;
            data->sink->sendFrame(f);
            noteOutputSentFrame(data, f.universe, f.dmxData);
            if (data->bars) data->bars->setData(f.dmxData);
            updateChannelPanel(data->lblChanInfo,
                               quint16(data->spinUniverse ? data->spinUniverse->value() : f.universe),
                               0.0, data->sentCount, 0);
            // 同步到"实时输出"独立页 (按域缓存, 可切换域)
            feedLiveUniverse(false,
                             quint16(data->spinUniverse ? data->spinUniverse->value() : f.universe),
                             f.dmxData, f.timestampUs);
        });
        root->addWidget(createCard(tr("发送状态"), body), 0, 1);

        // === 数据监视卡片 (512 通道, 跨整行) ===
        auto *dataCard = createCard(tr("输出数据监视 (512 CH)"),
                                    createChannelPanel(&data->lblChanInfo, &data->bars, page));
        dataCard->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
        root->addWidget(dataCard, 2, 0, 1, 2);
        root->setRowStretch(2, 1);

    }
    // NPU 多目标列表死 UI 已删除: NPU 转发维持单目标 (上方"目标 IP/端口"),
    // 多目标转发目前仅 Art-Net tab 支持 (映射引擎 cfg.outputTargets)
    // (注意: 不要给空 row1 设 stretch, 否则卡间出现空白带 — 数据监视卡自带 row2 stretch)
    root->setColumnStretch(0,1); root->setColumnStretch(1,1);
    return page;
}

// ============================================================
// DMX512 输出 tab: 多串口行 (域段分割, 每 COM 口 1 个 Universe)
// ============================================================

// 跨行去重: 任一行 combo 当前选中的串口名, 在其它行 combo 中置灰禁用 (自己那项保持可用)
// (QComboBox 默认模型为 QStandardItemModel, 经 item flags 禁用; 手输文本不受项禁用影响,
//  启动时由 startOutputTab usedPorts 兜底校验)
void ArtNetRecorderMainWindow::refreshDmxPortDupes(ProtocolOutputTab *tab) {
    if (!tab) return;
    const int n = tab->dmxPortCombos.size();
    QStringList keys;   // 各行当前文本 (大写归一, 空=未选)
    for (int i = 0; i < n; ++i) {
        QComboBox *c = tab->dmxPortCombos.value(i);
        keys << (c ? c->currentText().trimmed().toUpper() : QString());
    }
    for (int i = 0; i < n; ++i) {
        QComboBox *c = tab->dmxPortCombos.value(i);
        auto *sim = c ? qobject_cast<QStandardItemModel *>(c->model()) : nullptr;
        if (!sim) continue;
        for (int row = 0; row < c->count(); ++row) {
            QStandardItem *item = sim->item(row);
            if (!item) continue;
            const QString port = c->itemText(row).trimmed().toUpper();
            bool takenByOther = false;
            if (!port.isEmpty()) {
                for (int j = 0; j < n; ++j) {
                    if (j != i && keys.at(j) == port) { takenByOther = true; break; }
                }
            }
            Qt::ItemFlags f = item->flags();
            if (takenByOther) f &= ~Qt::ItemIsEnabled;
            else              f |= Qt::ItemIsEnabled;
            item->setFlags(f);
        }
        // 已选中的自己那项保持可用 (即使与其它行文本重复)
        const int cur = c->currentIndex();
        if (cur >= 0 && sim->item(cur))
            sim->item(cur)->setFlags(sim->item(cur)->flags() | Qt::ItemIsEnabled);
    }
}

// 按 spinDmxCount 增删输出行: 新增行默认 使能=勾选 / 域编号=行序号 (0 起);
// 减少行仅移除尾部, 已有行控件与已填值原样保留
void ArtNetRecorderMainWindow::rebuildDmxPortRows(ProtocolOutputTab *tab) {
    if (!tab || !tab->dmxRowsHost) return;
    auto *lay = qobject_cast<QVBoxLayout *>(tab->dmxRowsHost->layout());
    if (!lay) return;
    const int want = tab->spinDmxCount ? tab->spinDmxCount->value() : 1;

    while (tab->dmxEnables.size() > want) {
        QWidget *rowW = tab->dmxEnables.takeLast()->parentWidget();
        tab->dmxPortCombos.takeLast();
        tab->dmxUniverseSpins.takeLast();
        if (rowW) { lay->removeWidget(rowW); delete rowW; }
    }
    for (int i = tab->dmxEnables.size(); i < want; ++i) {
        auto *rowW = new QWidget(tab->dmxRowsHost);
        auto *h = new QHBoxLayout(rowW);
        h->setContentsMargins(0, 0, 0, 0); h->setSpacing(6);

        auto *chk = new QCheckBox(tr("使能"), rowW);
        chk->setChecked(true);
        chk->setToolTip(tr("dmx512 输出使能开关: 勾选后该行串口参与启动与数据路由"));

        auto *cmb = new QComboBox(rowW);
        cmb->setEditable(true);
        cmb->setInsertPolicy(QComboBox::NoInsert);   // 手输文本不入列表, 避免污染去重
        auto *completer = new QCompleter(cmb->model(), cmb);
        completer->setFilterMode(Qt::MatchContains); // 输入过滤: 包含即匹配 (如输 "3" 匹配 "COM3")
        completer->setCaseSensitivity(Qt::CaseInsensitive);
        completer->setCompletionMode(QCompleter::PopupCompletion);
        cmb->setCompleter(completer);
        const auto ports = QSerialPortInfo::availablePorts();
        for (const QSerialPortInfo &pi : ports)
            cmb->addItem(pi.portName(), pi.portName());
        if (cmb->count() == 0)
            cmb->addItem(tr("(无可用串口)"), QString());
        cmb->setMinimumWidth(110);

        auto *uni = new QSpinBox(rowW);
        uni->setRange(0, 65535);
        uni->setValue(i);   // 默认域编号 = 行序号 (0 起)
        uni->setPrefix(tr("u"));
        uni->setMaximumWidth(90);
        uni->setToolTip(tr("该行输出的 Universe (域段分割): 录制转发帧 universe==此值 → 只发到本行串口"));

        h->addWidget(chk);
        h->addWidget(cmb, 1);
        h->addWidget(new QLabel(tr("域:"), rowW));
        h->addWidget(uni);

        lay->addWidget(rowW);
        tab->dmxEnables.append(chk);
        tab->dmxPortCombos.append(cmb);
        tab->dmxUniverseSpins.append(uni);

        connect(chk, &QCheckBox::toggled, this, [this, tab]{ saveUiConfig(); });
        connect(cmb, QOverload<int>::of(&QComboBox::currentIndexChanged), this,
                [this, tab]{ refreshDmxPortDupes(tab); saveUiConfig(); });
        // 手输文本提交 (回车/失焦): Qt5.15 QComboBox 无 editingFinished, 经内部 QLineEdit
        if (QLineEdit *le = cmb->findChild<QLineEdit *>())
            connect(le, &QLineEdit::editingFinished, this,
                    [this, tab]{ refreshDmxPortDupes(tab); saveUiConfig(); });
        connect(uni, QOverload<int>::of(&QSpinBox::valueChanged), this,
                [this, tab]{ saveUiConfig(); });
    }
    refreshDmxPortDupes(tab);
}

// 多串口行摘要 "COM3→u0 COM4→u1" (仅启用+端口非空行; 非 dmx512 tab 返回空串)
QString ArtNetRecorderMainWindow::dmxOutputSummary(const ProtocolOutputTab *tab) const {
    if (!tab || tab->key != "dmx512") return QString();
    QStringList parts;
    for (int i = 0; i < tab->dmxPortCombos.size(); ++i) {
        const QCheckBox *chk = tab->dmxEnables.value(i);
        const QComboBox *cmb = tab->dmxPortCombos.at(i);
        if (!cmb || (chk && !chk->isChecked())) continue;
        QString port = cmb->currentData().toString();
        if (port.trimmed().isEmpty()) port = cmb->currentText().trimmed();
        if (port.isEmpty()) continue;
        const QSpinBox *uni = tab->dmxUniverseSpins.value(i);
        parts << QString("%1→u%2").arg(port).arg(uni ? uni->value() : i);
    }
    return parts.join(' ');
}

// 输出 tab 参数卡通用: "黑场"按钮行 (Art-Net / DMX512 / sACN / NPU 四类输出均接入)
void ArtNetRecorderMainWindow::addOutputBlackoutRow(ProtocolOutputTab *data, QFormLayout *form) {
    auto *btnBlackout = new QPushButton(tr("⬛ 黑场 (全通道置 0)")); btnBlackout->setProperty("action","icon");
    btnBlackout->setToolTip(tr("向当前运行的输出链路立即发送一帧 512 通道全 0 数据:\n"
                               "• 本 tab 输出运行中 → 由该协议接口发出\n"
                               "• 录制转发运行中 → 发到全部转发目标"));
    auto *blackRow = new QHBoxLayout();
    blackRow->addWidget(btnBlackout); blackRow->addStretch();
    form->addRow(tr("黑场:"), [&]{ auto *w=new QWidget(); w->setLayout(blackRow); return w; }());
    connect(btnBlackout, &QPushButton::clicked, this, [this, data]{ outputBlackout(data); });
}

// 黑场 (blank): 经当前运行的输出协议接口发送 512 通道全 0
void ArtNetRecorderMainWindow::outputBlackout(ProtocolOutputTab *data) {
    if (!data) return;
    if (data->sink) {
        LightFrame f;
        f.universe = quint16(data->spinUniverse ? data->spinUniverse->value() : 0);
        f.sourceProtocol = data->type;
        f.dmxData = QByteArray(512, 0x00);
        f.timestampUs = QDateTime::currentMSecsSinceEpoch() * 1000;
        // 协议 Sink 自己决定数据格式、目标、Universe 与串口黑场范围
        data->sink->blackout();
        noteOutputSentFrame(data, f.universe, f.dmxData);
        if (data->bars) data->bars->setData(f.dmxData);
        updateChannelPanel(data->lblChanInfo, f.universe, 0.0, data->sentCount, 0);
        feedLiveUniverse(false, f.universe, f.dmxData, f.timestampUs);
        logSuccess(tr("黑场: 已通过 %1 输出 (%2) 发送 512 通道全 0")
                       .arg(protocolTypeToString(data->type), data->lblTarget->text()));
    } else if (m_engine) {
        m_engine->blackoutOutputs();
        logSuccess(tr("黑场: 已向录制转发目标发送 512 通道全 0"));
    } else {
        logWarn(tr("黑场: 输出未运行 (本 tab 输出与录制转发均未启动), 已忽略"));
    }
}

QWidget *ArtNetRecorderMainWindow::buildOutputTabDmx512(ProtocolOutputTab *data) {
    auto *page = new QWidget();
    auto *root = new QGridLayout(page);
    root->setContentsMargins(14,14,14,14); root->setHorizontalSpacing(12); root->setVerticalSpacing(12);

    {
        auto *body = new QWidget();
        auto *form = new QFormLayout(body);
        form->setContentsMargins(0,0,0,0); form->setSpacing(6); form->setLabelAlignment(Qt::AlignRight);
        // 多串口输出: 数量 1-8, 每行 = 使能 + COM 口 (可编辑+过滤+跨行去重) + 域编号
        // (本 tab 不再使用 editSerialPort, 置 null; 单串口旧配置键 dmxOutSerialPort 已废弃)
        data->spinDmxCount = new QSpinBox(body);
        data->spinDmxCount->setRange(1, 8);
        data->spinDmxCount->setValue(1);
        data->spinDmxCount->setToolTip(tr("DMX512 输出数量 (1-8 行), 每行一个 COM 口对应一个 Universe"));
        form->addRow(tr("输出端口数量:"), data->spinDmxCount);
        data->dmxRowsHost = new QWidget(body);
        auto *rowsLay = new QVBoxLayout(data->dmxRowsHost);
        rowsLay->setContentsMargins(0, 0, 0, 0); rowsLay->setSpacing(4);
        form->addRow(tr("串口/域段:"), data->dmxRowsHost);
        connect(data->spinDmxCount, QOverload<int>::of(&QSpinBox::valueChanged), this,
                [this, data]{ rebuildDmxPortRows(data); saveUiConfig(); });
        rebuildDmxPortRows(data);
        auto *btnRow = new QHBoxLayout();
        data->btnStart = new QPushButton(tr("▶ 启动输出")); data->btnStart->setProperty("action","start");
        data->btnStop  = new QPushButton(tr("■ 停止"));     data->btnStop->setProperty("action","stop");
        data->btnStop->setEnabled(false);
        btnRow->addWidget(data->btnStart); btnRow->addWidget(data->btnStop); btnRow->addStretch();
        form->addRow(tr("操作:"), [&]{ auto *w=new QWidget(); w->setLayout(btnRow); return w; }());
        connect(data->btnStart, &QPushButton::clicked, this, [this,data]{ startOutputTab(data); });
        connect(data->btnStop,  &QPushButton::clicked, this, [this,data]{ stopOutputTab(data); });

        addOutputBlackoutRow(data, form);  // 参数卡: "黑场"按钮 (全通道置 0)

        addFwdSourceRadio(data, form);   // 参数卡顶部: "转发输出源"单选钮 (选择入口)
        root->addWidget(createCard(tr("DMX512 输出 (多串口 · 域段分割)"), body), 0, 0);
    }
    {
        auto *body = new QWidget();
        auto *form = new QFormLayout(body);
        form->setContentsMargins(0,0,0,0); form->setSpacing(6); form->setLabelAlignment(Qt::AlignRight);
        data->lblStatus=new QLabel(tr("未启动")); data->lblStatus->setProperty("role","badge"); data->lblStatus->setProperty("badge","warn");
        auto *c1=new QHBoxLayout(); data->lblSentCount=createValNumber(tr("0"),18); c1->addWidget(data->lblSentCount); c1->addStretch();
        data->lblTarget=new QLabel(tr("—"));
        form->addRow(createValLabel(tr("状态:")), data->lblStatus);
        form->addRow(createValLabel(tr("已发送帧:")), [&]{ auto *w=new QWidget(); w->setLayout(c1); return w; }());
        form->addRow(createValLabel(tr("输出路由:")), data->lblTarget);

        // (512 通道数据在下方独立卡片中显示)

        auto *testRow = new QHBoxLayout();
        auto *btnTest = new QPushButton(tr("🔨 测试发 1 帧")); btnTest->setProperty("action","icon");
        testRow->addWidget(btnTest); testRow->addStretch();
        form->addRow(tr("测试:"), [&]{ auto *w=new QWidget(); w->setLayout(testRow); return w; }());
        connect(btnTest, &QPushButton::clicked, this, [this, data]{
            if (!data->sink) return;
            LightFrame f; f.universe = 0; f.sourceProtocol = ProtocolType::Dmx512;
            f.dmxData = QByteArray(512, 0x80); f.timestampUs = QDateTime::currentMSecsSinceEpoch()*1000;
            data->sink->sendFrame(f);
            noteOutputSentFrame(data, f.universe, f.dmxData);
            if (data->bars) data->bars->setData(f.dmxData);
            updateChannelPanel(data->lblChanInfo,
                               quint16(data->spinUniverse ? data->spinUniverse->value() : f.universe),
                               0.0, data->sentCount, 0);
            // 同步到"实时输出"独立页 (按域缓存, 可切换域)
            feedLiveUniverse(false,
                             quint16(data->spinUniverse ? data->spinUniverse->value() : f.universe),
                             f.dmxData, f.timestampUs);
        });
        root->addWidget(createCard(tr("发送状态"), body), 0, 1);

        // === 数据监视卡片 (512 通道, 跨整行) ===
        auto *dataCard = createCard(tr("输出数据监视 (512 CH)"),
                                    createChannelPanel(&data->lblChanInfo, &data->bars, page));
        dataCard->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
        root->addWidget(dataCard, 2, 0, 1, 2);
        root->setRowStretch(2, 1);

    }
    root->setColumnStretch(0,1); root->setColumnStretch(1,1);
    return page;
}

QWidget *ArtNetRecorderMainWindow::buildOutputTabSacn(ProtocolOutputTab *data) {
    auto *page = new QWidget();
    auto *root = new QGridLayout(page);
    root->setContentsMargins(14,14,14,14); root->setHorizontalSpacing(12); root->setVerticalSpacing(12);

    // === 配置 ===
    {
        auto *body = new QWidget();
        auto *form = new QFormLayout(body);
        form->setContentsMargins(0,0,0,0); form->setSpacing(6); form->setLabelAlignment(Qt::AlignRight);

        data->editRemoteAddr = new QLineEdit(body);
        data->editRemoteAddr->setPlaceholderText(tr("留空 = 组播 239.255.x.x"));
        data->spinRemotePort = new QSpinBox(body); data->spinRemotePort->setRange(1024,65535); data->spinRemotePort->setValue(5568);
        data->spinUniverse = new QSpinBox(body); data->spinUniverse->setRange(1, 63999); data->spinUniverse->setValue(1);
        data->spinPriority = new QSpinBox(body); data->spinPriority->setRange(0, 200); data->spinPriority->setValue(100);

        form->addRow(tr("目标 IP:"), data->editRemoteAddr);
        form->addRow(tr("目标端口:"), data->spinRemotePort);
        form->addRow(tr("Universe:"), data->spinUniverse);
        form->addRow(tr("优先级:"), data->spinPriority);

        auto *btnRow = new QHBoxLayout();
        data->btnStart = new QPushButton(tr("▶ 启动输出")); data->btnStart->setProperty("action","start");
        data->btnStop  = new QPushButton(tr("■ 停止"));     data->btnStop->setProperty("action","stop");
        data->btnStop->setEnabled(false);
        btnRow->addWidget(data->btnStart); btnRow->addWidget(data->btnStop); btnRow->addStretch();
        form->addRow(tr("操作:"), [&]{ auto *w=new QWidget(); w->setLayout(btnRow); return w; }());

        connect(data->btnStart, &QPushButton::clicked, this, [this,data]{ startOutputTab(data); });
        connect(data->btnStop,  &QPushButton::clicked, this, [this,data]{ stopOutputTab(data); });

        addOutputBlackoutRow(data, form);  // 参数卡: "黑场"按钮 (全通道置 0)
        addFwdSourceRadio(data, form);   // 参数卡顶部: "转发输出源"单选钮 (选择入口)
        root->addWidget(createCard(tr("sACN (E1.31) 输出目标"), body), 0, 0);
    }

    // === 实时面板 ===
    {
        auto *body = new QWidget();
        auto *form = new QFormLayout(body);
        form->setContentsMargins(0,0,0,0); form->setSpacing(6); form->setLabelAlignment(Qt::AlignRight);

        data->lblStatus = new QLabel(tr("未启动")); data->lblStatus->setProperty("role","badge"); data->lblStatus->setProperty("badge","warn");
        auto *c1 = new QHBoxLayout(); data->lblSentCount = createValNumber(tr("0"),18);
        c1->addWidget(data->lblSentCount); c1->addStretch();
        data->lblTarget = new QLabel(tr("—"));

        form->addRow(createValLabel(tr("状态:")), data->lblStatus);
        form->addRow(createValLabel(tr("已发送包:")), [&]{ auto *w=new QWidget(); w->setLayout(c1); return w; }());
        form->addRow(createValLabel(tr("目标地址:")), data->lblTarget);

        // (512 通道数据在下方独立卡片中显示)

        auto *testRow = new QHBoxLayout();
        auto *btnRamp = new QPushButton(tr("🔨 发 1 帧渐变测试")); btnRamp->setProperty("action","icon");
        auto *btnFull = new QPushButton(tr("🔨 发 1 帧全 255")); btnFull->setProperty("action","icon");
        testRow->addWidget(btnRamp); testRow->addWidget(btnFull); testRow->addStretch();
        form->addRow(tr("测试发送:"), [&]{ auto *w=new QWidget(); w->setLayout(testRow); return w; }());

        connect(btnRamp, &QPushButton::clicked, this, [this, data]{
            if (!data->sink) return;
            LightFrame f; f.universe = 0; f.sourceProtocol = ProtocolType::Sacn;
            f.dmxData = QByteArray(512, 0);
            for (int i = 0; i < 512; ++i) f.dmxData[i] = char(i % 256);
            f.timestampUs = QDateTime::currentMSecsSinceEpoch() * 1000;
            data->sink->sendFrame(f);
            noteOutputSentFrame(data, f.universe, f.dmxData);
            if (data->bars) data->bars->setData(f.dmxData);
            updateChannelPanel(data->lblChanInfo,
                               quint16(data->spinUniverse ? data->spinUniverse->value() : f.universe),
                               0.0, data->sentCount, 0);
            // 同步到"实时输出"独立页 (按域缓存, 可切换域)
            feedLiveUniverse(false,
                             quint16(data->spinUniverse ? data->spinUniverse->value() : f.universe),
                             f.dmxData, f.timestampUs);
        });
        connect(btnFull, &QPushButton::clicked, this, [this, data]{
            if (!data->sink) return;
            LightFrame f; f.universe = 0; f.sourceProtocol = ProtocolType::Sacn;
            f.dmxData = QByteArray(512, char(0xFF));
            f.timestampUs = QDateTime::currentMSecsSinceEpoch() * 1000;
            data->sink->sendFrame(f);
            noteOutputSentFrame(data, f.universe, f.dmxData);
            if (data->bars) data->bars->setData(f.dmxData);
            updateChannelPanel(data->lblChanInfo,
                               quint16(data->spinUniverse ? data->spinUniverse->value() : f.universe),
                               0.0, data->sentCount, 0);
            // 同步到"实时输出"独立页 (按域缓存, 可切换域)
            feedLiveUniverse(false,
                             quint16(data->spinUniverse ? data->spinUniverse->value() : f.universe),
                             f.dmxData, f.timestampUs);
        });

        root->addWidget(createCard(tr("发送状态"), body), 0, 1);

        // === 数据监视卡片 (512 通道, 跨整行) ===
        auto *dataCard = createCard(tr("输出数据监视 (512 CH)"),
                                    createChannelPanel(&data->lblChanInfo, &data->bars, page));
        dataCard->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
        root->addWidget(dataCard, 2, 0, 1, 2);
        root->setRowStretch(2, 1);

    }

    root->setColumnStretch(0,1); root->setColumnStretch(1,1);
    return page;
}


// --- 输出 tab 启动/停止 ---
void ArtNetRecorderMainWindow::startOutputTab(ProtocolOutputTab *tab) {
    if (tab->sink) { stopOutputTab(tab); }

    DmxMultiSink *dmxMulti = nullptr;   // dmx512 tab: 多串口复合 Sink (lblTarget 摘要用)

    // DMX512 使用 UI 本地复合 Sink: 多串口域段分割 (每 COM 口 1 个 Universe)
    if (tab->key == "dmx512") {
        QList<DmxPortEntry> entries;
        QStringList usedPorts;   // 兜底校验: 一个串口只能被一行独占 (同桥接页 usedPorts 逻辑)
        for (int i = 0; i < tab->dmxPortCombos.size(); ++i) {
            DmxPortEntry e;
            e.enabled = tab->dmxEnables.value(i) ? tab->dmxEnables.value(i)->isChecked() : false;
            QComboBox *cmb = tab->dmxPortCombos.value(i);
            const int ci = cmb ? cmb->currentIndex() : -1;
            if (ci >= 0)      e.port = cmb->itemData(ci).toString().trimmed();
            else if (cmb)     e.port = cmb->currentText().trimmed();   // 手输非列表文本
            e.universe = tab->dmxUniverseSpins.value(i)
                             ? quint16(tab->dmxUniverseSpins.value(i)->value()) : quint16(i);
            if (e.enabled && !e.port.isEmpty()) {
                bool dup = false;
                for (const QString &p : usedPorts)
                    if (p.compare(e.port, Qt::CaseInsensitive) == 0) { dup = true; break; }
                if (dup) {
                    logWarn(tr("DMX512 输出 %1 与其他行重复使用串口 %2, 已跳过该行 "
                               "(一个串口只能接一路 DMX 线, 请为多行选择不同串口)")
                               .arg(i + 1).arg(e.port));
                    e.enabled = false;
                } else {
                    usedPorts << e.port;
                }
            }
            entries.append(e);
        }
        if (usedPorts.isEmpty()) {
            tab->lblStatus->setText(tr("无有效串口")); tab->lblStatus->setProperty("badge","error");
            tab->lblStatus->style()->unpolish(tab->lblStatus); tab->lblStatus->style()->polish(tab->lblStatus);
            logError(tr("DMX512 输出: 无有效串口行 (未启用或未选择 COM 口), 启动取消"));
            return;
        }
        dmxMulti = new DmxMultiSink();
        dmxMulti->setEntries(entries);
        tab->sink = dmxMulti;
    } else if (tab->key == "sacn") {
        // sACN 使用 UI 内嵌 Sink (生产层暂未提供)
        auto *impl = new SacnSinkImpl();
        if (tab->spinUniverse) impl->universe = quint16(tab->spinUniverse->value());
        if (tab->spinPriority) impl->priority = quint8(tab->spinPriority->value());
        tab->sink = impl;
    } else {
        tab->sink = ProtocolFactory::createSink(tab->type);
    }
    if (!tab->sink) {
        tab->lblStatus->setText(tr("创建失败")); tab->lblStatus->setProperty("badge","error");
        tab->lblStatus->style()->unpolish(tab->lblStatus); tab->lblStatus->style()->polish(tab->lblStatus);
        logError(tr("创建 Sink 失败, key=%1").arg(tab->key)); return;
    }

    ConnectionParams params;
    params.protocol = tab->type;
    if (tab->editRemoteAddr)  params.remoteAddress = tab->editRemoteAddr->text();
    if (tab->spinRemotePort)  params.remotePort = quint16(tab->spinRemotePort->value());
    if (tab->editSerialPort)  params.serialPortName = tab->editSerialPort->text();
    if (tab->spinUniverse)    params.filterUniverses = { quint16(tab->spinUniverse->value()) };

    connect(tab->sink, &IProtocolSink::frameSent, this, [this,tab](quint16 u, quint64 c){
        onOutputTabFrameSent(tab, u, c);
    });
    connect(tab->sink, &IProtocolSink::started,  this, [this,tab](const QString &info){
        onOutputTabStarted(tab, info);
    });
    connect(tab->sink, &IProtocolSink::stopped,  this, [this,tab]{ onOutputTabStopped(tab); });
    connect(tab->sink, &IProtocolSink::errorOccurred, this, [this,tab](const QString &e){
        onOutputTabError(tab, e);
    });
    connect(tab->sink, &IProtocolSink::sendError, this, [this,tab](const QString &e){
        onOutputTabError(tab, e);
    });

    if (!tab->sink->start(params)) {
        tab->lblStatus->setText(tr("启动失败")); tab->lblStatus->setProperty("badge","error");
        tab->lblStatus->style()->unpolish(tab->lblStatus); tab->lblStatus->style()->polish(tab->lblStatus);
        logError(tr("%1 Sink start() 失败").arg(protocolTypeToString(tab->type)));
        delete tab->sink; tab->sink = nullptr; return;
    }

    tab->sentCount = 0;
    tab->btnStart->setEnabled(false); tab->btnStop->setEnabled(true);
    tab->lblStatus->setText(tr("运行中")); tab->lblStatus->setProperty("badge","ok");
    tab->lblStatus->style()->unpolish(tab->lblStatus); tab->lblStatus->style()->polish(tab->lblStatus);
    if (dmxMulti) {
        tab->lblTarget->setText(dmxMulti->routingSummary());   // "COM3→u0 COM4→u1"
    } else {
        tab->lblTarget->setText(params.serialPortName.isEmpty()
                                ? QString("%1:%2").arg(params.remoteAddress.isEmpty() ? tr("组播") : params.remoteAddress)
                                      .arg(params.remotePort ? params.remotePort : 5568)
                                : params.serialPortName);
    }
    logSuccess(tr("%1 Sink 已启动 — 目标 %2").arg(protocolTypeToString(tab->type), tab->lblTarget->text()));
    applyOutputSourceSelection();   // 运行态变化 → 按选择规则重算各 tab 启动按钮可用性
    refreshOutputSourceStatus();
}

void ArtNetRecorderMainWindow::stopOutputTab(ProtocolOutputTab *tab) {
    if (!tab->sink) return;
    tab->sink->stop();
    tab->sink->deleteLater();
    tab->sink = nullptr;
    tab->btnStart->setEnabled(true); tab->btnStop->setEnabled(false);
    tab->lblStatus->setText(tr("已停止")); tab->lblStatus->setProperty("badge","idle");
    tab->lblStatus->style()->unpolish(tab->lblStatus); tab->lblStatus->style()->polish(tab->lblStatus);
    logInfo(tr("%1 Sink 已停止 — 共发送 %2 帧").arg(protocolTypeToString(tab->type)).arg(tab->sentCount));
    applyOutputSourceSelection();   // 本源 btnStart 恢复受选择规则约束 (非选定源保持禁用)
    refreshOutputSourceStatus();
}

// --- 输出 tab 槽 ---
void ArtNetRecorderMainWindow::onOutputTabFrameSent(ProtocolOutputTab *tab, quint16 universe, quint64 count) {
    tab->sentCount += count;
    tab->lblSentCount->setText(QString::number(tab->sentCount));
    Q_UNUSED(universe);
}
void ArtNetRecorderMainWindow::onOutputTabStarted(ProtocolOutputTab *tab, const QString &info) {
    logInfo(tr("[%1] 启动成功: %2").arg(protocolTypeToString(tab->type), info));
}
void ArtNetRecorderMainWindow::onOutputTabStopped(ProtocolOutputTab *tab) {
    logInfo(tr("[%1] Sink stopped").arg(protocolTypeToString(tab->type)));
}
void ArtNetRecorderMainWindow::onOutputTabError(ProtocolOutputTab *tab, const QString &e) {
    logError(tr("[%1] %2").arg(protocolTypeToString(tab->type), e));
    tab->lblStatus->setText(tr("错误")); tab->lblStatus->setProperty("badge","error");
    tab->lblStatus->style()->unpolish(tab->lblStatus); tab->lblStatus->style()->polish(tab->lblStatus);
}

// ============================================================
// 定时刷新 UI — 顶部时钟 + 运行时长 (250ms)
// ============================================================
void ArtNetRecorderMainWindow::tickUpdate() {
    m_lblTopClock->setText(QDateTime::currentDateTime().toString("yyyy-MM-dd HH:mm:ss"));
    refreshReplayUi();   // 重演卡状态兜底刷新 (含内建模式播完/输入页手动停止复位)

    if (m_startWallUs > 0) {
        qint64 elapsedMs = (QDateTime::currentMSecsSinceEpoch() * 1000 - m_startWallUs) / 1000;
        int h = elapsedMs / 3600000;
        int m = (elapsedMs % 3600000) / 60000;
        int s = (elapsedMs % 60000) / 1000;
        m_lblRuntime->setText(QString("%1:%2:%3")
                                   .arg(h, 2, 10, QChar('0'))
                                   .arg(m, 2, 10, QChar('0'))
                                   .arg(s, 2, 10, QChar('0')));
    }

    updateNavIndicators();
}

// ============================================================
// 导航运行标记: 测试页显示「● 测试中」, 实时页有数据时显示「● 有数据」
// ============================================================
void ArtNetRecorderMainWindow::updateNavIndicators() {
    if (!m_navList || m_navBaseTexts.size() < m_navList->count()) return;

    const qint64 nowUs = QDateTime::currentMSecsSinceEpoch() * 1000;
    auto setMark = [this](int row, const QString &mark, const QColor &color) {
        if (row < 0 || row >= m_navList->count()) return;
        QListWidgetItem *it = m_navList->item(row);
        if (!it) return;
        const QString base = m_navBaseTexts.value(row);
        const QString text = mark.isEmpty() ? base : (base + QStringLiteral("  ") + mark);
        if (it->text() != text) it->setText(text);
        if (mark.isEmpty()) {
            it->setData(Qt::ForegroundRole, QVariant());
        } else if (it->foreground().color() != color) {
            it->setForeground(color);
        }
    };

    const bool artnetRun = m_artnetTest && (m_artnetTest->txSocket || m_artnetTest->rxTestMode);
    const bool npuRun    = m_npuTest && (m_npuTest->txSocket || m_npuTest->rxTestMode);
    const bool sacnRun   = m_sacnTest && (m_sacnTest->txSocket || m_sacnTest->rxTestMode);
    const bool dmxRun    = (m_dmxTxSerial != nullptr) || m_dmxRxTestMode;
    const bool brRun     = (m_brSocket != nullptr);
    const bool d2aRun    = (m_d2aSocket != nullptr);
    const bool np2dRun   = (m_np2dSource != nullptr);
    const bool sbrRun    = (m_sbrSocket != nullptr);
    const bool rdmRun    = m_rdmListening;

    // 按标签文本定位导航行 (原硬编码行号在删除"时间码源"页后整体错位 1 行)
    auto rowOf = [this](const QString &key) {
        for (int i = 0; i < m_navBaseTexts.size(); ++i)
            if (m_navBaseTexts.at(i).contains(key, Qt::CaseInsensitive)) return i;
        return -1;
    };

    const QColor runColor("#00e676");
    setMark(rowOf(QStringLiteral("Art-Net 测试")), artnetRun ? QStringLiteral("● 测试中") : QString(), runColor);
    setMark(rowOf(QStringLiteral("NPU 测试")),     npuRun    ? QStringLiteral("● 测试中") : QString(), runColor);
    setMark(rowOf(QStringLiteral("sACN 测试")),    sacnRun   ? QStringLiteral("● 测试中") : QString(), runColor);
    setMark(rowOf(QStringLiteral("RDM 测试")),     rdmRun    ? QStringLiteral("● 测试中") : QString(), runColor);
    setMark(rowOf(QStringLiteral("DMX512 测试")),  dmxRun    ? QStringLiteral("● 测试中") : QString(), runColor);
    setMark(rowOf(QStringLiteral("Art-Net 转 DMX")), brRun   ? QStringLiteral("● 转换中") : QString(), QColor("#ffb300"));
    setMark(rowOf(QStringLiteral("DMX 转 Art-Net")), d2aRun  ? QStringLiteral("● 转换中") : QString(), QColor("#ffb300"));
    setMark(rowOf(QStringLiteral("NPU 转 DMX")),   np2dRun   ? QStringLiteral("● 转换中") : QString(), QColor("#ffb300"));
    setMark(rowOf(QStringLiteral("sACN 转 DMX")),  sbrRun    ? QStringLiteral("● 转换中") : QString(), QColor("#ffb300"));

    const bool inActive  = m_liveInActiveUs  > 0 && (nowUs - m_liveInActiveUs)  < 2000000;
    const bool outActive = m_liveOutActiveUs > 0 && (nowUs - m_liveOutActiveUs) < 2000000;
    const QColor dataColor("#00d4ff");
    setMark(rowOf(QStringLiteral("实时输入")), inActive  ? QStringLiteral("● 有数据") : QString(), dataColor);
    setMark(rowOf(QStringLiteral("实时输出")), outActive ? QStringLiteral("● 有数据") : QString(), dataColor);

    // 录制仪表盘: 有任务在执行时追加「录制中/重演中」字样 (tickUpdate 周期刷新)
    {
        const bool recRun  = (m_engine != nullptr);
        const bool repRun  = m_replayExtActive || m_replayBuiltinActive;
        QString dashMark;
        QColor  dashColor = runColor;
        if (recRun && repRun) { dashMark = QStringLiteral("● 录制中·重演中"); dashColor = QColor("#ff9100"); }
        else if (recRun)      { dashMark = QStringLiteral("● 录制中"); }
        else if (repRun)      { dashMark = QStringLiteral("● 重演中"); dashColor = QColor("#ffb300"); }
        setMark(rowOf(QStringLiteral("录制仪表盘")), dashMark, dashColor);
    }
}

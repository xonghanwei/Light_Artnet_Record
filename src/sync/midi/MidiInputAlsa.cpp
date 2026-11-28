// MidiInputAlsa.cpp — Linux ALSA sequencer MIDI 输入实现
//
// 通过 ALSA sequencer 订阅源端口, 用独立线程 poll 事件,
// 经 snd_midi_event_decode 还原为原始 MIDI 字节, 再按 WinMM 的
// dwParam1 布局 (status | data1<<8 | data2<<16) 回调上层。
#include "MidiInputAlsa.h"

#ifdef ARTNET_WITH_ALSA
#include <poll.h>
#include <QList>
#include <QVarLengthArray>
#include "../../core/Logger.h"

namespace {

struct AlsaSrc {
    int client = -1;
    int port = -1;
    QString name;
};

// 枚举具备可读能力的 MIDI 源端口 (排除自身客户端)
QList<AlsaSrc> enumSources(snd_seq_t *seq, int ownClient) {
    QList<AlsaSrc> out;
    snd_seq_client_info_t *cinfo = nullptr;
    snd_seq_port_info_t *pinfo = nullptr;
    snd_seq_client_info_alloca(&cinfo);
    snd_seq_port_info_alloca(&pinfo);

    snd_seq_client_info_set_client(cinfo, -1);
    while (snd_seq_query_next_client(seq, cinfo) >= 0) {
        const int c = snd_seq_client_info_get_client(cinfo);
        if (c == ownClient) continue;
        const char *cname = snd_seq_client_info_get_name(cinfo);

        snd_seq_port_info_set_client(pinfo, c);
        snd_seq_port_info_set_port(pinfo, -1);
        while (snd_seq_query_next_port(seq, pinfo) >= 0) {
            const unsigned caps = snd_seq_port_info_get_capability(pinfo);
            const unsigned type = snd_seq_port_info_get_type(pinfo);
            const bool canRead = (caps & SND_SEQ_PORT_CAP_READ)
                                 && (caps & SND_SEQ_PORT_CAP_SUBS_READ);
            if (!canRead || !(type & SND_SEQ_PORT_TYPE_MIDI_GENERIC)) continue;

            AlsaSrc s;
            s.client = c;
            s.port = snd_seq_port_info_get_port(pinfo);
            s.name = QStringLiteral("%1:%2")
                         .arg(QString::fromUtf8(cname ? cname : ""))
                         .arg(QString::fromUtf8(snd_seq_port_info_get_name(pinfo)));
            out.append(s);
        }
    }
    return out;
}

bool openTempSeq(snd_seq_t **seq) {
    if (snd_seq_open(seq, "default", SND_SEQ_OPEN_INPUT, SND_SEQ_NONBLOCK) < 0) {
        *seq = nullptr;
        return false;
    }
    return true;
}

} // namespace

MidiInputAlsa::~MidiInputAlsa() { close(); }

int MidiInputAlsa::deviceCount() {
    snd_seq_t *seq = nullptr;
    if (!openTempSeq(&seq)) return 0;
    const int n = int(enumSources(seq, snd_seq_client_id(seq)).size());
    snd_seq_close(seq);
    return n;
}

QStringList MidiInputAlsa::deviceNames() {
    QStringList out;
    snd_seq_t *seq = nullptr;
    if (!openTempSeq(&seq)) return out;
    const QList<AlsaSrc> list = enumSources(seq, snd_seq_client_id(seq));
    for (const AlsaSrc &s : list) out << s.name;
    snd_seq_close(seq);
    return out;
}

bool MidiInputAlsa::open(int deviceIndex, const QString &deviceName,
                         RawMsgHandler handler) {
    close();
    m_error.clear();

    snd_seq_t *seq = nullptr;
    if (snd_seq_open(&seq, "default", SND_SEQ_OPEN_INPUT, 0) < 0) {
        m_error = QStringLiteral("无法打开 ALSA sequencer (default)");
        return false;
    }
    snd_seq_set_client_name(seq, "LightArtnetRecord");
    const int ownClient = snd_seq_client_id(seq);
    const int port = snd_seq_create_simple_port(
        seq, "in",
        SND_SEQ_PORT_CAP_WRITE | SND_SEQ_PORT_CAP_SUBS_WRITE,
        SND_SEQ_PORT_TYPE_MIDI_GENERIC | SND_SEQ_PORT_TYPE_APPLICATION);
    if (port < 0) {
        m_error = QStringLiteral("创建 ALSA 输入端口失败");
        snd_seq_close(seq);
        return false;
    }

    const QList<AlsaSrc> list = enumSources(seq, ownClient);
    if (list.isEmpty()) {
        m_error = QStringLiteral("未找到 ALSA MIDI 输入源 (检查 aconnect -l)");
        snd_seq_close(seq);
        return false;
    }

    AlsaSrc chosen;
    bool found = false;
    if (deviceIndex >= 0) {
        if (deviceIndex >= list.size()) {
            m_error = QStringLiteral("MIDI 设备索引 %1 超出范围 (共 %2 个)")
                          .arg(deviceIndex).arg(list.size());
            snd_seq_close(seq);
            return false;
        }
        chosen = list.at(deviceIndex);
        found = true;
    } else if (!deviceName.trimmed().isEmpty()) {
        const QString wanted = deviceName.trimmed();
        for (const AlsaSrc &s : list) {
            if (s.name.contains(wanted, Qt::CaseInsensitive)) {
                chosen = s;
                found = true;
                break;
            }
        }
        if (!found)
            LOG_WARN(QString("[MidiInputAlsa] 找不到设备 \"%1\", 改用第一个").arg(wanted));
    }
    if (!found) chosen = list.first();

    if (snd_seq_connect_from(seq, port, chosen.client, chosen.port) < 0) {
        m_error = QStringLiteral("订阅 MIDI 输入源失败: %1").arg(chosen.name);
        snd_seq_close(seq);
        return false;
    }
    if (snd_midi_event_new(256, &m_parser) < 0) {
        m_error = QStringLiteral("创建 MIDI 事件解析器失败");
        snd_seq_close(seq);
        return false;
    }

    m_seq = seq;
    m_port = port;
    m_ownClient = ownClient;
    m_deviceName = chosen.name;
    m_handler = std::move(handler);
    m_open.store(true);
    m_run.store(true);
    m_thread = std::thread([this] { run(); });

    LOG_INFO(QString("[MidiInputAlsa] 已绑定 MIDI 输入: %1").arg(m_deviceName));
    return true;
}

void MidiInputAlsa::close() {
    m_run.store(false);
    if (m_thread.joinable()) m_thread.join();

    if (m_parser) { snd_midi_event_free(m_parser); m_parser = nullptr; }
    if (m_seq)    { snd_seq_close(m_seq);          m_seq = nullptr; }
    m_port = -1;
    m_ownClient = -1;
    m_open.store(false);
    m_handler = nullptr;
    if (!m_deviceName.isEmpty()) LOG_INFO("[MidiInputAlsa] MIDI 输入已关闭");
    m_deviceName.clear();
}

void MidiInputAlsa::run() {
    const int nfds = snd_seq_poll_descriptors_count(m_seq, POLLIN);
    if (nfds <= 0) return;
    QVarLengthArray<pollfd, 8> pfds(nfds);

    while (m_run.load()) {
        snd_seq_poll_descriptors(m_seq, pfds.data(), nfds, POLLIN);
        const int pr = ::poll(pfds.data(), nfds, 100);
        if (pr <= 0) continue;

        // fetch=1: 先从内核预取事件, 否则 input_pending 恒为 0
        snd_seq_event_t *ev = nullptr;
        while (m_run.load() && snd_seq_event_input_pending(m_seq, 1) > 0) {
            if (snd_seq_event_input(m_seq, &ev) < 0 || !ev) break;
            handleEvent(ev);
        }
    }
}

void MidiInputAlsa::handleEvent(snd_seq_event_t *ev) {
    if (!ev || !m_parser) return;
    switch (ev->type) {
        case SND_SEQ_EVENT_SENSING:
        case SND_SEQ_EVENT_PORT_SUBSCRIBED:
        case SND_SEQ_EVENT_PORT_UNSUBSCRIBED:
        case SND_SEQ_EVENT_CLIENT_START:
        case SND_SEQ_EVENT_CLIENT_EXIT:
            return;
        default:
            break;
    }

    unsigned char buf[256];
    const long n = snd_midi_event_decode(m_parser, buf, sizeof(buf), ev);
    if (n <= 0) return;   // 非 MIDI 事件

    quint32 raw = 0;
    const long take = n < 3 ? n : 3;
    for (long i = 0; i < take; ++i)
        raw |= quint32(buf[i]) << (8 * i);

    if (m_handler) m_handler(raw);
}

#endif // ARTNET_WITH_ALSA

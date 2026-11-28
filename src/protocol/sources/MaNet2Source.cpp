// MaNet2Source.cpp - grandMA2 MA-Net2 组播接收 (真实协议, 抓包实证)
#include "MaNet2Source.h"
#include "../../core/Logger.h"
#include <QNetworkDatagram>
#include <QNetworkInterface>
#include <QHostAddress>
#include <QRandomGenerator>
#include <QCryptographicHash>
#include <algorithm>
#include <cstring>

namespace {

inline quint16 rdU16(const char *p) {
    return quint16(quint8(p[0]) | (quint16(quint8(p[1])) << 8));
}
inline quint32 rdU32(const char *p) {
    return quint32(quint8(p[0]))
         | (quint32(quint8(p[1])) << 8)
         | (quint32(quint8(p[2])) << 16)
         | (quint32(quint8(p[3])) << 24);
}
// IP 字段为网络字节序 (线上 c0 a8 01 62 = 192.168.1.98), 解析后与 QHostAddress::toIPv4Address() 同值
inline quint32 rdIP(const char *p) {
    return (quint32(quint8(p[0])) << 24)
         | (quint32(quint8(p[1])) << 16)
         | (quint32(quint8(p[2])) << 8)
         |  quint32(quint8(p[3]));
}
inline QString ipStr(quint32 ip) {
    return QHostAddress(ip).toString();
}

} // namespace

// ============================ 静态解析/构造 ============================

namespace MaNet2 {

bool parseHeader(const QByteArray &pkt, Header &out) {
    if (pkt.size() < HEADER_SIZE) return false;
    const char *h = pkt.constData();
    out.senderIp  = rdIP(h + 0);
    out.role      = quint8(h[4]);
    out.flags     = rdU16(h + 6);
    out.seq       = rdU16(h + 8);
    out.group     = rdU16(h + 10);
    out.msgType   = rdU16(h + 12);
    out.subType   = rdU16(h + 14);
    out.timestamp = rdU32(h + 16);
    out.consoleIp = rdIP(h + 28);
    out.flag36    = rdU32(h + 36);
    return true;
}

bool parsePresenceName(const QByteArray &pkt, QString &name) {
    // Presence(224B): 偏移 0x44 处 u8 名称长 (会话变体) 或 0x45 (广播变体多一个 00)
    if (pkt.size() < 100) return false;
    for (int off : { 0x44, 0x45 }) {
        const int len = quint8(pkt.at(off));
        if (len >= 1 && len <= 63 && off + 1 + len <= pkt.size()) {
            QByteArray raw = pkt.mid(off + 1, len);
            const int nul = raw.indexOf('\0');
            if (nul >= 0) raw.truncate(nul);
            // 名称字段后必须全为 0 (避免把随机数据误判为名称)
            if (!raw.isEmpty() && !raw.contains('\0')) {
                name = QString::fromUtf8(raw);
                return true;
            }
        }
    }
    return false;
}

bool parseSessionInfo(const QByteArray &pkt, QString &showName) {
    // SessionInfo(104B): 偏移 48 控台IP, 52: u16 名称字段长(大端) + 名称 (NUL 截断)
    if (pkt.size() < 54) return false;
    const int len = quint16(quint8(pkt.at(52)) << 8 | quint8(pkt.at(53)));
    if (len <= 0 || 54 + len > pkt.size()) return false;
    QByteArray raw = pkt.mid(54, len);
    const int nul = raw.indexOf('\0');
    if (nul >= 0) raw.truncate(nul);
    showName = QString::fromUtf8(raw);
    return !showName.isEmpty();
}

QByteArray extractDmx(const QByteArray &payload, int *blockCount, quint16 *firstLen) {
    // 0x0092 body: [u16 bodyLen][10B 前导] + N × TLV 块 [u16 L][u8 type=01][u8 sub][数据 L-2B]
    // 块总长 2+L; L 非法或越界即停止 (NPU 流不闭合, 应先按 role=控台 过滤)
    // sub=0xFF 数据块 (控台 .23 2026-11-20 线上实证): 每 17B 一组 [状态字节][16 通道值]。
    //   状态=0xFF 组有效取 16 值; 状态≠0xFF 组无效 (delta 块未变组含残留字节, 如槽2恒 255),
    //   整组置零保持通道对齐。直接拼接会让状态/残留值成为 ch1/18/35... 幽灵 255。
    //   实证: ch1 推子 0→224→240→248→255 仅出现在状态=FF 组。
    // sub!=0xFF 块 (观测块) 维持原样拼接。
    if (blockCount) *blockCount = 0;
    if (firstLen) *firstLen = 0;
    if (payload.size() < 16) return QByteArray();
    QByteArray out;
    int pos = 12;
    int count = 0;
    while (pos + 4 <= payload.size()) {
        const int L = int(rdU16(payload.constData() + pos));
        if (L < 2 || pos + 2 + L > payload.size()) break;
        if (count == 0 && firstLen) *firstLen = quint16(L);
        const quint8 type = quint8(payload.at(pos + 2));
        if (type == 0x01) {
            const QByteArray d = payload.mid(pos + 4, L - 2);
            if (quint8(payload.at(pos + 3)) == 0xFF) {
                for (int g = 0; g + 1 <= d.size(); g += 17) {
                    const int n = qMin(16, d.size() - g - 1);
                    if (quint8(d.at(g)) == 0xFF) out.append(d.mid(g + 1, n));
                    else out.append(QByteArray(n, '\0'));
                }
            } else {
                out.append(d);
            }
            ++count;
        }
        pos += 2 + L;
    }
    if (blockCount) *blockCount = count;
    return out;
}

quint8 extractUniverse(const QByteArray &payload) {
    // 前导 byte[7] (包偏移 55) = universe 序号 0~7
    if (payload.size() < 12) return 0xFF;
    return quint8(payload.at(7));
}

QByteArray buildPresence(quint32 selfIp, const QString &deviceName, const QByteArray &mac6,
                         quint16 seq, quint32 timestamp, bool broadcast, quint32 consoleIp,
                         quint32 ctr40, bool paired, quint32 instanceId, quint32 uptimeSec) {
    // 真实 NPU (.98 HH_NPU(6)) Presence 224B 模板 (cap.pcapng 抓包 rec), 复制后仅打身份字段补丁。
    // 此前手工逐字段拼装存在三处硬伤: IP 写成小端 (控台读到 98.1.168.192 而忽略设备)、
    // 广播变体名称多插 0x00 致 68~143 整体错位、偏移 40/44 与 0xb4~0xcb 能力/版本块全 0。
    static const QByteArray kTplSession = QByteArray::fromHex(
        "c0a8016202000080b000020180000024" "360700000000000000000000c0a80119"
        "08000001a10000000f0401000f040100" "90020100080000000000000000000000"
        "030403031f48485f4e50552836290000" "00000000000000000000000000000000"
        "00000000a0ad9f5dc2ac0000c0a80162" "02000080ffffff00fe80000000000000"
        "a2ad9ffffe5dc2ac0200006202000080" "00000000000000000000000000000000"
        "00000000000000000000000000000000" "000000003d000000983a000020000000"
        "e803341c010001005502df1900000000" "00000000000000000000000000000000");
    static const QByteArray kTplBroadcast = QByteArray::fromHex(
        "c0a8016202000080b0000101803f0024" "000000000000000000000000ffffffff"
        "ff00000ca1000000d8070100d8070100" "900101ffff0000000000000000000000"
        "030403031f48485f4e50552836290000" "00000000000000000000000000000000"
        "00000000a0ad9f5dc2ac0000c0a80162" "02000080ffffff00fe80000000000000"
        "a2ad9ffffe5dc2ac0200006202000080" "00000000000000000000000000000000"
        "00000000000000000000000000000000" "000000005d000000983a000020000000"
        "e803341c010001006002d31900000000" "00000000000000000000000000000000");

    QByteArray pkt = broadcast ? kTplBroadcast : kTplSession;
    char *d = pkt.data();
    auto w16 = [d](int off, quint16 v) { d[off] = char(v & 0xFF); d[off + 1] = char((v >> 8) & 0xFF); };
    auto w32 = [d](int off, quint32 v) { for (int i = 0; i < 4; ++i) d[off + i] = char((v >> (8 * i)) & 0xFF); };
    auto wIP = [d](int off, quint32 ip) { for (int i = 0; i < 4; ++i) d[off + i] = char((ip >> (24 - 8 * i)) & 0xFF); };

    wIP(0, selfIp);                                        // 0  发送者 IP (网络序)
    w16(8, seq);                                           // 8  seq
    w32(16, timestamp);                                    // 16 时基
    wIP(28, broadcast ? 0xFFFFFFFFu : consoleIp);          // 28 控台 IP
    QByteArray name = deviceName.toUtf8().left(31);
    d[68] = char(0x1f);                                    // 名称定长字段 31B (真实设备恒 0x1f)
    std::memset(d + 69, 0, 31);
    std::memcpy(d + 69, name.constData(), size_t(name.size()));
    QByteArray mac = mac6.left(6);
    mac.append(QByteArray(6 - mac.size(), '\0'));
    std::memcpy(d + 100, mac.constData(), 6);              // 100 MAC
    wIP(108, selfIp);                                      // 108 selfIp (网络序)
    d[128] = char(quint8(mac[0]) ^ 0x02);                  // 128 EUI-64 (U/L 位翻转)
    std::memcpy(d + 129, mac.constData() + 1, 2);
    d[131] = char(0xFF); d[132] = char(0xFE);
    std::memcpy(d + 133, mac.constData() + 3, 3);
    d[139] = char(selfIp & 0xFF);                          // 139 selfIp 末字节
    if (ctr40) { w32(40, ctr40); w32(44, ctr40); }         // 40/44 控台会话计数器空间 (30 实证)
    d[10] = char(paired ? 0x02 : 0x01);                    // 10 配对状态位: .98 灰态实证 01, 绿态 02 (模板写死 02 曾致未配对即冒充成员)
    if (instanceId) w32(200, instanceId);                  // 200 设备实例 ID: 须与 REG 264 一致 (repair24 .98 全链路恒定)
    if (uptimeSec)  w16(180, quint16(uptimeSec));          // 180 运行秒数: .98 实证 +1/s (模板残留值曾固定不变)
    return pkt;
}

QByteArray buildJoin(quint32 selfIp, quint32 consoleIp, quint16 seq, quint32 cmd, bool broadcast,
                     quint32 ctr40, bool ackVariant) {
    // 真实 NPU (.98) Join 60B 抓包模板 (manet2_capture.bin rec#138/#190), 打身份+cmd 补丁。
    // 广播变体 0x3F82 (头28=ffffffff) / 会话变体 0x0082 (头28=控台IP);
    // 偏移52 cmd = 设备侧递增命令计数器 (配对期观测 .98 每收/发一命令 +1)
    // 30.pcapng 黄金应答逐字节 (tx_log21 diff 实证: 旧模板 byte35 0x19/0x1f 无效, 黄金恒 0x13)
    static const QByteArray kTplJoinBc = QByteArray::fromHex(
        "c0a80162020000800c000101823f0024" "000000000000000000000000ffffffff"
        "ff000013a10000001eea15001eea1500" "c0a801197300000001000000");
    static const QByteArray kTplJoinSess = QByteArray::fromHex(
        "c0a80162020000800c00010182000024" "000000000000000000000000c0a80119"
        "ff000013a10000005aea15005aea1500" "c0a801197400000001000000");

    QByteArray pkt = broadcast ? kTplJoinBc : kTplJoinSess;
    char *d = pkt.data();
    auto w16 = [d](int off, quint16 v) { d[off] = char(v & 0xFF); d[off + 1] = char((v >> 8) & 0xFF); };
    auto w32 = [d](int off, quint32 v) { for (int i = 0; i < 4; ++i) d[off + i] = char((v >> (8 * i)) & 0xFF); };
    auto wIP = [d](int off, quint32 ip) { for (int i = 0; i < 4; ++i) d[off + i] = char((ip >> (24 - 8 * i)) & 0xFF); };

    wIP(0, selfIp);                                        // 0  发送者 IP
    w16(8, seq);                                           // 8  seq (控台 ACK 会回显同值)
    if (!broadcast) wIP(28, consoleIp);                    // 28 会话变体: 控台 IP
    if (ctr40) { w32(40, ctr40); w32(44, ctr40); }         // 40/44 控台会话计数器 (30 实证 .98 每包 +1)
    wIP(48, consoleIp);                                    // 48 目标控台 IP
    w32(52, cmd);                                          // 52 递增命令计数器
    if (ackVariant && !broadcast) {
        // repair36 diff 实证 (.98 对 008a 的黄金应答): grp=0201、ts16=0x81、o32=08、o35=06
        d[10] = char(0x02);
        d[16] = char(0x81);
        d[32] = char(0x08);
        d[35] = char(0x06);
    }
    return pkt;
}

QByteArray buildPing(quint32 selfIp, quint16 seq, quint32 cmd40) {
    // 真实 NPU (.98) PingBroadcast 48B 纯头 (live6 t=53.17, 被移出会话后随广播 Presence 重发)
    static const QByteArray kTplPing = QByteArray::fromHex(
        "c0a801620200008000000101883f0024" "000000000000000000000000ffffffff"
        "ff000016a10000004c7905004c790500");
    QByteArray pkt = kTplPing;
    char *d = pkt.data();
    auto w16 = [d](int off, quint16 v) { d[off] = char(v & 0xFF); d[off + 1] = char((v >> 8) & 0xFF); };
    auto w32 = [d](int off, quint32 v) { for (int i = 0; i < 4; ++i) d[off + i] = char((v >> (8 * i)) & 0xFF); };
    auto wIP = [d](int off, quint32 ip) { for (int i = 0; i < 4; ++i) d[off + i] = char((ip >> (24 - 8 * i)) & 0xFF); };
    wIP(0, selfIp);
    w16(8, seq);
    w32(40, cmd40); w32(44, cmd40);
    return pkt;
}

QByteArray buildKeyExchange(quint32 selfIp, const QByteArray &mac6, quint16 seq, quint32 ts,
                            const QByteArray &rand68) {
    // 真实 NPU (.98) 启动配对阶段 0x3F83 136B (link2.pcapng t=145.4/146.4 两包对比实证):
    // 偏移 68 起 68B 为每次变化的随机挑战数, 其余字段固定 (float 20.1159 + "A1" + MAC)
    static const QByteArray kTplKeyX = QByteArray::fromHex(
        "c0a801620200008058000101833f0024" "000000000000000000000000ffffffff"
        "ff000031a10000003c2e01003c2e0100" "0100000000000000bceca04141310000"
        "a0ad9f5dc2ac0000bf1b5f2d5e4666a7" "14b3fa3325be1fcfd94ac47d1d66b822"
        "c4fc88fa2845910daec001f19fdc36c3" "28f231b2cb10a17c7bc5ffb521c3fb17"
        "a382af4a94871354");
    QByteArray pkt = kTplKeyX;
    char *d = pkt.data();
    auto w16 = [d](int off, quint16 v) { d[off] = char(v & 0xFF); d[off + 1] = char((v >> 8) & 0xFF); };
    auto w32 = [d](int off, quint32 v) { for (int i = 0; i < 4; ++i) d[off + i] = char((v >> (8 * i)) & 0xFF); };
    auto wIP = [d](int off, quint32 ip) { for (int i = 0; i < 4; ++i) d[off + i] = char((ip >> (24 - 8 * i)) & 0xFF); };
    wIP(0, selfIp);                                        // 0  发送者 IP
    w16(8, seq);                                           // 8  seq (观测 .98 该包 seq=0x58)
    w32(40, ts); w32(44, ts);                              // 40/44 时基对 (16 处观测恒 0, 保留模板)
    QByteArray mac = mac6.left(6);
    mac.append(QByteArray(6 - mac.size(), '\0'));
    std::memcpy(d + 64, mac.constData(), 6);                // 64 MAC
    QByteArray rnd = rand68.left(64);
    rnd.append(QByteArray(64 - rnd.size(), '\0'));
    std::memcpy(d + 72, rnd.constData(), 64);               // 72 随机挑战数 (64B)
    return pkt;
}

QByteArray buildKeyExchangeSession(quint32 selfIp, const QByteArray &mac6,
                                   const QByteArray &challenge) {
    // 0x0083/0x3F83 挑战应答 136B — bcform.pcapng 绿态实证 (.29 转绿, 对控台 .23 与成员 .98
    // 两类挑战逐字节 diff, t=19/38.89/79.97/99.89): 应答头统一为 NPU 广播身份形态:
    //   o0=自身IP(网络序) o4=02 o6-7=00 80 o10-11=01 01(广播组) o16-19=0(时基零)
    //   o28-31=ffffffff o32-35=ff 00 00 01 o36=a1 o64=自身MAC
    // 其余 (seq/msgType/o20-27/pairId 40·44/o56 目标/72 起 64B nonce) 全部回显挑战包。
    // repair29 实证: 旧写法 (grp=02 01 会话组 / ts=自身时基 / o32=08 00 00 01 / o28=控台IP)
    // 正是文档记载的"自造应答头"死锁形态 → 控台 0081 轮询不止、600s 内 0 次 SESS_ADD。
    QByteArray pkt = challenge;
    char *d = pkt.data();
    d[0] = char((selfIp >> 24) & 0xFF); d[1] = char((selfIp >> 16) & 0xFF);
    d[2] = char((selfIp >> 8) & 0xFF);  d[3] = char(selfIp & 0xFF);
    d[4] = char(0x02); d[5] = 0; d[6] = char(0x00); d[7] = char(0x80);
    d[10] = char(0x01); d[11] = char(0x01);                  // 广播组 (绿样本 01 01)
    std::memset(d + 16, 0, 4);                               // 16 时基恒 0
    std::memset(d + 28, 0xFF, 4);                            // 28 =255.255.255.255
    d[32] = char(0xff); d[33] = 0; d[34] = 0; d[35] = char(0x01);  // 32 源类型 (绿样本 ff 00 00 01)
    std::memset(d + 36, 0, 4);
    d[36] = char(0xa1);                                      // 36 NPU 角色标志
    QByteArray mm = mac6.left(6);
    if (mm.size() < 6) mm.append(QByteArray(6 - mm.size(), '\0'));
    std::memset(d + 64, 0, 8);
    std::memcpy(d + 64, mm.constData(), 6);                  // 64 自身 MAC
    return pkt;
}

QByteArray buildRegistration(quint32 selfIp, quint32 consoleIp, const QString &deviceName,
                             const QString &showName, const QByteArray &mac6,
                             quint16 seq, quint32 ts, quint32 regCount, const QByteArray &key16,
                             bool broadcast, quint32 instanceId, quint32 uptimeSec, quint8 slot) {
    // 真实 NPU (.98) 启动登记 288B (link2.pcapng t=146.9/148.9 两包对比实证):
    // 广播变体 0x3F89 (头28=ffffffff) / 会话变体 0x0089 (头28=控台IP)。
    // 偏移 76 的 16B 密钥 = MD5(配对密码); .98 观测值 d41d8cd98f00b204e9800998ecf8427e
    // 即 MD5("") (未设配对密码)。版本字段 72/120 = 03 04 03 03 (控台显示 3.3.4.3)。
    // 30.pcapng 黄金应答 893f 逐字节 (tx_log21 diff 实证: 旧模板 show名多 1 个 00 填充,
    // 76 起版本/MD5/身份块整体错位 1 字节 → 控台判无效)
    static const QByteArray kTplReg = QByteArray::fromHex(
        "c0a8016202000080f0000101893f0024" "000000000000000000000000ffffffff"
        "ff000001a10000001fea15001fea1500" "c0a8011900166e65772073686f772032"
        "30323630383031000000000003040303" "d41d8cd98f00b204e9800998ecf8427e"
        "0100003800000000c0a8016222000000" "900101ffff0000000000000000000000"  // o96=槽位: 控台 SESS_ADD o96 分配, 必须回显 (见 m_npuSlot)
        "030403031f48485f4e50552836290000" "00000000000000000000000000000000"
        "00000000a0ad9f5dc2ac0000c0a80162" "02000080ffffff00fe80000000000000"
        "a2ad9ffffe5dc2ac0200006202000080" "00000000000000000000000000000000"
        "00000000000000000000000000000000" "00000000b9e40000983a000020000000"
        "6400341c010001006402cf1900000000" "00000000000000000000000000000000"); // o256 u16: golden .98 REG 实证 0x0064=100 (旧模板残留 1000, .98 同场时控台拒收 .29 登记)
    QByteArray pkt = kTplReg;
    char *d = pkt.data();
    auto w16 = [d](int off, quint16 v) { d[off] = char(v & 0xFF); d[off + 1] = char((v >> 8) & 0xFF); };
    auto w32 = [d](int off, quint32 v) { for (int i = 0; i < 4; ++i) d[off + i] = char((v >> (8 * i)) & 0xFF); };
    auto wIP = [d](int off, quint32 ip) { for (int i = 0; i < 4; ++i) d[off + i] = char((ip >> (24 - 8 * i)) & 0xFF); };

    wIP(0, selfIp);                                        // 0  发送者 IP
    w16(8, seq);                                           // 8  seq (观测 .98: 广播变体 0xf0 / 会话变体 0x1b)
    wIP(28, broadcast ? 0xFFFFFFFFu : consoleIp);          // 28 控台 IP / 广播
    d[12] = char(0x89); d[13] = char(broadcast ? 0x3f : 0x00); // 12 mt: 3F89 广播 / 0089 会话
    w32(40, ts); w32(44, ts);                              // 40/44 时基对
    wIP(48, consoleIp);                                    // 48 目标控台 IP (两变体观测均=c0a80119)
    QByteArray show = showName.toUtf8().left(22);
    std::memset(d + 54, 0, 22);                            // 54~75 show名 22B 定长 (17字符+5零)
    std::memcpy(d + 54, show.constData(), size_t(show.size()));
    d[52] = char(0x00); d[53] = char(0x16);               // 52 u16 大端字段长 (观测恒 0x0016)
    QByteArray key = key16.left(16);
    key.append(QByteArray(16 - key.size(), '\0'));
    std::memcpy(d + 80, key.constData(), 16);              // 80 MD5(配对密码)
    wIP(104, selfIp);                                      // 104 selfIp
    d[96] = char(slot);                                    // 96 NPU 槽位 (控台 SESS_ADD o96 分配值回显)
    w32(108, regCount);                                    // 108 登记计数 (每次 +1)
    w16(244, quint16(uptimeSec));                          // 244 运行秒数 +1/s (repair24 .98 实证; 旧 +2/regCount 拟合被证伪)
    if (instanceId) w32(264, instanceId);                  // 264 设备实例 ID: 须与 Presence 200 一致 (repair24 .98 全链路恒定)
    QByteArray name = deviceName.toUtf8().left(31);
    d[132] = char(0x1f);                                   // 132 名称定长字段 31B
    std::memset(d + 133, 0, 31);
    std::memcpy(d + 133, name.constData(), size_t(name.size()));
    QByteArray mac = mac6.left(6);
    mac.append(QByteArray(6 - mac.size(), '\0'));
    std::memcpy(d + 164, mac.constData(), 6);              // 164 MAC
    wIP(172, selfIp);                                      // 172 selfIp
    d[192] = char(quint8(mac[0]) ^ 0x02);                  // 192 EUI-64
    std::memcpy(d + 193, mac.constData() + 1, 2);
    d[195] = char(0xFF); d[196] = char(0xFE);
    std::memcpy(d + 197, mac.constData() + 3, 3);
    d[203] = char(selfIp & 0xFF);                          // 203 selfIp 末字节 (模板残留 .98 的 0x62)
    return pkt;
}

QByteArray buildDataHeartbeat(quint32 selfIp, quint32 consoleIp, quint32 ts, quint32 ctr) {
    // 真实 .98 稳态 48B 纯头 0x0091 → 236.4.0.2 (666.pcapng f=270 t=0.199 逐字节模板):
    // 仅打 selfIp/consoleIp/ts/ctr(40/44 同值帧计数) 补丁
    static const QByteArray kTpl91 = QByteArray::fromHex(
        "c0a80162020000800000020191000024" "000000000000000000000000c0a80119"
        "081e0000a100000000000000ee4c0300");
    QByteArray pkt = kTpl91;
    char *d = pkt.data();
    auto w32 = [d](int off, quint32 v) { for (int i = 0; i < 4; ++i) d[off + i] = char((v >> (8 * i)) & 0xFF); };
    auto wIP = [d](int off, quint32 ip) { for (int i = 0; i < 4; ++i) d[off + i] = char((ip >> (24 - 8 * i)) & 0xFF); };
    wIP(0, selfIp);
    w32(16, ts);
    wIP(28, consoleIp);
    w32(40, ctr); w32(44, ctr);
    return pkt;
}

QByteArray buildDataSync(quint32 selfIp, quint32 consoleIp, quint32 ctr) {
    // 30.pcapng 黄金样本: .98 入会后向 236.4.0.2 发 48B 纯头 0x0090 (~30Hz),
    // 偏移 44 = 伴随计数 (40 恒 0), subType=0x2411, 头32~35=08 08 00 00
    static const QByteArray kTpl90 = QByteArray::fromHex(
        "c0a80162020000800000020190001124" "000000000000000000000000c0a80119"
        "08080000a1000000000000004eea1500");
    QByteArray pkt = kTpl90;
    char *d = pkt.data();
    auto w32 = [d](int off, quint32 v) { for (int i = 0; i < 4; ++i) d[off + i] = char((v >> (8 * i)) & 0xFF); };
    auto wIP = [d](int off, quint32 ip) { for (int i = 0; i < 4; ++i) d[off + i] = char((ip >> (24 - 8 * i)) & 0xFF); };
    wIP(0, selfIp);
    wIP(28, consoleIp);
    w32(44, ctr);
    return pkt;
}

QByteArray buildDataHeartbeat93(quint32 selfIp, quint32 consoleIp, quint32 ctr24, quint32 ctr40) {
    // golden98.pcapng .98 绿态 77B 0x0093 → 236.4.0.2 逐字节模板 (10 样本对比):
    // 动态字段仅 24~27 计数 (每包 +2)、40/44 会话计数 (每包 +3); seq 恒 0x1d, ts 恒 1,
    // 35 为倒计时 (1b→01 回卷 37, 语义未明, 保持模板值), 76 状态字节 (02→03, 保持 03)
    static const QByteArray kTpl93 = QByteArray::fromHex(
        "c0a80162020000801d00020193000124" "0100000000000000c1040000c0a80117"
        "0800001ba10000008679000086790000" "00000040000000000000000000000000"
        "00000000000000000000000003");
    QByteArray pkt = kTpl93;
    char *d = pkt.data();
    auto w32 = [d](int off, quint32 v) { for (int i = 0; i < 4; ++i) d[off + i] = char((v >> (8 * i)) & 0xFF); };
    auto wIP = [d](int off, quint32 ip) { for (int i = 0; i < 4; ++i) d[off + i] = char((ip >> (24 - 8 * i)) & 0xFF); };
    wIP(0, selfIp);
    w32(24, ctr24);
    wIP(28, consoleIp);
    w32(40, ctr40); w32(44, ctr40);
    return pkt;
}

QByteArray buildKeySync4098(quint32 selfIp, quint32 consoleIp, quint32 ctr16, quint32 ctr24,
                            quint32 ctr40, int variant) {
    // golden98 .98 绿态 0x4098 → 236.4.0.2:29999 1/s 三包逐字节模板 (13:41:05/06/07, 314/309/309B):
    // 48B 头 (o8=body 长度非 seq, o16 +1/s, o24 +2/s, o28=控台IP, o40/44 同值 +30/s) +
    // body = 12B 固定前缀 `7801 6366616666636060 e006` (控台 .23 同型包完全相同) + 249~254B 高熵密文。
    // 密文跨包存在重复片段 (keystream 复用特征), 语义未知 → 轮换重放 .98 原始抓包 body,
    // 仅打头部身份/计数补丁。.88 不发该包也转绿 → 控台不校验; 发送目的 = 观测 .98 是否做 NPU↔NPU 核验。
    static const QByteArray kTplA = QByteArray::fromHex(
        "c0a80162020000800a01020198400024" "04000000000000000f020000c0a80117" "08080101a10000005b2b00005b2b0000" "78016366616666636060e006e2e2a941"
        "d5c2076e39f233181a59282924d92a81" "687d3ba014183002493e289b6182b93d" "7f5048bc4b6a727e4aaa8b6f044c1c4a" "3bd41741e47d23fc4b4b0a4a4bd0e5a7"
        "02e5c313334bdcf28bbc532b8bd1a419" "1c4e1483f57b2416a5942716a5ba96a5" "a228f9f3ee1c44bf91298a388cf3e63d" "501ee83eaffca4c2d2540ce319d67c84"
        "c8bba6a5a5269760ca977d82c8079726" "e5261697a416c10c86d2eb3e43e4fdf2" "8b7213739c3312f3f25054e87c81c807" "14a59665a6968314a0c87bc99f07bb2f"
        "342fb32cb5a818c385334a21f2c09075" "cd0305318a6e0686575079b0cda9399e" "7969f9282a74ca21fadd125380c63be6" "a5f8204c0000ff7263b3");
    static const QByteArray kTplB = QByteArray::fromHex(
        "c0a80162020000800501020198400024" "050000000000000011020000c0a80117" "08080101a1000000792b0000792b0000" "78016366616666636060e006e2e2a993"
        "aa850fdc72e4673034b2505248b25502" "d1fa764029306004927c5036c3d9407b" "fea0907897d4e4fc945417df08983894" "6e302b84c8fb46f89796149496a0c933"
        "7802e5c313334bdcf28bbc532b8bd1a5" "192a8ac0fa3d128b52ca138b525dcb52" "5194ac89bb0ad16f648a220ee36c8b07" "ca03dde7959f54589a8a69fcde0488bc"
        "6b5a5a6a7209a6bc6e22443eb8342937" "b1b824b508663094964d82c8fbe517e5" "26e6386724e6e5a1a84880ca0714a596" "65a6968314a0c8736440f487e66596a5"
        "161563b830b505220f0c59d73c5010a3" "e8666098019507db9c9ae39997968fa2" "c2a315a2df2d310568bc635e8a0fc204" "004d705eae");
    static const QByteArray kTplC = QByteArray::fromHex(
        "c0a80162020000800501020198400024" "060000000000000013020000c0a80117" "08080101a1000000972b0000972b0000" "78016366616666636060e006e2941312"
        "35c2076e39f233181a59282924d92a81" "687d3ba014183002493e289b61938b3d" "7f5048bc4b6a727e4aaa8b6f044c1c46" "076542e47d23fc4b4b0a4a4b60e230ba"
        "02281f9e9859e2965fe49d5a590c1386" "d387b2c1fa3d128b52ca138b525dcb52" "e1522086c5bb7310fd46a628e230cea1" "f74079a0fbbcf2930a4b53318deffa08"
        "91774d4b4b4d2ec1944ffa04910f2e4d" "ca4d2c2e492d82190ca575be40e4fdf2" "8b7213739c3312f3f250544c81ca0714" "a59665a6968314a0c8af80ca87e66596"
        "a5161563b8d040ee3c2cfc5cf340418c" "a29b81a1032a0fb63935c7332f2d1f45" "c53979887eb7c414a0f18e79293e0813" "0023f4616a");
    QByteArray pkt = (variant % 3 == 0) ? kTplA : (variant % 3 == 1) ? kTplB : kTplC;
    char *d = pkt.data();
    auto w32 = [d](int off, quint32 v) { for (int i = 0; i < 4; ++i) d[off + i] = char((v >> (8 * i)) & 0xFF); };
    auto wIP = [d](int off, quint32 ip) { for (int i = 0; i < 4; ++i) d[off + i] = char((ip >> (24 - 8 * i)) & 0xFF); };
    wIP(0, selfIp);                                        // 0  自身 IP (网络序)
    w32(16, ctr16);                                        // 16 秒计数 (+1/s, golden .98 04→05→06)
    w32(24, ctr24);                                        // 24 伴随计数 (+2/s, 527→529→531)
    wIP(28, consoleIp);                                    // 28 控台 IP
    w32(40, ctr40); w32(44, ctr40);                        // 40/44 数据 ctr 空间 (+30/s)
    return pkt;
}

QByteArray buildDmxData(quint32 selfIp, quint32 consoleIp, quint32 ts, quint32 ctr,
                        quint8 universe, const QByteArray &channels) {
    // 0x0092 DMX 数据 (666.pcapng .98 f=1 + manet2_capture.bin 控台包 双向实证):
    //   48B 头 + 12B 前导 (包52=u16 观测计数, 包55=universe 序号) + TLV 块 [u16 L][01][FF][数据]
    // 数据段与控台线上格式一致: 每 16 通道一组 [0xFF 状态][16 值], 与 extractDmx 互逆;
    // 组地址 = 236.4.0.(4+universe/2)
    QByteArray data;
    data.reserve(((channels.size() + 15) / 16) * 17);
    for (int off = 0; off < channels.size(); off += 16) {
        data.append(char(0xFF));
        for (int i = 0; i < 16; ++i)
            data.append(off + i < channels.size() ? channels.at(off + i) : '\0');
    }
    const int L = data.size() + 2;
    QByteArray pkt(60 + 4 + data.size(), '\0');
    char *d = pkt.data();
    auto w16 = [d](int off, quint16 v) { d[off] = char(v & 0xFF); d[off + 1] = char((v >> 8) & 0xFF); };
    auto w32 = [d](int off, quint32 v) { for (int i = 0; i < 4; ++i) d[off + i] = char((v >> (8 * i)) & 0xFF); };
    auto wIP = [d](int off, quint32 ip) { for (int i = 0; i < 4; ++i) d[off + i] = char((ip >> (24 - 8 * i)) & 0xFF); };
    wIP(0, selfIp);                                        // 0  senderIp
    d[4] = char(MaNet2::ROLE_NPU);                         // 4  role=02
    d[7] = char(0x80);                                     // 6  flags=0x8000
    w16(10, 0x0102);                                       // 10 group
    w16(12, MaNet2::DmxData);                              // 12 msgType=0x0092
    d[15] = char(0x24);                                    // 14 subType=0x2400
    w32(16, ts);                                           // 16 时基
    wIP(28, consoleIp);                                    // 28 控台 IP
    w16(32, quint16(12 + 4 + data.size()));                // 32 bodyLen (=前导12+块总长)
    w32(40, ctr); w32(44, ctr);                            // 40/44 帧计数
    d[52] = char(0x07);                                    // 52 前导: 观测常量 07
    d[55] = char(universe);                                // 55 前导 b7 = universe 序号
    w16(60, quint16(L));                                   // 60 块长 L = 数据+2
    d[62] = char(0x01); d[63] = char(0xFF);                // 62 type=01 sub=FF
    std::memcpy(d + 64, data.constData(), size_t(data.size()));
    return pkt;
}

} // namespace MaNet2

// ============================ 源实现 ============================

MaNet2Source::MaNet2Source(QObject *parent)
    : IProtocolSource(parent)
    , m_pairKey16(QCryptographicHash::hash(QByteArray(), QCryptographicHash::Md5)) {
}

void MaNet2Source::setPairingPassword(const QString &password) {
    m_pairKey16 = QCryptographicHash::hash(password.toUtf8(), QCryptographicHash::Md5);
}

MaNet2Source::~MaNet2Source() {
    stop();
}

void MaNet2Source::joinGroups(QUdpSocket *sock, const QStringList &groups) {
    // 本机 IP -> 网卡 (Qt5: joinMulticastGroup 需 QNetworkInterface)
    QNetworkInterface ni;
    if (m_localIp) {
        const auto ifaces = QNetworkInterface::allInterfaces();
        for (const QNetworkInterface &c : ifaces) {
            const auto addrs = c.addressEntries();
            for (const QNetworkAddressEntry &ae : addrs) {
                if (ae.ip().protocol() == QAbstractSocket::IPv4Protocol
                    && ae.ip().toIPv4Address() == m_localIp) { ni = c; break; }
            }
            if (ni.isValid()) break;
        }
    }
    if (ni.isValid()) sock->setMulticastInterface(ni);
    for (const QString &g : groups) {
        const bool ok = ni.isValid()
            ? sock->joinMulticastGroup(QHostAddress(g), ni)
            : sock->joinMulticastGroup(QHostAddress(g));
        if (!ok) {
            LOG_ERROR(QString("[MaNet2] 加入组播组 %1 失败 (网卡 %2): %3")
                .arg(g).arg(ni.isValid() ? ni.name() : QStringLiteral("默认")).arg(sock->errorString()));
            emit packetLogged(QString("ERR joinMulticastGroup %1: %2").arg(g).arg(sock->errorString()));
        }
    }
}

bool MaNet2Source::start(const ConnectionParams &params) {
    if (m_running) return false;

    m_filterUniverses = params.filterUniverses;
    m_filterEnabled = !params.filterUniverses.isEmpty();
    const QString bindAddr = params.localBindAddress.isEmpty() ? "0.0.0.0" : params.localBindAddress;

    // 本机 IP: 绑定地址非 0.0.0.0 时直接采用, 否则取第一个非回环 IPv4
    if (bindAddr != "0.0.0.0") {
        m_localIp = QHostAddress(bindAddr).toIPv4Address();
    } else {
        m_localIp = 0;
        const auto ifaces = QNetworkInterface::allInterfaces();
        for (const QNetworkInterface &ni : ifaces) {
            if (ni.flags().testFlag(QNetworkInterface::IsLoopBack)) continue;
            if (!ni.flags().testFlag(QNetworkInterface::CanMulticast)) continue;
            const auto addrs = ni.addressEntries();
            for (const QNetworkAddressEntry &ae : addrs) {
                if (ae.ip().protocol() == QAbstractSocket::IPv4Protocol) {
                    m_localIp = ae.ip().toIPv4Address();
                    break;
                }
            }
            if (m_localIp) break;
        }
    }

    // 数据通道计数器起点随机化: 模板取自真实 .98 抓包, 若沿用其起始值,
    // 0x0091/92/93 会重放 .98 的计数器空间, 控台可能视为 .98 数据流分身
    m_dataCtr   = QRandomGenerator::global()->bounded(0x10000u, 0x80000u);
    m_hb93Ctr24 = QRandomGenerator::global()->bounded(0x100u, 0x8000u);
    m_hb93Ctr40 = QRandomGenerator::global()->bounded(0x1000u, 0x8000u);
    // 本机 MAC (取与 m_localIp 同网卡的); setMacAddress 覆盖时跳过
    if (!m_macOverride) m_mac6 = QByteArray(6, '\0');
    if (!m_macOverride) {
        const auto ifaces = QNetworkInterface::allInterfaces();
        for (const QNetworkInterface &ni : ifaces) {
            const auto addrs = ni.addressEntries();
            for (const QNetworkAddressEntry &ae : addrs) {
                if (ae.ip().toIPv4Address() == m_localIp && m_localIp) {
                    QByteArray hw = ni.hardwareAddress().remove(':').toLatin1();
                    if (hw.size() >= 12) {
                        for (int i = 0; i < 6; ++i)
                            m_mac6[i] = char(hw.mid(i * 2, 2).toInt(nullptr, 16));
                    }
                }
            }
        }
    }

    // MA-Net2 端口为协议固定值 (抓包实证), 不使用 params.localPort
    const quint16 sessPort = MaNet2::SESSION_PORT;

    m_sessionSock = new QUdpSocket(this);
    m_dataSock = new QUdpSocket(this);
    connect(m_sessionSock, &QUdpSocket::readyRead, this, &MaNet2Source::onSessionReadyRead);
    connect(m_dataSock, &QUdpSocket::readyRead, this, &MaNet2Source::onDataReadyRead);

    if (!m_sessionSock->bind(QHostAddress(bindAddr), sessPort,
                             QUdpSocket::ShareAddress | QUdpSocket::ReuseAddressHint)) {
        LOG_ERROR(QString("[MaNet2] 会话端口绑定失败 %1:%2 - %3")
            .arg(bindAddr).arg(sessPort).arg(m_sessionSock->errorString()));
        stop();
        return false;
    }
    if (!m_dataSock->bind(QHostAddress(bindAddr), MaNet2::DATA_PORT,
                          QUdpSocket::ShareAddress | QUdpSocket::ReuseAddressHint)) {
        LOG_ERROR(QString("[MaNet2] 数据端口绑定失败 %1:%2 - %3")
            .arg(bindAddr).arg(MaNet2::DATA_PORT).arg(m_dataSock->errorString()));
        stop();
        return false;
    }

    joinGroups(m_sessionSock, { MaNet2::SESSION_GROUP });
    QStringList dataGroups;
    for (int i = 0; i < MaNet2::DATA_GROUP_COUNT; ++i)
        dataGroups << QString("236.4.0.%1").arg(4 + i);
    joinGroups(m_dataSock, dataGroups);

    m_running = true;
    m_state = State::Idle;
    m_memberConfirmed = false;
    m_pairInfoSeen = false;
    m_seq = 1;
    m_cmd = 0x02;   // baseline 实证: 会话命令计数器从 0x02 起 (控台 SESS_ADD o108 从 01 起,
                    // .98 应答 = 计数+1; 旧值 0x16 是污染环境遗留, 控台判无效)
    m_cmd40 = 0x0005794c;
    m_instanceId = QRandomGenerator::global()->generate();   // 设备实例 ID: 每次"开机"随机, 本次运行全链路恒定
    m_regCount = 1;
    m_pairRounds = 0;
    m_consoleIp = m_consoleHintIp;   // UI 指定目标控台时启动即用 (0 = 等首包自学)
    m_consoleAddr = m_consoleHintIp ? QHostAddress(m_consoleHintIp) : QHostAddress();
    m_showName.clear();
    m_universesSeen.clear();
    m_sessionPackets = m_dataPackets = m_heartbeats = m_frames = 0;
    m_clock.start();

    if (m_announceOn) {
        sendAnnounce();
        if (!m_announceTimer) {
            m_announceTimer = new QTimer(this);
            connect(m_announceTimer, &QTimer::timeout, this, &MaNet2Source::sendAnnounce);
        }
        m_announceTimer->start(1000);
        if (!m_hb93Timer) {   // 0x0093 数据通道心跳 100ms (golden98 .98 绿态节奏), 槽内自判入会状态
            m_hb93Timer = new QTimer(this);
            connect(m_hb93Timer, &QTimer::timeout, this, &MaNet2Source::sendDataHeartbeat93);
        }
        m_hb93Timer->start(100);
        // 0x4098 发送器【已禁用】(实验闭环): .88 重放 .98 密文导致 .98 进入 "Sending secure init
        // (incomplete)" 风暴并停发自身 0x4098, 杀 .88 后 ~40s 自愈 → 该包密文含设备+会话密钥材料,
        // 不可伪造/重放; 控台不校验设备 0x4098 (.88 不发也绿)。buildKeySync4098 与单测保留供离线分析。
        // if (!m_ks4098Timer) { m_ks4098Timer = new QTimer(this);
        //     connect(m_ks4098Timer, &QTimer::timeout, this, &MaNet2Source::sendKeySync4098); }
        // m_ks4098Timer->start(1000);
    }

    LOG_INFO(QString("[MaNet2] 已启动: %1 组播 %2:%3 + %4~%5:%6 (本机IP %7, 登记=%8)")
        .arg(bindAddr, MaNet2::SESSION_GROUP).arg(sessPort)
        .arg(MaNet2::DATA_GROUP_BASE).arg(QString("236.4.0.%1").arg(3 + MaNet2::DATA_GROUP_COUNT))
        .arg(MaNet2::DATA_PORT).arg(ipStr(m_localIp))
        .arg(m_announceOn ? tr("开") : tr("关")));
    emit statusChanged(QString("MA-Net2 监听 %1:%2 / 236.4.0.4~7:%3")
        .arg(bindAddr).arg(sessPort).arg(MaNet2::DATA_PORT));
    return true;
}

void MaNet2Source::stop() {
    if (!m_running) return;
    m_running = false;
    if (m_announceTimer) m_announceTimer->stop();
    if (m_hb93Timer) m_hb93Timer->stop();
    if (m_ks4098Timer) m_ks4098Timer->stop();
    if (m_sessionSock) { m_sessionSock->close(); delete m_sessionSock; m_sessionSock = nullptr; }
    if (m_dataSock)    { m_dataSock->close();    delete m_dataSock;    m_dataSock = nullptr; }
    m_state = State::Idle;
    LOG_INFO(QString("[MaNet2] 已停止 (会话包=%1 数据包=%2 心跳=%3 DMX帧=%4)")
        .arg(m_sessionPackets).arg(m_dataPackets).arg(m_heartbeats).arg(m_frames));
    emit statusChanged("MA-Net2 stopped");
}

bool MaNet2Source::isRunning() const { return m_running; }

void MaNet2Source::setFilterUniverses(const QList<quint16> &universes) {
    m_filterUniverses = universes;
    m_filterEnabled = !universes.isEmpty();
}

quint64 MaNet2Source::framesReceived() const { return m_frames; }

QList<quint16> MaNet2Source::subscribedUniverses() const {
    QList<quint16> list = m_universesSeen.values();
    std::sort(list.begin(), list.end());
    return list;
}

QString MaNet2Source::stateName() const {
    switch (m_state) {
        case State::Idle:        return QString::fromUtf8("未连接");
        case State::ConsoleSeen: return QString::fromUtf8("已发现控台");
        case State::InSession:   return QString::fromUtf8("已入 Session");
        case State::Receiving:   return QString::fromUtf8("数据接收中");
    }
    return QString::fromUtf8("未连接");
}

void MaNet2Source::setAnnounceEnabled(bool on) {
    m_announceOn = on;
    if (!m_running) return;
    if (on) {
        sendAnnounce();
        if (!m_announceTimer) {
            m_announceTimer = new QTimer(this);
            connect(m_announceTimer, &QTimer::timeout, this, &MaNet2Source::sendAnnounce);
        }
        m_announceTimer->start(1000);
    } else if (m_announceTimer) {
        m_announceTimer->stop();
    }
}

// 周期宣告 (20.pcapng 实证, 推翻旧"配对爆发"方案):
// 未添加的真实 NPU (.98) 稳态 = 每秒仅 1 条 Presence_BC (0x3F80), 无单播 Presence/
// 0x3F83/REG/JOIN/数据通道; 控台对其无 MT81 NACK。添加握手由控台点 Add 后主动
// 0x0083 挑战 + 成员 .98 0x3F83 核验驱动, 设备只需应答 (见 KeyExchangeAck 处理)。
// 旧实现每秒爆发 0x3F83(pairId=自身ts)+REG+JOIN → 控台每秒 MT81 NACK (15/18 实证), 疑为红色根因。
void MaNet2Source::sendAnnounce() {
    if (!m_sessionSock) return;
    const quint32 ts = quint32(m_clock.isValid() ? m_clock.elapsed() : 0);
    const bool paired = m_pairInfoSeen;
    // 偏移 8 真实设备恒为该类型体长 (Presence=0xb0), 非递增 seq
    // repair27 实证: .98 灰态同时发 0080(会话)+3f80(广播) 且 o10 配对位=01;
    // .29 收 008a 后即发 o10=02 → 控台判"冒充成员" → 0081 轮询永不停止。
    // 接受信号(02 的时机)未知, 恒发 01 先脱离轮询循环。
    const bool pairedNow = false;
    // bcform 绿态终局实证 (测试9): .29 全程 0080(会话)x150 + 3f80(广播)=0 —
    // 收到 008a PairingInfo (配对完成) 后 Presence 由广播变体切为会话变体;
    // 持续广播 → 控台判"未入会设备" → 0086 移出 + 重加循环, PATCH 永不完成 → 灰.
    if (paired) {
        QByteArray pr = MaNet2::buildPresence(m_localIp, m_deviceName, m_mac6, 0x00b0, ts,
                                              false, m_consoleIp, nextCtr(),
                                              pairedNow, m_instanceId, uptimeSec());
        m_sessionSock->writeDatagram(pr, QHostAddress(MaNet2::SESSION_GROUP), MaNet2::SESSION_PORT);
        emit packetLogged(QString("TX PRESENCE(sess 0x0080) %1 -> %2:%3 len=%4")
            .arg(m_deviceName).arg(MaNet2::SESSION_GROUP).arg(MaNet2::SESSION_PORT).arg(pr.size()));
    } else {
        QByteArray bc = MaNet2::buildPresence(m_localIp, m_deviceName, m_mac6, 0x00b0, ts,
                                              true, 0, nextCtr(),
                                              pairedNow, m_instanceId, uptimeSec());
        m_sessionSock->writeDatagram(bc, QHostAddress(MaNet2::SESSION_GROUP), MaNet2::SESSION_PORT);
        emit packetLogged(QString("TX PRESENCE_BC %1 -> %2:%3 len=%4")
            .arg(m_deviceName).arg(MaNet2::SESSION_GROUP).arg(MaNet2::SESSION_PORT).arg(bc.size()));
    }
    // 数据通道周期发布仅配对完成后执行 (bcform 绿态 .29 0090/0091/0093 持续发布;
    // 20 实证未添加时无任何数据报文):
    // 0x0090 同步 + 0x0091 心跳 → 236.4.0.2 + 0x0092 静态 DMX → 236.4.0.4~7
    // live90 实证: 每秒 0x3F83 触发控台每秒 0x0081 NACK (p60 对 .23 同款), 且 link2 中
    // .98 健康稳态 180s 仅 2 条 833f (1s 突发) → 周期 833f 是错误方向, 已撤销。
    if (paired)
        publishDataChannel(ts);
}

void MaNet2Source::publishDataChannel(quint32 ts) {
    if (!m_dataSock) return;
    QByteArray ds = MaNet2::buildDataSync(m_localIp, m_consoleIp, m_dataCtr);
    m_dataSock->writeDatagram(ds, QHostAddress(QStringLiteral("236.4.0.2")), MaNet2::DATA_PORT);
    QByteArray hb = MaNet2::buildDataHeartbeat(m_localIp, m_consoleIp, ts, m_dataCtr);
    m_dataSock->writeDatagram(hb, QHostAddress(QStringLiteral("236.4.0.2")), MaNet2::DATA_PORT);
    static const QByteArray kStatic(512, '\0');
    for (int u = 0; u < 2; ++u) {
        const quint8 uni = quint8(m_universeBase + u);
        QByteArray dm = MaNet2::buildDmxData(m_localIp, m_consoleIp, ts, m_dataCtr, uni, kStatic);
        const quint32 base = QHostAddress(QString(MaNet2::DATA_GROUP_BASE)).toIPv4Address();
        m_dataSock->writeDatagram(dm, QHostAddress(base + quint32(u / 2)), MaNet2::DATA_PORT);
        ++m_dataCtr;
    }
    emit packetLogged(QString("TX DATA 0x0091 hb + 0x0092 x2 (uni %1~%2) ctr=0x%3")
        .arg(m_universeBase).arg(m_universeBase + 1).arg(m_dataCtr, 0, 16));
}

void MaNet2Source::sendDataHeartbeat93() {
    // golden98 实证: .98 绿态每 ~100ms 向 236.4.0.2 发一条 77B 0x0093;
    // bcform 绿态 .29 同样持续发 0093 → 门控改为"已配对"(收到 008a), 不依赖 SESS_ADD
    if (!m_dataSock) return;
    if (!m_pairInfoSeen) return;
    QByteArray hb = MaNet2::buildDataHeartbeat93(m_localIp, m_consoleIp, m_hb93Ctr24, m_hb93Ctr40);
    m_dataSock->writeDatagram(hb, QHostAddress(QStringLiteral("236.4.0.2")), MaNet2::DATA_PORT);
    m_hb93Ctr24 += 2;
    m_hb93Ctr40 += 3;
    ++m_heartbeats;
}

void MaNet2Source::sendKeySync4098() {
    // golden98: .98 绿态 1/s 向 236.4.0.2 发 0x4098 (控台同型 1/s, .98 在控台首发 27s 后跟发 → 疑密钥同步握手);
    // .88 不发也绿 → 控台不校验该包。本发送为观测 .98 是否对同组其他 NPU 的 0x4098 做核验 (NPU↔NPU 验证假设)
    if (!m_dataSock) return;
    if (!m_pairInfoSeen) return;
    QByteArray ks = MaNet2::buildKeySync4098(m_localIp, m_consoleIp, m_ksCtr16, m_ksCtr24,
                                             m_ksCtr40, m_ksVariant);
    m_dataSock->writeDatagram(ks, QHostAddress(QStringLiteral("236.4.0.2")), MaNet2::DATA_PORT);
    ++m_ksCtr16; m_ksCtr24 += 2; m_ksCtr40 += 30; ++m_ksVariant;
    emit packetLogged(QString("TX KEY_SYNC 0x4098 len=%1 v=%2 ctr=0x%3")
        .arg(ks.size()).arg(m_ksVariant % 3).arg(m_ksCtr40, 0, 16));
}

void MaNet2Source::onSessionReadyRead() {
    while (m_sessionSock && m_sessionSock->hasPendingDatagrams()) {
        QNetworkDatagram dg = m_sessionSock->receiveDatagram();
        handleSessionPacket(dg.data(), dg.senderAddress(), dg.senderPort());
    }
}

void MaNet2Source::onDataReadyRead() {
    while (m_dataSock && m_dataSock->hasPendingDatagrams()) {
        QNetworkDatagram dg = m_dataSock->receiveDatagram();
        handleDataPacket(dg.data(), dg.destinationAddress());
    }
}

void MaNet2Source::handleSessionPacket(const QByteArray &pkt, const QHostAddress &peer, quint16 peerPort) {
    ++m_sessionPackets;
    MaNet2::Header h;
    if (!MaNet2::parseHeader(pkt, h)) return;
    if (h.senderIp == m_localIp && m_localIp) return;   // 自己发的 Presence/Join 组播回环: 忽略

    if (h.role == MaNet2::ROLE_CONSOLE) {
        // 学习控台会话计数器 (包 40/44, ~30/s): .98 所有会话应答包 40/44 均回该空间计数,
        // 30.pcapng 实证控台 1436174→1436236 与 .98 应答 1436190→1436252 同步递增。
        if (pkt.size() >= 48) {
            const quint32 c = rdU32(pkt.constData() + 40);
            if (c > m_consoleCtr) m_consoleCtr = c;
            // repair36/37 实证: 008C(104B) o96 = 会话累计登记计数 (大端! .98 REG o108=0x6c
            // = 108 = 0x6c, 与 008C 同步; 小端读 0x38000000 是误读)。
            // .29 从 1 起 → 控台判注册落后, SESS_ADD 10/s 重试不止。
            if (h.msgType == MaNet2::SessionInfo && pkt.size() >= 100) {
                const quint32 rc = (quint32(quint8(pkt.at(96))) << 24)
                                 | (quint32(quint8(pkt.at(97))) << 16)
                                 | (quint32(quint8(pkt.at(98))) << 8)
                                 |  quint32(quint8(pkt.at(99)));
                if (rc > 0 && rc < 0x80000000u)
                    m_regCount = rc + 1;   // 控台期望下一登记计数 rc+1 (19:12 实证: 发 rc 被拒、轮询不止)
            }
        }
        const quint32 seenIp = h.senderIp ? h.senderIp : peer.toIPv4Address();
        if (m_consoleIp != seenIp) {
            if (m_consoleIp)
                LOG_INFO(QString("[MaNet2] 控台切换: %1 -> %2").arg(ipStr(m_consoleIp), ipStr(seenIp)));
            m_consoleIp = seenIp;
            m_consoleAddr = peer;
        }
        if (m_state == State::Idle) {
            LOG_INFO(QString("[MaNet2] 发现控台: %1:%2").arg(ipStr(m_consoleIp)).arg(peerPort));
            m_state = State::ConsoleSeen;
            emit statusChanged(QString("MA-Net2 状态: %1 (控台 %2)").arg(stateName(), ipStr(m_consoleIp)));
        }
    }

    QString extra;
    switch (h.msgType) {
    case MaNet2::SessionInfo: {
        ++m_heartbeats;
        QString show;
        if (MaNet2::parseSessionInfo(pkt, show) && show != m_showName) {
            m_showName = show;
            emit statusChanged(QString("MA-Net2 Session: %1").arg(show));
        }
        break;
    }
    case MaNet2::Presence:
    case MaNet2::PresenceBroadcast: {
        QString dev;
        if (MaNet2::parsePresenceName(pkt, dev)) extra = QString(" dev=%1").arg(dev);
        // 学习控台 MAC (偏移 100), 供 0x0083 挑战应答作目标
        if (h.role == MaNet2::ROLE_CONSOLE && pkt.size() >= 106)
            m_consoleMac6 = pkt.mid(100, 6);
        break;
    }
    case MaNet2::KeyExchangeAck:
    case MaNet2::KeyExchange: {
        // 配对挑战 136B, 两种来源 (15/18.pcapng 实证):
        //  a) 控台 0x0083: 用户点 Add 后挑战新设备, o56=被挑战设备 MAC, o64=控台 MAC;
        //  b) 成员 NPU 0x3F83: 控台挑战后 ~0.5s 对同一新设备做成员核验 (15 t=9.847,
        //     18 t=2.042 .98→o56=74d4dd3c2895), 18 实证控台应答已字节级正确但仍无
        //     SESS_ADD → 疑因该核验未应答。
        // pairId=会话计数器空间 (30/s, 非设备 ts)。应答 (chal2 .98 黄金样本):
        // 会话通道 0x0083, 同 pairId、o56 回显、o64=自身 MAC、72 起完整 64B 随机。
        // 本机自发的 0x3F83 o56=控台MAC, 不会命中此门控。
        // repair12 曾疑"成员回显=自背书"; 但 repair20 实证 .98 每 ~80s 对本机独立发
        // 成员核验 0x0083 (role=02, o56=本机MAC), 我方从不应答 → 疑为控台持续视 .29 可疑的源头。
        // repair21: 放宽为"非本机自发 + o56=本机MAC"即应答 (排除自发回显),
        // 成员核验仅回显, 不动 m_pairPending (加入会话流程标志只由控台挑战驱动)。
        if (pkt.size() >= 136 && m_sessionSock && h.senderIp != m_localIp
            && pkt.mid(56, 6) == m_mac6) {
            const quint32 pairId = rdU32(pkt.constData() + 40);
            if (pairId != m_lastPairId) {
                m_lastPairId = pairId;
                // bcform 绿态实证: 回显挑战包, 应答头统一 NPU 广播身份形态
                QByteArray reply = MaNet2::buildKeyExchangeSession(m_localIp, m_mac6, pkt);
                m_sessionSock->writeDatagram(reply, QHostAddress(MaNet2::SESSION_GROUP), MaNet2::SESSION_PORT);
                LOG_INFO(QString("[MaNet2] 配对挑战应答: 0x0083 pairId=0x%1 (o56=本机MAC from=%2 role=%3)")
                    .arg(pairId, 0, 16).arg(ipStr(h.senderIp)).arg(h.role));
                emit packetLogged(QString("TX KEYEX_REPLY (0x0083 echo) pairId=0x%1 src=%2 role=%3")
                    .arg(pairId, 0, 16).arg(ipStr(h.senderIp)).arg(h.role));
                if (h.role == MaNet2::ROLE_CONSOLE) {
                    m_pairRounds = 0;
                    m_pairPending = true;   // 控台挑战已过, 等首个 SESS_ADD(target=本机) 用广播变体应答
                    m_patchReceived = false;   // 新一轮入会窗口开始
                }
            }
        }
        break;
    }
    case MaNet2::JoinDevice: {
        // 控台配对命令 (live6 t=68.89): 偏移48=目标设备IP, 52=cmd(0x02=ACK, 0x04/0x05=配对命令)
        // golden98 定论 (13:41:01-09): 控台 0x0082 (o48=.98, cmd=0→1 递增) 触发 .98 回自己的
        // 0x0082 会话变体 (o48=控台IP, seq=0x000c, grp=0101, cmd=控台cmd+2 连续 02→07)。
        // repair21 的"完全静默"系误判: .29 死循环的根因是回声与控台同 cmd (双回声),
        // 而非应答本身。17:49/17:50 .88 红态实证: 控台 0x0081+0x0082 各 2.3/s 轮询,
        // 设备只答 REG 不回 JOIN → 控台永不发 SESS_ADD/008a, 配对状态机卡死。
        // 应答规则: 仅 role=控台 + target=本机 + cmd 为新值 (重发去重) 时回一条。
        if (pkt.size() >= 56) {
            const quint32 target = rdIP(pkt.constData() + 48);
            const quint32 cmd = rdU32(pkt.constData() + 52);
            emit packetLogged(QString("JOIN target=%1 cmd=0x%2 from=%3")
                .arg(ipStr(target)).arg(cmd, 0, 16).arg(ipStr(h.senderIp)));
            if (h.role == MaNet2::ROLE_CONSOLE && target == m_localIp && m_sessionSock
                && cmd != m_lastJoinCmd && cmd >= 1 && cmd < 0x80000000u) {
                m_lastJoinCmd = cmd;
                const quint32 ackCmd = cmd + 2;   // golden: 控台cmd=0→.98答02 (01为控台自身应答槽位)
                if (ackCmd >= m_cmd) m_cmd = ackCmd + 1;
                QByteArray j = MaNet2::buildJoin(m_localIp, m_consoleIp, 0x000c, ackCmd,
                                                 false, nextCtr(), false);
                m_sessionSock->writeDatagram(j, QHostAddress(MaNet2::SESSION_GROUP), MaNet2::SESSION_PORT);
                LOG_INFO(QString("[MaNet2] 控台 Join 命令应答: 0x0082 cmd=0x%1 (echo=0x%2)")
                    .arg(ackCmd, 0, 16).arg(cmd, 0, 16));
                emit packetLogged(QString("TX JOIN_CMD_REPLY (0x0082) cmd=0x%1 echo=0x%2")
                    .arg(ackCmd, 0, 16).arg(cmd, 0, 16));
            }
        }
        break;
    }
    case MaNet2::DeviceQuery: {
        // 0x0081 控台轮询可疑设备 (56B, o48=目标IP): p60→.23 / live90-91→.28 每秒 1 条,
        // 撤销 833f 后仍在 → 非 NACK 而是索要登记; .98 健康态从不受询。
        // 应答假设: 会话变体 REG 0x0089 (设备完整身份+密钥MD5)。
        if (h.role == MaNet2::ROLE_CONSOLE && pkt.size() >= 56 && m_sessionSock &&
            rdIP(pkt.constData() + 48) == m_localIp) {
            QByteArray rg = MaNet2::buildRegistration(m_localIp, m_consoleIp, m_deviceName,
                m_showName, m_mac6, 0x00f0, nextCtr(), m_regCount++, m_pairKey16, false,
                m_instanceId, uptimeSec(), m_npuSlot);
            m_sessionSock->writeDatagram(rg, QHostAddress(MaNet2::SESSION_GROUP), MaNet2::SESSION_PORT);
            emit packetLogged(QString("TX REG_REPLY (0x0089) reg=0x%1")
                .arg(m_regCount - 1, 0, 16));
        }
        break;
    }
    case MaNet2::PairingInfo: {
        // 0x008a 配对信息分发 (116B: show名+版本+密钥MD5+计数器40/44)。
        // p60 黄金 (.98 重新配对): 控台以 ~20ms 间隔发 0x008a, .98 在 ~5ms 内回 JOIN 0x0082
        // (seq=0x000c, o40/44 回显 0x008a 计数器, o52=cmd 恒定不增, o56=01), 数轮后风暴停止。
        // tx_log29: .28 发 0x3F83 后控台转入 0x008a 风暴 (2000+ 条), 我方未应答 → 红色持续。
        // r52 实证 (13:52 抓包): 控台对 .98 的 SESS_ADD 重加周期中, 未入会的 .29 也在
        // 应答 008a JOIN_ACK (同 cmd 双回声) → 控台会话状态机 26s 一圈无法收敛,
        // .98 被拖回灰态。成员资格以自身 SESS_ADD 为准: 非成员对会话级 008a 保持静默。
        if (h.role == MaNet2::ROLE_CONSOLE && pkt.size() >= 116 && m_sessionSock &&
            m_state == State::InSession) {
            m_pairInfoSeen = true;   // 收到会话密钥分发 = 真正配对完成, Presence 状态位转 02 01
            const quint32 ctr = rdU32(pkt.constData() + 40);
            // repair35 实证: 008a o108=控台IP(c0a80144), o112=会话命令计数器(0x0b)。
            // 旧实现读 o108 的 IP 当计数器 → 垃圾值。
            const quint32 sessCmd = rdU32(pkt.constData() + 112);
            if (sessCmd >= 1 && sessCmd < 0x80000000u) {
                // repair46 定论 (.98 绿态实证): 应答 cmd = **回显 o112** (c7→答c7, c8→答c8),
                // 非 +1。repair45 的 +1 应答致 008a 风暴 1294包/26s 不止 (o112 被迫递增 c7→c8)。
                const quint32 ackCmd = sessCmd;
                if (sessCmd + 1 >= m_cmd) m_cmd = sessCmd + 2;
                // golden98 定论: 新成员入会窗口 (收到首个 PATCH 之前) 的首条 008a 应答
                // 用**普通 0101 模板** (SESS_ADD d8→008a d9→答 cmd=d9 grp=0101);
                // PATCH 分发之后转黄金变体 0201 (db→答 0201, repair46 绿态风暴实证)。
                // repair47/48 实证: 入会窗口误用 0201 → 控台恰在该应答后中断会话重建
                // (.98 被踢重广播 + .29 遭 0081 轮询判红)。
                QByteArray j = MaNet2::buildJoin(m_localIp, m_consoleIp, 0x000c, ackCmd, false, ctr,
                                                 m_patchReceived);
                m_sessionSock->writeDatagram(j, QHostAddress(MaNet2::SESSION_GROUP), MaNet2::SESSION_PORT);
                emit packetLogged(QString("TX JOIN_ACK (0x0082) cmd=0x%1 ctr40=0x%2")
                    .arg(ackCmd, 0, 16).arg(ctr, 0, 16));
            }
        }
        break;
    }
    case MaNet2::PatchTable: {
        // repair45 + bcform 定论: PATCH 风暴是绿态常态 (bcform o108=1a 恒定 150s, .98 绿)。
        // 绿态 .98 应答形态 = **普通 Join 模板** (grp=0101/ts=0/o32=ff) + cmd **回显 o108**
        // (非 +1) + 每 50ms burst 只答 1 条 (20/s)。repair44 黄金变体+cmd+1 被控台拒绝:
        // o108 卡 bb 不推进, .29 被 0081 轮询核验 96s 后踢出会话转灰。
        if (h.role == MaNet2::ROLE_CONSOLE && pkt.size() >= 112 && m_sessionSock &&
            m_state == State::InSession) {
            const quint32 patchCmd = rdU32(pkt.constData() + 108);
            const qint64 nowMs = m_clock.isValid() ? m_clock.elapsed() : 0;
            if (patchCmd >= 1 && patchCmd < 0x80000000u && nowMs - m_lastPatchAckMs >= 30) {
                m_lastPatchAckMs = nowMs;
                m_patchReceived = true;   // 入会窗口结束: 后续 008a 应答转 0201 黄金变体
                if (patchCmd >= m_cmd) m_cmd = patchCmd + 1;
                QByteArray j = MaNet2::buildJoin(m_localIp, m_consoleIp, 0x000c, patchCmd,
                                                 false, nextCtr(), false);
                m_sessionSock->writeDatagram(j, QHostAddress(MaNet2::SESSION_GROUP), MaNet2::SESSION_PORT);
                emit packetLogged(QString("TX PATCH_ACK (0x0082) echo=0x%1").arg(patchCmd, 0, 16));
            }
        }
        break;
    }
    case MaNet2::SessionAddDevice: {
        // 控台把某设备加入 Session: 尾部 8B = 设备IP(4)+角色(4)。
        // 30.pcapng 黄金样本 (.98 被 yes 批准): SESS_ADD 后 ~3ms 回 JOIN_BC(0x3F82)
        // + ~28ms 回 REG_BC(0x3F89); 控台 2s 后第二轮 SESS_ADD → 设备回会话变体
        // 0x0082+0x0089。31 实证: .23 无此应答 → 控台每 100ms 重发 SESS_ADD 不止。
        if (pkt.size() >= 52) {
            const quint32 target = rdIP(pkt.constData() + pkt.size() - 8);
            // repair35 实证: SESS_ADD o108=命令计数(9), o112=目标IP(c0a8011d)。
            // 控台自身应答 cmd=o108+1 (0x0082 tgt=设备), 设备成员应答 cmd=o108+2
            // (.98: o108=9→答 0x0b)。旧实现把 o112 的 IP 当计数器 → cmd=0xc1a80144 垃圾值。
            quint32 sessCmd = 0;
            if (pkt.size() >= 112)
                sessCmd = rdU32(pkt.constData() + 108);
            emit packetLogged(QString("SESS_ADD target=%1 cmd=0x%2")
                .arg(ipStr(target)).arg(sessCmd, 0, 16));
            if (target == m_localIp && m_sessionSock) {
                const bool first = m_pairPending || (m_state != State::InSession);
                if (first) m_patchReceived = false;   // 入会窗口: 首个 PATCH 前 008a 答 0101 模板
                if (pkt.size() >= 100)
                    m_npuSlot = quint8(pkt.at(96));   // 控台分配 NPU 槽位 (REG o96 回显)
                m_pairPending = false;
                m_state = State::InSession;
                m_memberConfirmed = true;
                if (sessCmd >= 1 && sessCmd < 0x80000000u)
                    m_cmd = sessCmd + 2;
                // repair40 实证: 控台 SESS_ADD 以 10/s 重发同一 cmd (84→84→84...),
                // 成员**每条都应答** (.98: 每条 SESS_ADD 回 0082 cmd=86 恒定 + REG)。
                // 旧实现只在首条应答 → 控台认为成员未确认, 重试到超时判红。
                m_lastSessAddCmd = sessCmd;
                // golden98 实证 (.98 在 .23 控台入会全程): SESS_ADD 应答 cmd = **回显 o108**
                // (o108=2→3f82 cmd=02, o108=3→0082 cmd=03), 与 008a/PATCH 回显规则一致。
                // 旧 +1 假设 (repair47): .29 答 d3/d4 → 控台 SESS_ADD 10/s 突发重试不止,
                // 会话重建失败 → .98 被踢灰 + .29 遭 0081 轮询判红。
                // 首轮 (pairPending/未入会) 用广播变体 3f82+3f89, 后续轮次 0082+0089。
                const quint32 ackCmd = sessCmd;
                QByteArray jb = MaNet2::buildJoin(m_localIp, m_consoleIp, 0x000c, ackCmd, first, nextCtr(), false);
                m_sessionSock->writeDatagram(jb, QHostAddress(MaNet2::SESSION_GROUP), MaNet2::SESSION_PORT);
                const quint32 ts = quint32(m_clock.isValid() ? m_clock.elapsed() : 0);
                QByteArray rg = MaNet2::buildRegistration(
                    m_localIp, m_consoleIp, m_deviceName, m_showName, m_mac6,
                    0x00f0, nextCtr(), m_regCount++, m_pairKey16, first,
                    m_instanceId, uptimeSec(), m_npuSlot);
                m_sessionSock->writeDatagram(rg, QHostAddress(MaNet2::SESSION_GROUP), MaNet2::SESSION_PORT);
                m_cmd40 += 2;
                LOG_INFO(QString("[MaNet2] 控台加入 Session: 应答 %1 + %2")
                         .arg(first ? "JOIN_BC(0x3F82)" : "JOIN(0x0082)")
                         .arg(first ? "REG_BC(0x3F89)" : "REG(0x0089)"));
                emit packetLogged(QString("TX SESS_ADD_REPLY %1 + %2 cmd=0x%3 reg=0x%4")
                    .arg(first ? "0x3F82" : "0x0082").arg(first ? "0x3F89" : "0x0089")
                    .arg(m_cmd - 1, 0, 16).arg(m_regCount - 1, 0, 16));
                emit packetLogged(QString("TX JOIN_HEX %1").arg(QString(jb.toHex())));
                emit packetLogged(QString("TX REG_HEX %1").arg(QString(rg.toHex())));
                emit statusChanged(QString("MA-Net2 状态: %1").arg(stateName()));
            }
        }
        break;
    }
    case MaNet2::SessionRemoveDevice: {
        // 控台将某设备移出 Session (live6 t=53.16): 尾部 8B = 设备IP(4)+角色(4)
        // .98 被移出后 10ms 内即广播 Presence+Ping+Join 重新登记
        if (pkt.size() >= 52) {
            const quint32 target = rdIP(pkt.constData() + pkt.size() - 8);
            if (target == m_localIp && m_sessionSock) {
                const qint64 nowMs = m_clock.isValid() ? m_clock.elapsed() : 0;
                if (nowMs - m_lastReregMs < 5000)   // 控台连续 0x0086 时抑制风暴
                    break;
                m_lastReregMs = nowMs;
                m_state = State::ConsoleSeen;
                m_memberConfirmed = false;
                LOG_INFO("[MaNet2] 控台已将本机移出 Session: 重新广播登记");
                emit statusChanged(QString("MA-Net2 状态: %1").arg(stateName()));
                const quint32 ts = quint32(m_clock.isValid() ? m_clock.elapsed() : 0);
                QByteArray bc = MaNet2::buildPresence(m_localIp, m_deviceName, m_mac6, 0x00b0, ts, true, 0,
                                              0, false, m_instanceId, uptimeSec());
                m_sessionSock->writeDatagram(bc, QHostAddress(MaNet2::SESSION_GROUP), MaNet2::SESSION_PORT);
                QByteArray pg = MaNet2::buildPing(m_localIp, 0x0000, m_cmd40);
                m_sessionSock->writeDatagram(pg, QHostAddress(MaNet2::SESSION_GROUP), MaNet2::SESSION_PORT);
                const quint32 jc = nextCtr();
                QByteArray jb = MaNet2::buildJoin(m_localIp, m_consoleIp, 0x000c, m_cmd++, true, jc);
                m_sessionSock->writeDatagram(jb, QHostAddress(MaNet2::SESSION_GROUP), MaNet2::SESSION_PORT);
                emit packetLogged(QString("TX REREGISTER burst (presence_bc + ping + join_bc) joinctr=0x%1")
                    .arg(jc, 0, 16));
            }
        }
        break;
    }
    default:
        break;
    }
    emit packetLogged(QString("RX 0x%1 len=%2 src=%3:%4 role=%5 console=%6%7")
        .arg(h.msgType, 4, 16, QChar('0')).arg(pkt.size())
        .arg(peer.toString()).arg(peerPort).arg(h.role).arg(ipStr(h.consoleIp)).arg(extra));
}

void MaNet2Source::handleDataPacket(const QByteArray &pkt, const QHostAddress &dstGroup) {
    ++m_dataPackets;
    MaNet2::Header h;
    if (!MaNet2::parseHeader(pkt, h)) return;
    if (h.msgType != MaNet2::DmxData) return;   // 0x0090/0x0091/0x00D2 等同步包仅计数
    if (h.role != MaNet2::ROLE_CONSOLE) return; // NPU 流编码不同且 TLV 不闭合: 忽略

    // 仅 236.4.0.4~7 承载 0x0092 DMX
    const quint32 g = dstGroup.toIPv4Address();
    const quint32 base = QHostAddress(QString(MaNet2::DATA_GROUP_BASE)).toIPv4Address();
    if (g < base || g >= base + quint32(MaNet2::DATA_GROUP_COUNT)) return;

    const QByteArray payload = pkt.mid(MaNet2::HEADER_SIZE);
    // universe = 基址 + 前导 byte[7] (0~7): .0.4→0/1, .0.5→2/3, .0.6→4/5, .0.7→6/7
    const quint8 uniIdx = MaNet2::extractUniverse(payload);
    if (uniIdx > 7) return;
    const quint16 universe = quint16(m_universeBase + uniIdx);

    int blocks = 0;
    quint16 firstLen = 0;
    QByteArray dmx = MaNet2::extractDmx(payload, &blocks, &firstLen);
    if (dmx.isEmpty()) {
        emit packetLogged(QString("RX 0x0092 len=%2 group=%3 blocks=0 (无数据)")
            .arg(pkt.size()).arg(dstGroup.toString()));
        return;
    }
    dmx.truncate(512);

    // InSession 是成员态, 不得被数据接收降级 (否则 SESS_ADD 应答/单播 Presence/数据发布全部失效)
    if (m_state != State::Receiving && m_state != State::InSession) {
        m_state = State::Receiving;
        emit statusChanged(QString("MA-Net2 状态: %1").arg(stateName()));
    }
    m_universesSeen.insert(universe);
    ++m_frames;

    if (m_filterEnabled && !m_filterUniverses.contains(universe)) {
        emit packetLogged(QString("RX 0x0092 len=%1 group=%2 uni=%3 blocks=%4 (过滤)")
            .arg(pkt.size()).arg(dstGroup.toString()).arg(universe).arg(blocks));
        return;
    }

    LightFrame frame;
    frame.sourceProtocol = ProtocolType::Npu;
    frame.universe = universe;
    frame.universeRaw = quint8(universe & 0xFF);
    frame.dmxData = dmx;
    frame.timestampUs = m_clock.isValid() ? m_clock.nsecsElapsed() / 1000 : 0;
    frame.sequence = h.seq;
    emit frameReceived(frame);

    emit packetLogged(QString("RX 0x0092 len=%1 group=%2 uni=%3 blocks=%4 L0=%5 dmx=%6B")
        .arg(pkt.size()).arg(dstGroup.toString()).arg(universe).arg(blocks)
        .arg(firstLen).arg(dmx.size()));
}

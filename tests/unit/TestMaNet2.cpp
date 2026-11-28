// TestMaNet2.cpp - MA-Net2 真实协议离线解析测试
//
// 数据源: tests/data/manet2_capture.bin — 由真实抓包 cap.pcapng (grandMA2 onPC .25
// + 真实 NPU .98, 60s) 提取的代表性报文:
//   会话通道 236.4.0.0:29998 各类型首包 (Presence/SessionInfo 稳态 + Join/SessionAdd/Patch 建会话阶段)
//   数据通道 236.4.0.2~7:29999 每类 (src,dst,mt,len) 前 2 包 (0x0090/0x0091/0x0092/0x00D2)
// 记录格式: 'MANET2S1' u32 ver u32 count | N × { u32 src u32 dst u16 sport u16 dport u32 len bytes }
//
// 覆盖: 48B 头解析 / Presence 设备名提取 / SessionInfo show 名 /
//       0x0092 TLV 块提取与 universe 序号 / buildPresence 构造往返
#include <QtTest>
#include <QFile>
#include <QSet>
#include <QVector>

#include "protocol/sources/MaNet2Source.h"

namespace {

struct Rec {
    quint32 src, dst;
    quint16 sport, dport;
    quint32 len;
    QByteArray pay;
};

bool loadCapture(const QString &path, QVector<Rec> &out) {
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) return false;
    const QByteArray blob = f.readAll();
    if (blob.size() < 16 || !blob.startsWith("MANET2S1")) return false;
    quint32 ver = 0, count = 0;
    memcpy(&ver, blob.constData() + 8, 4);
    memcpy(&count, blob.constData() + 12, 4);
    if (ver != 1) return false;
    int pos = 16;
    for (quint32 i = 0; i < count; ++i) {
        if (pos + 16 > blob.size()) return false;
        Rec r;
        memcpy(&r.src,   blob.constData() + pos,      4);
        memcpy(&r.dst,   blob.constData() + pos + 4,  4);
        memcpy(&r.sport, blob.constData() + pos + 8,  2);
        memcpy(&r.dport, blob.constData() + pos + 10, 2);
        memcpy(&r.len,   blob.constData() + pos + 12, 4);
        pos += 16;
        if (pos + r.len > blob.size()) return false;
        r.pay = blob.mid(pos, r.len);
        pos += r.len;
        out.append(r);
    }
    return pos == blob.size() && !out.isEmpty();
}

} // namespace

class TestMaNet2 : public QObject {
    Q_OBJECT
private:
    QVector<Rec> m_recs;

private slots:
    void initTestCase() {
        QVERIFY2(loadCapture(QString(MANET2_TEST_DATA), m_recs),
                 "样本文件缺失或格式错误: tests/data/manet2_capture.bin");
        QVERIFY(m_recs.size() > 50);
    }

    // 1) 全部样本包: 48B 头可解析, 角色/类型/发送者 IP 合法
    void test_parseHeader_allSamples() {
        const QSet<quint16> known = {
            MaNet2::Presence, MaNet2::JoinDevice, MaNet2::KeyExchangeAck, MaNet2::SessionAddDevice,
            MaNet2::SessionRemoveDevice, MaNet2::PatchTable, MaNet2::SessionInfo,
            MaNet2::DataSync, MaNet2::DataSync2, MaNet2::DmxData, MaNet2::GroupStatus,
            MaNet2::PresenceBroadcast, MaNet2::JoinBroadcast, MaNet2::PingBroadcast,
            MaNet2::CompressedDataA, MaNet2::CompressedDataB };
        int sess = 0, data = 0;
        for (const Rec &r : m_recs) {
            MaNet2::Header h;
            QVERIFY2(MaNet2::parseHeader(r.pay, h), qPrintable(QString("len=%1").arg(r.pay.size())));
            QVERIFY(h.role == MaNet2::ROLE_CONSOLE || h.role == MaNet2::ROLE_NPU);
            QVERIFY2(known.contains(h.msgType),
                     QString("未知类型 0x%1").arg(h.msgType, 4, 16, QChar('0')).toUtf8().constData());
            QVERIFY(h.senderIp != 0);
            r.dport == 29998 ? ++sess : ++data;
        }
        QVERIFY(sess > 10);
        QVERIFY(data > 10);
    }

    // 2) 短包/空包拒绝
    void test_parseHeader_rejectsShort() {
        MaNet2::Header h;
        QVERIFY(!MaNet2::parseHeader(QByteArray(47, '\0'), h));
        QVERIFY(!MaNet2::parseHeader(QByteArray(), h));
    }

    // 3) Presence: 真实抓包中可提取 NPU "HH_NPU(6)" 与控台主机名
    void test_presenceName_realCapture() {
        QSet<QString> names;
        int presence = 0;
        for (const Rec &r : m_recs) {
            MaNet2::Header h;
            if (!MaNet2::parseHeader(r.pay, h)) continue;
            if (h.msgType != MaNet2::Presence && h.msgType != MaNet2::PresenceBroadcast) continue;
            ++presence;
            QString n;
            if (MaNet2::parsePresenceName(r.pay, n)) names.insert(n);
        }
        QVERIFY(presence >= 2);
        QVERIFY2(names.contains("HH_NPU(6)"),
                 qPrintable(QString("实际=%1").arg(QStringList(names.toList()).join(","))));
        QVERIFY(names.contains("LAPTOP-B2Q8N1BN"));
    }

    // 4) SessionInfo: show 名解析
    void test_sessionInfo_realCapture() {
        bool found = false;
        for (const Rec &r : m_recs) {
            MaNet2::Header h;
            if (!MaNet2::parseHeader(r.pay, h) || h.msgType != MaNet2::SessionInfo) continue;
            QString show;
            QVERIFY(MaNet2::parseSessionInfo(r.pay, show));
            if (show == "new show 20260801") found = true;
        }
        QVERIFY(found);
    }

    // 5) 0x0092 TLV 块提取: [u16 L][u8 type=01][u8 sub][数据 L-2B], 块总长 2+L
    void test_extractDmx_realCapture() {
        int packets = 0;
        bool bigChecked = false;
        for (const Rec &r : m_recs) {
            MaNet2::Header h;
            if (!MaNet2::parseHeader(r.pay, h) || h.msgType != MaNet2::DmxData) continue;
            const QByteArray payload = r.pay.mid(MaNet2::HEADER_SIZE);
            if (payload.size() < 16) continue;   // 纯头 0x0092 (静默更新) 无块
            int blocks = -1;
            quint16 len0 = 0;
            const QByteArray dmx = MaNet2::extractDmx(payload, &blocks, &len0);
            if (dmx.isEmpty()) { QVERIFY(blocks == 0); continue; }
            QVERIFY(blocks > 0);
            // 每个被收块消耗 4B 头 (u16 L + type + sub) + (L-2) 数据
            QVERIFY(dmx.size() <= payload.size() - 12 - 4 * blocks);
            ++packets;
            // 具体断言: .25 -> 236.4.0.6 的 1180B 包 (载荷 1132) = 8 块 L=138,
            // 每块数据 136B = 8 组 [状态][16 值] → 剥状态字节后 8×128=1024 通道值
            if (r.dst == 0xEC040006u && payload.size() == 1132) {
                QCOMPARE(blocks, 8);
                QCOMPARE(len0, quint16(0x008a));
                QCOMPARE(dmx.size(), 1024);
                bigChecked = true;
            }
        }
        QVERIFY(packets >= 10);
        QVERIFY2(bigChecked, "样本中缺少 236.4.0.6 的 1132B 大包");
    }

    // 5b) TLV 合成用例: 收 type=01 (任意 sub) / 跳过 type!=01 / 越界块停止
    void test_extractDmx_tlvSynthetic() {
        auto blk = [](int L, quint8 type, quint8 sub, const QByteArray &data) {
            QByteArray b;
            b.append(char(L & 0xFF)); b.append(char((L >> 8) & 0xFF));
            b.append(char(type)); b.append(char(sub));
            b.append(data);
            return b;
        };
        QByteArray d1;                                // 8 组 [FF 状态][16×0x11 值] = 136B
        for (int g = 0; g < 8; ++g) { d1.append(char(0xFF)); d1.append(QByteArray(16, char(0x11))); }
        d1[17] = char(0x00);                          // 组1 状态≠FF: 无效组 → 整组置零
        const QByteArray d2(60, char(0x22));
        QByteArray p;
        p.append(char(0)); p.append(char(0));           // bodyLen 占位
        p.append(QByteArray(10, '\0'));                  // 前导
        p += blk(138, 0x01, 0xFF, d1);                   // 收: 8 组 → 128 值 (组1 归零)
        p += blk(62, 0x02, 0x00, d2);                    // type!=01: 跳过但继续走
        p += blk(62, 0x01, 0xE0, d2);                    // sub!=FF (活跃 universe 观测值): 原样收
        int blocks = 0; quint16 len0 = 0;
        const QByteArray dmx = MaNet2::extractDmx(p, &blocks, &len0);
        QCOMPARE(blocks, 2);
        QCOMPARE(len0, quint16(138));
        QCOMPARE(dmx.size(), 128 + 60);
        QCOMPARE(quint8(dmx.at(0)), quint8(0x11));     // 组0 有效
        QCOMPARE(quint8(dmx.at(16)), quint8(0x00));    // 组1 无效 → 0
        QCOMPARE(quint8(dmx.at(32)), quint8(0x11));    // 组2 有效
        // 越界块 (L 超出剩余): 停止, 保留此前结果
        QByteArray p2 = p + blk(200, 0x01, 0xFF, QByteArray(50, '\0'));
        int b2 = 0;
        const QByteArray dmx2 = MaNet2::extractDmx(p2, &b2);
        QCOMPARE(b2, 2);
        QCOMPARE(dmx2, dmx);
    }

    // 5c) universe 序号 = 前导 byte[7]; 真实样本: .0.6 大包 b7=4
    void test_extractUniverse() {
        QByteArray p(12, '\0');
        p[7] = char(0x05);
        QCOMPARE(MaNet2::extractUniverse(p), quint8(5));
        QCOMPARE(MaNet2::extractUniverse(QByteArray(11, '\0')), quint8(0xFF));
        bool bigChecked = false;
        for (const Rec &r : m_recs) {
            MaNet2::Header h;
            if (!MaNet2::parseHeader(r.pay, h) || h.msgType != MaNet2::DmxData) continue;
            const QByteArray payload = r.pay.mid(MaNet2::HEADER_SIZE);
            if (payload.size() < 16) continue;
            int blocks = 0;
            MaNet2::extractDmx(payload, &blocks);
            if (blocks == 0) continue;   // 仅校验真正解出块的包
            const quint8 u = MaNet2::extractUniverse(payload);
            QVERIFY2(u <= 7, QString("uni 序号越界: %1").arg(u).toUtf8().constData());
            if (r.dst == 0xEC040006u && payload.size() == 1132) {
                QCOMPARE(u, quint8(4));   // 236.4.0.6 -> universe 4
                bigChecked = true;
            }
        }
        QVERIFY2(bigChecked, "样本中缺少 236.4.0.6 的 1132B 大包");
    }

    // 6) buildPresence 会话变体往返: 头字段 + 名称 (IP 为 toIPv4Address() 主机序)
    void test_buildPresence_roundtrip_session() {
        const quint32 selfIp = 0xC0A80162;    // 192.168.1.98 (线上网络序 c0 a8 01 62)
        const quint32 consoleIp = 0xC0A80119; // 192.168.1.25
        QByteArray pkt = MaNet2::buildPresence(selfIp, "Virtual NPU",
                                               QByteArray::fromHex("a0ad9f5dc2ac"),
                                               7, 1234, false, consoleIp, 0, true);
        QCOMPARE(pkt.size(), 224);
        MaNet2::Header h;
        QVERIFY(MaNet2::parseHeader(pkt, h));
        QCOMPARE(h.role, MaNet2::ROLE_NPU);
        QCOMPARE(h.msgType, quint16(MaNet2::Presence));
        QCOMPARE(h.senderIp, selfIp);
        QCOMPARE(h.consoleIp, consoleIp);
        QCOMPARE(h.seq, quint16(7));
        QCOMPARE(h.group, quint16(0x0102));
        QString name;
        QVERIFY(MaNet2::parsePresenceName(pkt, name));
        QCOMPARE(name, QString("Virtual NPU"));
    }

    // 7) buildPresence 广播变体: 0x3f80 + console=255.255.255.255 + 名称往返 (与会话变体同布局)
    void test_buildPresence_roundtrip_broadcast() {
        const quint32 selfIp = 0xC0A80162;
        QByteArray pkt = MaNet2::buildPresence(selfIp, "Virtual NPU",
                                               QByteArray::fromHex("a0ad9f5dc2ac"),
                                               1, 2, true, 0);
        QCOMPARE(pkt.size(), 224);
        MaNet2::Header h;
        QVERIFY(MaNet2::parseHeader(pkt, h));
        QCOMPARE(h.msgType, quint16(MaNet2::PresenceBroadcast));
        QCOMPARE(h.consoleIp, quint32(0xFFFFFFFF));
        QCOMPARE(h.group, quint16(0x0101));
        QString name;
        QVERIFY(MaNet2::parsePresenceName(pkt, name));
        QCOMPARE(name, QString("Virtual NPU"));
    }

    // 8) 用真实 NPU (.98) 身份字段构造的 Presence 必须与抓包逐字节一致 (模板保真)
    void test_buildPresence_matchesRealNpu() {
        const QByteArray *realSess = nullptr;
        const QByteArray *realBc   = nullptr;
        for (const Rec &r : m_recs) {
            MaNet2::Header h;
            if (!MaNet2::parseHeader(r.pay, h)) continue;
            if (h.role != MaNet2::ROLE_NPU) continue;
            if (!realSess && h.msgType == MaNet2::Presence)          realSess = &r.pay;
            if (!realBc   && h.msgType == MaNet2::PresenceBroadcast) realBc   = &r.pay;
        }
        QVERIFY(realSess != nullptr);
        QVERIFY(realBc != nullptr);
        MaNet2::Header rh;
        QVERIFY(MaNet2::parseHeader(*realSess, rh));
        QCOMPARE(rh.senderIp, quint32(0xC0A80162));   // IP 网络序解析: 192.168.1.98
        QCOMPARE(rh.consoleIp, quint32(0xC0A80119));  // 192.168.1.25
        const QByteArray mac = QByteArray::fromHex("a0ad9f5dc2ac");
        QByteArray mine = MaNet2::buildPresence(rh.senderIp, "HH_NPU(6)", mac,
                                                rh.seq, rh.timestamp, false, rh.consoleIp,
                                                0, true);   // 样本为 .98 已配对态 (o10=02, repair20)
        if (mine != *realSess) {
            QString diff;
            for (int i = 0; i < 224 && diff.size() < 300; ++i)
                if (mine[i] != realSess->at(i))
                    diff += QString(" @%1:%2/%3").arg(i)
                                .arg(quint8(mine[i]), 2, 16, QChar('0'))
                                .arg(quint8(realSess->at(i)), 2, 16, QChar('0'));
            QFAIL(qPrintable("会话变体不一致:" + diff));
        }
        MaNet2::Header bh;
        QVERIFY(MaNet2::parseHeader(*realBc, bh));
        QByteArray mineBc = MaNet2::buildPresence(bh.senderIp, "HH_NPU(6)", mac,
                                                  bh.seq, bh.timestamp, true, 0,
                                                  0, false);  // 广播样本为 .98 未配对态 (o10=01)
        QCOMPARE(mineBc, *realBc);
    }

    // 9) buildJoin 与 30.pcapng 黄金应答逐字节一致 (f=3090 广播 / f=3743 会话, byte35 恒 0x13)
    void test_buildJoin_matchesRealCapture() {
        const quint32 selfIp = 0xC0A80162;     // 192.168.1.98
        const quint32 consoleIp = 0xC0A80119;  // 192.168.1.25
        const QByteArray realBc = QByteArray::fromHex(
            "c0a80162020000800c000101823f0024" "000000000000000000000000ffffffff"
            "ff000013a10000001eea15001eea1500" "c0a801190d00000001000000");
        const QByteArray realSess = QByteArray::fromHex(
            "c0a80162020000800c00010182000024" "000000000000000000000000c0a80119"
            "ff000013a10000005aea15005aea1500" "c0a801190f00000001000000");
        QCOMPARE(MaNet2::buildJoin(selfIp, consoleIp, 12, 0x0d, true), realBc);
        QCOMPARE(MaNet2::buildJoin(selfIp, consoleIp, 12, 0x0f, false), realSess);
        // 头字段解析正确
        MaNet2::Header h;
        QVERIFY(MaNet2::parseHeader(MaNet2::buildJoin(selfIp, consoleIp, 5, 0x16, true), h));
        QCOMPARE(h.msgType, quint16(MaNet2::JoinBroadcast));
        QCOMPARE(h.consoleIp, quint32(0xFFFFFFFF));
        QCOMPARE(h.seq, quint16(5));
        QVERIFY(MaNet2::parseHeader(MaNet2::buildJoin(selfIp, consoleIp, 6, 0x17, false), h));
        QCOMPARE(h.msgType, quint16(MaNet2::JoinDevice));
        QCOMPARE(h.consoleIp, consoleIp);
        // cmd 补丁位置正确 (偏移52 小端)
        const QByteArray j = MaNet2::buildJoin(selfIp, consoleIp, 1, 0x1a, false);
        QCOMPARE(quint8(j.at(52)), quint8(0x1a));
        QCOMPARE(quint8(j.at(53)), quint8(0x00));
    }

    // 10) buildPing 与真实 .98 PingBroadcast 48B 逐字节一致 (live6 t=53.17)
    void test_buildPing_matchesRealCapture() {
        const QByteArray real = QByteArray::fromHex(
            "c0a801620200008000000101883f0024" "000000000000000000000000ffffffff"
            "ff000016a10000004c7905004c790500");
        QCOMPARE(MaNet2::buildPing(0xC0A80162, 0, 0x0005794c), real);
        MaNet2::Header h;
        QVERIFY(MaNet2::parseHeader(MaNet2::buildPing(0xC0A80117, 3, 0x00057b5f), h));
        QCOMPARE(h.msgType, quint16(MaNet2::PingBroadcast));
        QCOMPARE(h.senderIp, quint32(0xC0A80117));
    }

    // 11) buildKeyExchange 与真实 .98 0x3F83 136B 逐字节一致 (link2 t=145.4, 随机区取样本原值)
    void test_buildKeyExchange_matchesRealCapture() {
        const QByteArray real = QByteArray::fromHex(
            "c0a801620200008058000101833f0024" "000000000000000000000000ffffffff"
            "ff000031a10000003c2e01003c2e0100" "0100000000000000bceca04141310000"
            "a0ad9f5dc2ac0000bf1b5f2d5e4666a7" "14b3fa3325be1fcfd94ac47d1d66b822"
            "c4fc88fa2845910daec001f19fdc36c3" "28f231b2cb10a17c7bc5ffb521c3fb17"
            "a382af4a94871354");
        const QByteArray rand68 = QByteArray::fromHex(
            "bf1b5f2d5e4666a714b3fa3325be1fcf" "d94ac47d1d66b822c4fc88fa2845910d"
            "aec001f19fdc36c328f231b2cb10a17c" "7bc5ffb521c3fb17a382af4a94871354");
        QCOMPARE(MaNet2::buildKeyExchange(0xC0A80162, QByteArray::fromHex("a0ad9f5dc2ac"),
                                          0x58, 0x00012e3c, rand68), real);
        MaNet2::Header h;
        QVERIFY(MaNet2::parseHeader(real, h));
        QCOMPARE(h.msgType, quint16(MaNet2::KeyExchange));
        // 随机区补丁生效: 不同 rand 产生不同尾部
        QByteArray r2 = rand68; r2[0] = char(0x11);
        QVERIFY(MaNet2::buildKeyExchange(0xC0A80162, QByteArray::fromHex("a0ad9f5dc2ac"),
                                         0x58, 0x00012e3c, r2) != real);
    }

    // 11b) buildKeyExchangeSession = 回显挑战 + NPU 广播身份应答头 (bcform.pcapng 绿态
    //      t=38.89 控台 .23 对 .23 挑战样本逐字节 diff 实证):
    //      0=自身IP / 4-7=02000080 / 10-11=grp 0101 / 16=时基0 / 28=ffffffff /
    //      32=ff000001 / 36=a1000000 / 64=自身MAC; 其余全回显
    void test_buildKeyExchangeSession_matchesRealCapture() {
        const QByteArray challenge = QByteArray::fromHex(
            "c0a80117010008805800040283000024" "fc0600000000000000000000c0a80117"
            "1e000001fc000000df220100df220100" "000000000000000002a1b2c3d4e50000"
            "74d4dd3c28950000e2c18dbb40792af6" "e420992892a886b3b354645f907710ed"
            "2dcf8d8a8ace9bc5aa938e7ef6089a3e" "002cfb844f16de73576461ddae95a0ee"
            "f5299ac67ffecbb8");
        const QByteArray pkt = MaNet2::buildKeyExchangeSession(
            0xC0A8011D, QByteArray::fromHex("02a1b2c3d4e5"), challenge);
        QCOMPARE(pkt.size(), challenge.size());
        // 绿态应答头 (不得回显控台的 04 02 / fc060000 / c0a80117 / 1e000001)
        QCOMPARE(pkt.left(4), QByteArray::fromHex("c0a8011d"));
        QCOMPARE(pkt.mid(4, 4), QByteArray::fromHex("02000080"));  // role=02 + flags=0x8000
        QCOMPARE(pkt.mid(10, 2), QByteArray::fromHex("0101"));     // grp = 广播
        QCOMPARE(pkt.mid(16, 4), QByteArray::fromHex("00000000")); // 时基恒 0
        QCOMPARE(pkt.mid(28, 4), QByteArray::fromHex("ffffffff"));
        QCOMPARE(pkt.mid(32, 4), QByteArray::fromHex("ff000001")); // 源类型
        QCOMPARE(pkt.mid(36, 4), QByteArray::fromHex("a1000000"));
        QCOMPARE(pkt.mid(64, 6), QByteArray::fromHex("02a1b2c3d4e5"));
        // 其余回显 (seq 字节 / msgType / o20-27 / pairId / 目标 / nonce)
        QCOMPARE(pkt.mid(8, 2), challenge.mid(8, 2));
        QCOMPARE(pkt.mid(12, 4), challenge.mid(12, 4));
        QCOMPARE(pkt.mid(20, 8), challenge.mid(20, 8));
        QCOMPARE(pkt.mid(40, 16), challenge.mid(40, 16));
        QCOMPARE(pkt.mid(56, 8), challenge.mid(56, 8));
        QCOMPARE(pkt.mid(72, 64), challenge.mid(72, 64));
        MaNet2::Header h;
        QVERIFY(MaNet2::parseHeader(pkt, h));
        QCOMPARE(h.msgType, quint16(MaNet2::KeyExchangeAck));
    }

    // 12) buildRegistration 与 golden98_timeline.log 0x3F89/0x0089 288B 逐字节一致
    // (o256 u16: 30.pcapng 旧值 0x03e8=1000, golden98 新值 0x0064=100; 旧值致 .98 同场时控台拒收 .29)
    void test_buildRegistration_matchesRealCapture() {
        const QByteArray realBc = QByteArray::fromHex(
            "c0a8016202000080f0000101893f0024" "000000000000000000000000ffffffff"
            "ff000001a10000006a2e01006a2e0100" "c0a8011900166e65772073686f772032"
            "30323630383031000000000003040303" "d41d8cd98f00b204e9800998ecf8427e"
            "0000003800000000c0a801621a000000" "900101ffff0000000000000000000000"
            "030403031f48485f4e50552836290000" "00000000000000000000000000000000"
            "00000000a0ad9f5dc2ac0000c0a80162" "02000080ffffff00fe80000000000000"
            "a2ad9ffffe5dc2ac0200006202000080" "00000000000000000000000000000000"
            "00000000000000000000000000000000" "00000000cd330000983a000020000000"
            "6400341c010001006402cf1900000000" "00000000000000000000000000000000");
        const QByteArray realSess = QByteArray::fromHex(
            "c0a8016202000080f000010189000024" "000000000000000000000000c0a80119"
            "ff000001a1000000a62e0100a62e0100" "c0a8011900166e65772073686f772032"
            "30323630383031000000000003040303" "d41d8cd98f00b204e9800998ecf8427e"
            "0000003800000000c0a801621b000000" "900101ffff0000000000000000000000"
            "030403031f48485f4e50552836290000" "00000000000000000000000000000000"
            "00000000a0ad9f5dc2ac0000c0a80162" "02000080ffffff00fe80000000000000"
            "a2ad9ffffe5dc2ac0200006202000080" "00000000000000000000000000000000"
            "00000000000000000000000000000000" "00000000cf330000983a000020000000"
            "6400341c010001006402cf1900000000" "00000000000000000000000000000000");
        const QByteArray key = QByteArray::fromHex("d41d8cd98f00b204e9800998ecf8427e");
        const QByteArray mac = QByteArray::fromHex("a0ad9f5dc2ac");
        const QString show = QStringLiteral("new show 20260801");
        // 注: 两变体样本 seq 均为 0x00f0; ts/regCount 随发送时刻变化, 以样本实际值对齐;
        // o244=运行秒数 (repair24 .98 实证 +1/s, 样本时刻 0x33cd/0x33cf), o264=实例 ID (样本 6402cf19=模板值, 传 0 保留)
        // o96 状态字节: 样本为 .98 未入会话态 00, 模板按 repair20 绿态实证发 01 → 期望值对齐
        QByteArray expBc = realBc, expSess = realSess;
        expBc[96] = char(0x01);
        expSess[96] = char(0x01);
        QCOMPARE(MaNet2::buildRegistration(0xC0A80162, 0xC0A80119, QStringLiteral("HH_NPU(6)"),
                                           show, mac, 0x00f0, 0x00012e6a, 0x1a, key, true,
                                           0, 0x33cd), expBc);
        QCOMPARE(MaNet2::buildRegistration(0xC0A80162, 0xC0A80119, QStringLiteral("HH_NPU(6)"),
                                           show, mac, 0x00f0, 0x00012ea6, 0x1b, key, false,
                                           0, 0x33cf), expSess);
        MaNet2::Header h;
        QVERIFY(MaNet2::parseHeader(realBc, h));
        QCOMPARE(h.msgType, quint16(MaNet2::Registration));
        QVERIFY(MaNet2::parseHeader(realSess, h));
        QCOMPARE(h.msgType, quint16(0x0089));
        QCOMPARE(h.consoleIp, quint32(0xC0A80119));
    }

    // 12b) buildKeySync4098 与 golden98_timeline.log .98 绿态 0x4098 三包逐字节一致
    // (13:41:05/06/07, 314/309/309B; 头部 o0/o16/o24/o28/o40·44 打补丁, body 重放原始密文)
    void test_buildKeySync4098_matchesRealCapture() {
        const QByteArray realA = QByteArray::fromHex(
            "c0a80162020000800a01020198400024" "04000000000000000f020000c0a80117" "08080101a10000005b2b00005b2b0000" "78016366616666636060e006e2e2a941"
            "d5c2076e39f233181a59282924d92a81" "687d3ba014183002493e289b6182b93d" "7f5048bc4b6a727e4aaa8b6f044c1c4a" "3bd41741e47d23fc4b4b0a4a4bd0e5a7"
            "02e5c313334bdcf28bbc532b8bd1a419" "1c4e1483f57b2416a5942716a5ba96a5" "a228f9f3ee1c44bf91298a388cf3e63d" "501ee83eaffca4c2d2540ce319d67c84"
            "c8bba6a5a5269760ca977d82c8079726" "e5261697a416c10c86d2eb3e43e4fdf2" "8b7213739c3312f3f25054e87c81c807" "14a59665a6968314a0c87bc99f07bb2f"
            "342fb32cb5a818c385334a21f2c09075" "cd0305318a6e0686575079b0cda9399e" "7969f9282a74ca21fadd125380c63be6" "a5f8204c0000ff7263b3");
        const QByteArray realB = QByteArray::fromHex(
            "c0a80162020000800501020198400024" "050000000000000011020000c0a80117" "08080101a1000000792b0000792b0000" "78016366616666636060e006e2e2a993"
            "aa850fdc72e4673034b2505248b25502" "d1fa764029306004927c5036c3d9407b" "fea0907897d4e4fc945417df08983894" "6e302b84c8fb46f89796149496a0c933"
            "7802e5c313334bdcf28bbc532b8bd1a5" "192a8ac0fa3d128b52ca138b525dcb52" "5194ac89bb0ad16f648a220ee36c8b07" "ca03dde7959f54589a8a69fcde0488bc"
            "6b5a5a6a7209a6bc6e22443eb8342937" "b1b824b508663094964d82c8fbe517e5" "26e6386724e6e5a1a84880ca0714a596" "65a6968314a0c8736440f487e66596a5"
            "161563b830b505220f0c59d73c5010a3" "e8666098019507db9c9ae39997968fa2" "c2a315a2df2d310568bc635e8a0fc204" "004d705eae");
        const QByteArray realC = QByteArray::fromHex(
            "c0a80162020000800501020198400024" "060000000000000013020000c0a80117" "08080101a1000000972b0000972b0000" "78016366616666636060e006e2941312"
            "35c2076e39f233181a59282924d92a81" "687d3ba014183002493e289b61938b3d" "7f5048bc4b6a727e4aaa8b6f044c1c46" "076542e47d23fc4b4b0a4a4b60e230ba"
            "02281f9e9859e2965fe49d5a590c1386" "d387b2c1fa3d128b52ca138b525dcb52" "e1522086c5bb7310fd46a628e230cea1" "f74079a0fbbcf2930a4b53318deffa08"
            "91774d4b4b4d2ec1944ffa04910f2e4d" "ca4d2c2e492d82190ca575be40e4fdf2" "8b7213739c3312f3f250544c81ca0714" "a59665a6968314a0c8af80ca87e66596"
            "a5161563b8d040ee3c2cfc5cf340418c" "a29b81a1032a0fb63935c7332f2d1f45" "c53979887eb7c414a0f18e79293e0813" "0023f4616a");
        QCOMPARE(MaNet2::buildKeySync4098(0xC0A80162, 0xC0A80117, 4, 0x20f, 0x2b5b, 0), realA);
        QCOMPARE(MaNet2::buildKeySync4098(0xC0A80162, 0xC0A80117, 5, 0x211, 0x2b79, 1), realB);
        QCOMPARE(MaNet2::buildKeySync4098(0xC0A80162, 0xC0A80117, 6, 0x213, 0x2b97, 2), realC);
        // 身份补丁生效: 以 .88 自身 IP 构造时 o0 变 c0a80158, 其余与模板一致
        QByteArray p88 = MaNet2::buildKeySync4098(0xC0A80158, 0xC0A80117, 4, 0x20f, 0x2b5b, 0);
        QCOMPARE(p88.left(4), QByteArray::fromHex("c0a80158"));
        QCOMPARE(p88.mid(48), realA.mid(48));
        MaNet2::Header h;
        QVERIFY(MaNet2::parseHeader(realA, h));
        QCOMPARE(h.msgType, quint16(0x4098));
        QCOMPARE(h.role, MaNet2::ROLE_NPU);
        QCOMPARE(h.consoleIp, quint32(0xC0A80117));
    }

    // 12) 数据通道发布: 0x0091 心跳头字段 + 0x0092 与 extractDmx/extractUniverse 互逆往返
    void test_buildDataChannel_roundtrip() {
        const quint32 selfIp = 0xC0A80162, consoleIp = 0xC0A80119;
        QByteArray hb = MaNet2::buildDataHeartbeat(selfIp, consoleIp, 0x0002c60d, 0x00034cee);
        QCOMPARE(hb.size(), 48);
        MaNet2::Header h;
        QVERIFY(MaNet2::parseHeader(hb, h));
        QCOMPARE(h.role, MaNet2::ROLE_NPU);
        QCOMPARE(h.msgType, quint16(MaNet2::DataSync2));
        QCOMPARE(h.senderIp, selfIp);
        QCOMPARE(h.consoleIp, consoleIp);
        QCOMPARE(h.timestamp, quint32(0x0002c60d));

        QByteArray ch(512, '\0');
        ch[0] = char(0xAB); ch[511] = char(0xCD);
        QByteArray dm = MaNet2::buildDmxData(selfIp, consoleIp, 0x0002c607, 0x00034cee, 1, ch);
        QVERIFY(MaNet2::parseHeader(dm, h));
        QCOMPARE(h.msgType, quint16(MaNet2::DmxData));
        const QByteArray payload = dm.mid(MaNet2::HEADER_SIZE);
        int blocks = 0; quint16 len0 = 0;
        const QByteArray dmx = MaNet2::extractDmx(payload, &blocks, &len0);
        QCOMPARE(blocks, 1);
        QCOMPARE(len0, quint16(546));   // 32 组 × 17B + 2
        QCOMPARE(dmx.size(), 512);
        QCOMPARE(quint8(dmx.at(0)), quint8(0xAB));
        QCOMPARE(quint8(dmx.at(511)), quint8(0xCD));
        QCOMPARE(MaNet2::extractUniverse(payload), quint8(1));
    }

    void test_buildDataHeartbeat93_golden() {
        // golden98.pcapng .98 绿态 0x0093 (77B): 动态字段仅 24/40/44 计数, 其余逐字节固定
        const quint32 selfIp = 0xC0A80162, consoleIp = 0xC0A80117;
        QByteArray hb = MaNet2::buildDataHeartbeat93(selfIp, consoleIp, 0x000004c3, 0x00007989);
        QCOMPARE(hb.size(), 77);
        MaNet2::Header h;
        QVERIFY(MaNet2::parseHeader(hb, h));
        QCOMPARE(h.role, MaNet2::ROLE_NPU);
        QCOMPARE(h.msgType, quint16(MaNet2::DataHeartbeat93));
        QCOMPARE(h.senderIp, selfIp);
        QCOMPARE(h.consoleIp, consoleIp);
        QCOMPARE(quint16(hb.at(8) | (quint8(hb.at(9)) << 8)), quint16(0x001d));  // seq 恒 0x1d
        QCOMPARE(quint32(quint8(hb.at(24)) | (quint8(hb.at(25)) << 8)
                             | (quint32(quint8(hb.at(26))) << 16) | (quint32(quint8(hb.at(27))) << 24)),
                 quint32(0x000004c3));                                            // ctr24 补丁
        QCOMPARE(quint32(quint8(hb.at(40)) | (quint8(hb.at(41)) << 8)
                             | (quint32(quint8(hb.at(42))) << 16) | (quint32(quint8(hb.at(43))) << 24)),
                 quint32(0x00007989));                                            // ctr40/44 补丁
        QCOMPARE(quint8(hb.at(44)), quint8(0x89));
        QCOMPARE(hb.mid(48, 4), QByteArray::fromHex("00000040"));                 // 载荷前导
        QCOMPARE(quint8(hb.at(76)), quint8(0x03));                                // 状态字节 (稳态)
        QCOMPARE(hb.mid(52, 24), QByteArray(24, '\0'));                           // 载荷其余全 0
    }
};

QTEST_GUILESS_MAIN(TestMaNet2)
#include "TestMaNet2.moc"

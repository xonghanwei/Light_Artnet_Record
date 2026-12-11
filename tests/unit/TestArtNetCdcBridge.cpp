// TestArtNetCdcBridge.cpp - Art-Net → COM(CDC) 原始包转发的纯逻辑测试
//
// 只覆盖不依赖真实串口/网络的部分:
//   - ArtDmx 包校验与 Universe/Length 解析 (V1.4 / Art-Net3 两种打包)
//   - 非法包拒绝 (短包 / 标识错 / OpCode 错 / Length 无效 / 截断 / 多余填充 / 旧 19+N 口径)
//   - 诊断消息内容
//   - 未指定串口时 start 失败且不进入运行态
#include <QtTest>
#include <QSignalSpy>
#include <cstring>

#include "output/ArtNetCdcBridge.h"

namespace {

// 协议依据: 18 字节固定头 + len 字节数据, 整包 = 18 + len (无起始码)
QByteArray makeArtDmx(quint8 net, quint8 subnet, quint8 uni, int len,
                      quint16 protVer = 14, quint16 opCode = ArtNet::OP_DMX) {
    QByteArray p(18 + len, '\0');
    auto *d = reinterpret_cast<uchar *>(p.data());
    std::memcpy(d, ArtNet::ID_STRING, 8);
    d[8]  = uchar(opCode & 0xFF);          // OpCode 小端
    d[9]  = uchar(opCode >> 8);
    d[10] = uchar(protVer >> 8);           // 协议版本大端
    d[11] = uchar(protVer & 0xFF);
    d[12] = 0x01;                          // sequence
    d[13] = 0x00;                          // physical
    if (protVer >= 15) {                   // Art-Net3: d[14]=SubNet<<4|SubUni, d[15]=Net<<1
        d[14] = uchar(((subnet & 0x0F) << 4) | (uni & 0x0F));
        d[15] = uchar((net & 0x7F) << 1);
    } else {                               // V1.4: d[14]=SubUni, d[15]=Net<<4|SubNet
        d[14] = uchar(uni & 0x0F);
        d[15] = uchar(((net & 0x7F) << 4) | (subnet & 0x0F));
    }
    d[16] = uchar((len >> 8) & 0xFF);      // Length 大端
    d[17] = uchar(len & 0xFF);
    for (int i = 0; i < len; ++i)
        d[18 + i] = uchar(i & 0xFF);
    return p;
}

} // namespace

class TestArtNetCdcBridge : public QObject {
    Q_OBJECT
private slots:
    void parseValidV14();
    void parseValidArtNet3();
    void parseRejects_data();
    void parseRejects();
    void diagnoseMessages();
    void buildPollReply();
    void startWithoutSerialSucceeds();
};

void TestArtNetCdcBridge::parseValidV14() {
    const QByteArray packet = makeArtDmx(1, 2, 3, 512);
    QCOMPARE(packet.size(), 530);          // 18 + 512
    quint16 uni = 0xFFFF;
    int len = 0;
    QVERIFY(ArtNetCdcBridge::parseArtDmx(packet, &uni, &len));
    QCOMPARE(uni, ArtNet::encodeUniverse(1, 2, 3));
    QCOMPARE(len, 512);

    // 输出参数可为 nullptr
    QVERIFY(ArtNetCdcBridge::parseArtDmx(packet));
}

void TestArtNetCdcBridge::parseValidArtNet3() {
    // Net 采用工程内 ArtNet::decodeUniverse 的 Art-Net3 布局 (d[15]=Net<<1,
    // 解码侧保留 7bit 掩码后右移, 有效 Net 上限 0x3F), 与其它模块保持一致
    const QByteArray packet = makeArtDmx(0x3F, 0x0F, 0x0F, 24, /*protVer=*/15);
    quint16 uni = 0xFFFF;
    int len = 0;
    QVERIFY(ArtNetCdcBridge::parseArtDmx(packet, &uni, &len));
    QCOMPARE(uni, ArtNet::encodeUniverse(0x3F, 0x0F, 0x0F));
    QCOMPARE(len, 24);
}

void TestArtNetCdcBridge::parseRejects_data() {
    QTest::addColumn<QByteArray>("packet");

    QTest::newRow("空包") << QByteArray();
    QTest::newRow("17字节短包") << QByteArray(17, '\0');

    QByteArray wrongId = makeArtDmx(0, 0, 0, 4);
    wrongId[0] = 'X';
    QTest::newRow("标识错误") << wrongId;

    QTest::newRow("OpCode 非 ArtDmx")
        << makeArtDmx(0, 0, 0, 4, 14, ArtNet::OP_POLL);

    QTest::newRow("Length=1 过小") << makeArtDmx(0, 0, 0, 1);

    QTest::newRow("Length 奇数") << makeArtDmx(0, 0, 0, 3);

    QByteArray tooLong = makeArtDmx(0, 0, 0, 4);
    tooLong[16] = 0x02;
    tooLong[17] = 0x01;                    // 513 > 512 且非偶数
    QTest::newRow("Length>512") << tooLong;

    QByteArray truncated = makeArtDmx(0, 0, 0, 512);
    truncated.chop(1);                     // 声明 512, 实际数据仅 511 字节
    QTest::newRow("载荷截断") << truncated;

    QByteArray padded = makeArtDmx(0, 0, 0, 6);
    padded.append(QByteArray(10, '\0'));   // 整包须恰好 18+Length
    QTest::newRow("多余填充") << padded;

    QByteArray legacy = makeArtDmx(0, 0, 0, 512);
    legacy.insert(18, char(0x00));         // 旧 19+N 口径: 531 字节含起始码
    QTest::newRow("旧19+N口径") << legacy;
}

void TestArtNetCdcBridge::parseRejects() {
    QFETCH(QByteArray, packet);
    QVERIFY(!ArtNetCdcBridge::parseArtDmx(packet));
}

void TestArtNetCdcBridge::diagnoseMessages() {
    // 12 字节 ArtPoll: ID 正确 + 控制包提示
    QByteArray poll(12, '\0');
    std::memcpy(poll.data(), ArtNet::ID_STRING, 8);
    poll[8] = 0x00;
    poll[9] = 0x20;                        // OpCode 0x2000 小端
    poll[10] = 0x00;
    poll[11] = 0x0E;
    const QString d1 = ArtNetCdcBridge::diagnosePacket(poll);
    QVERIFY2(d1.contains(u"0x2000"), qPrintable(d1));
    QVERIFY2(d1.contains(u"控制包"), qPrintable(d1));

    // ID 头错误: 显示前 8 字节
    const QString d2 = ArtNetCdcBridge::diagnosePacket(QByteArray(18, '\0'));
    QVERIFY2(d2.contains(u"ID 头"), qPrintable(d2));

    // OpCode 非 ArtDmx
    const QString d3 = ArtNetCdcBridge::diagnosePacket(
        makeArtDmx(0, 0, 0, 4, 14, ArtNet::OP_POLL));
    QVERIFY2(d3.contains(u"OpCode=0x2000"), qPrintable(d3));

    // Length 无效 (奇数) / 越界
    QVERIFY(ArtNetCdcBridge::diagnosePacket(makeArtDmx(0, 0, 0, 3)).contains(u"偶数"));

    QByteArray tooLong = makeArtDmx(0, 0, 0, 4);
    tooLong[16] = 0x02;
    tooLong[17] = 0x01;                    // 513
    QVERIFY(ArtNetCdcBridge::diagnosePacket(tooLong).contains(u"2..512"));

    // 截断: 声明 512 实际 530-1
    QByteArray truncated = makeArtDmx(0, 0, 0, 512);
    truncated.chop(1);
    const QString d6 = ArtNetCdcBridge::diagnosePacket(truncated);
    QVERIFY2(d6.contains(u"截断"), qPrintable(d6));

    // 旧 19+N 口径: 531 字节含起始码
    QByteArray legacy = makeArtDmx(0, 0, 0, 512);
    legacy.insert(18, char(0x00));
    const QString d7 = ArtNetCdcBridge::diagnosePacket(legacy);
    QVERIFY2(d7.contains(u"旧口径"), qPrintable(d7));

    // 多余填充
    QByteArray padded = makeArtDmx(0, 0, 0, 6);
    padded.append(QByteArray(10, '\0'));
    QVERIFY(ArtNetCdcBridge::diagnosePacket(padded).contains(u"包长不匹配"));

    // 合法包不应走诊断 (仅供确认口径一致)
    QVERIFY(ArtNetCdcBridge::parseArtDmx(makeArtDmx(0, 0, 0, 4)));
}

void TestArtNetCdcBridge::buildPollReply() {
    const QByteArray reply =
        ArtNetCdcBridge::buildArtPollReply(QHostAddress(QStringLiteral("192.168.10.23")),
                                           quint16(ArtNet::DEFAULT_PORT));
    // 总长 239 字节 (OLA artnet_reply_s 布局)
    QCOMPARE(reply.size(), 239);
    const auto *d = reinterpret_cast<const uchar *>(reply.constData());

    // 头: ID + OpCode 0x2100 (小端)
    QCOMPARE(std::memcmp(d, ArtNet::ID_STRING, 8), 0);
    QCOMPARE(int(d[8]), 0x00);
    QCOMPARE(int(d[9]), 0x21);

    // IPAddr 192.168.10.23 (大端)
    QCOMPARE(int(d[10]), 192);
    QCOMPARE(int(d[11]), 168);
    QCOMPARE(int(d[12]), 10);
    QCOMPARE(int(d[13]), 23);

    // Port 6454 小端 (0x1936 → 0x36, 0x19)
    QCOMPARE(int(d[14]), 0x36);
    QCOMPARE(int(d[15]), 0x19);

    // 名称字段
    const QString shortName = QString::fromLatin1(reply.mid(26, 18));
    QVERIFY(shortName.startsWith(QStringLiteral("LightRec-CDC")));
    const QString longName = QString::fromLatin1(reply.mid(44, 64));
    QVERIFY(longName.startsWith(QStringLiteral("LightRecorder")));

    // 端口声明: 1 个 output 端口正在接收数据
    QCOMPARE(int(d[172]), 0x00);            // NumPorts hi
    QCOMPARE(int(d[173]), 0x01);            // NumPorts lo
    QCOMPARE(int(d[174]), 0x40);            // PortTypes[0]: output, DMX512
    QCOMPARE(int(d[178]), 0x00);            // GoodInput[0]: 无输入
    QCOMPARE(int(d[182]), 0x80);            // GoodOutput[0]: 正在接收数据

    // BindIP 与 IPAddr 一致
    QCOMPARE(int(d[207]), 192);
    QCOMPARE(int(d[210]), 23);
    QCOMPARE(int(d[211]), 0x01);            // BindIndex
}

void TestArtNetCdcBridge::startWithoutSerialSucceeds() {
    // 串口可选: 未指定串口也应能启动监听 (仅监视/转发/落盘模式)
    ArtNetCdcBridge bridge;
    QSignalSpy errorSpy(&bridge, &ArtNetCdcBridge::errorOccurred);

    ArtNetCdcBridge::Config cfg;
    cfg.comPort.clear();
    cfg.listenPort = 26675;                    // 避开默认端口, 减少与其它测试冲突
    QVERIFY(bridge.start(cfg));
    QVERIFY(bridge.isRunning());
    QCOMPARE(errorSpy.count(), 0);
    bridge.stop();
    QVERIFY(!bridge.isRunning());
}

QTEST_MAIN(TestArtNetCdcBridge)
#include "TestArtNetCdcBridge.moc"

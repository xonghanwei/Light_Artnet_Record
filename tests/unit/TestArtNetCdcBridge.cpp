// TestArtNetCdcBridge.cpp - Art-Net → COM(CDC) 原始包转发的纯逻辑测试
//
// 只覆盖不依赖真实串口/网络的部分:
//   - ArtDmx 包校验与 Universe/Length 解析 (V1.4 / Art-Net3 两种打包)
//   - 非法包拒绝 (短包 / 标识错 / OpCode 错 / 长度越界 / 截断)
//   - 未指定串口时 start 失败且不进入运行态
#include <QtTest>
#include <QSignalSpy>
#include <cstring>

#include "output/ArtNetCdcBridge.h"

namespace {

QByteArray makeArtDmx(quint8 net, quint8 subnet, quint8 uni, int len,
                      quint16 protVer = 14, quint16 opCode = ArtNet::OP_DMX) {
    QByteArray p(19 + len, '\0');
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
    d[18] = 0x00;                          // 起始码
    for (int i = 0; i < len; ++i)
        d[19 + i] = uchar(i & 0xFF);
    return p;
}

} // namespace

class TestArtNetCdcBridge : public QObject {
    Q_OBJECT
private slots:
    void parseValidV14();
    void parseValidArtNet3();
    void parseAcceptsTrailingPadding();
    void parseRejects_data();
    void parseRejects();
    void startWithoutPortFails();
};

void TestArtNetCdcBridge::parseValidV14() {
    const QByteArray packet = makeArtDmx(1, 2, 3, 512);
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

void TestArtNetCdcBridge::parseAcceptsTrailingPadding() {
    QByteArray packet = makeArtDmx(0, 0, 0, 5);
    packet.append(QByteArray(10, '\0'));   // 多余填充不影响解析
    int len = 0;
    QVERIFY(ArtNetCdcBridge::parseArtDmx(packet, nullptr, &len));
    QCOMPARE(len, 5);
}

void TestArtNetCdcBridge::parseRejects_data() {
    QTest::addColumn<QByteArray>("packet");

    QTest::newRow("空包") << QByteArray();
    QTest::newRow("18字节短包") << QByteArray(18, '\0');

    QByteArray wrongId = makeArtDmx(0, 0, 0, 4);
    wrongId[0] = 'X';
    QTest::newRow("标识错误") << wrongId;

    QTest::newRow("OpCode 非 ArtDmx")
        << makeArtDmx(0, 0, 0, 4, 14, ArtNet::OP_POLL);

    QByteArray zeroLen = makeArtDmx(0, 0, 0, 4);
    zeroLen[16] = 0x00;
    zeroLen[17] = 0x00;
    QTest::newRow("Length=0") << zeroLen;

    QByteArray tooLong = makeArtDmx(0, 0, 0, 4);
    tooLong[16] = 0x02;
    tooLong[17] = 0x01;                    // 513 > 512
    tooLong.append(QByteArray(509, '\0')); // 载荷足够长, 仍应因长度越界拒绝
    QTest::newRow("Length>512") << tooLong;

    QByteArray truncated = makeArtDmx(0, 0, 0, 512);
    truncated.chop(100);                   // 声明 512 实际不足
    QTest::newRow("载荷截断") << truncated;
}

void TestArtNetCdcBridge::parseRejects() {
    QFETCH(QByteArray, packet);
    QVERIFY(!ArtNetCdcBridge::parseArtDmx(packet));
}

void TestArtNetCdcBridge::startWithoutPortFails() {
    ArtNetCdcBridge bridge;
    QSignalSpy errorSpy(&bridge, &ArtNetCdcBridge::errorOccurred);

    ArtNetCdcBridge::Config cfg;
    cfg.comPort.clear();
    QVERIFY(!bridge.start(cfg));
    QVERIFY(!bridge.isRunning());
    QCOMPARE(errorSpy.count(), 1);
}

QTEST_MAIN(TestArtNetCdcBridge)
#include "TestArtNetCdcBridge.moc"

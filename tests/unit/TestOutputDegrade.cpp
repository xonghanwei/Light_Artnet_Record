// TestOutputDegrade.cpp — DMX512 硬件不足降级策略测试
//
// 覆盖:
//   - planDmxAssignment: 端口足够/不足时的 Universe 分配与丢弃
//   - 无任何可用串口 → 自动降级为 Art-Net 输出 (可配置 IP/端口)
//   - 关闭降级策略后不再回退
#include <QtTest>
#include <QUdpSocket>

#include "OutputManager.h"

class TestOutputDegrade : public QObject {
    Q_OBJECT

private slots:
    // 严格映射: 绑定端口优先, 未绑定端口按升序领取, 多余的丢弃
    void planStrict() {
        QMap<quint16, QByteArray> data;
        for (quint16 u = 0; u < 3; ++u) data.insert(u, QByteArray(512, char(u + 1)));

        QList<quint16> dropped;
        QList<int> plan = OutputManager::planDmxAssignment(
            QList<QList<quint16>>{ QList<quint16>{0}, QList<quint16>{} }, data, &dropped);
        QCOMPARE(plan, QList<int>({ 0, 1 }));
        QCOMPARE(dropped, QList<quint16>({ 2 }));

        // 两个端口都未绑定 → 取 0/1, 丢弃 2
        plan = OutputManager::planDmxAssignment(
            QList<QList<quint16>>{ {}, {} }, data, &dropped);
        QCOMPARE(plan, QList<int>({ 0, 1 }));
        QCOMPARE(dropped, QList<quint16>({ 2 }));

        // 绑定顺序优先于编号
        plan = OutputManager::planDmxAssignment(
            QList<QList<quint16>>{ { 2 }, { 1 } }, data, &dropped);
        QCOMPARE(plan, QList<int>({ 2, 1 }));
        QCOMPARE(dropped, QList<quint16>({ 0 }));

        // 绑定域本帧不存在 → 该端口无数据; 未绑定端口仍可领取
        QMap<quint16, QByteArray> one;
        one.insert(9, QByteArray(512, char(0)));
        plan = OutputManager::planDmxAssignment(
            QList<QList<quint16>>{ { 0 } }, one, &dropped);
        QCOMPARE(plan, QList<int>({ -1 }));
        QCOMPARE(dropped, QList<quint16>({ 9 }));
    }

    // dropUnmapped=false: 保持旧行为, 不产生分配与丢弃记录
    void planLegacy() {
        QMap<quint16, QByteArray> data;
        data.insert(0, QByteArray(512, 'a'));
        data.insert(1, QByteArray(512, 'b'));
        QList<quint16> dropped;
        const QList<int> plan = OutputManager::planDmxAssignment(
            QList<QList<quint16>>{ {} }, data, &dropped, false);
        QCOMPARE(plan, QList<int>({ -1 }));
        QVERIFY(dropped.isEmpty());
    }

    // 无串口 → Art-Net 回退 (用环回地址替代广播, 接收端验证实际发出)
    void fallbackToArtNet() {
        QUdpSocket receiver;
        QVERIFY(receiver.bind(QHostAddress(QHostAddress::LocalHost), 0));
        const quint16 port = receiver.localPort();

        OutputManager mgr;
        QCOMPARE(mgr.dmxBackupPort(), quint16(8000));   // 组件默认备用端口
        mgr.setDmxBackupPort(0);
        QCOMPARE(mgr.dmxBackupPort(), quint16(8000));   // <=0 恢复默认

        OutputManager::DmxDegradePolicy policy;
        policy.enabled = true;
        policy.fallbackIp = QStringLiteral("127.0.0.1");
        policy.fallbackPort = port;
        mgr.setDmxDegradePolicy(policy);

        QCOMPARE(mgr.addDmx512Target(QStringLiteral("COM254"), 250000,
                                     QList<quint16>{ 0 }) > 0, true);
        QVERIFY(mgr.start());
        QVERIFY(mgr.isDmxDegraded());
        QCOMPARE(mgr.openDmxPortCount(), 0);
        QVERIFY(!mgr.hasOpenDmxPort());

        QMap<quint16, QByteArray> data;
        data.insert(3, QByteArray(512, char(0x7F)));
        mgr.sendMultipleUniverses(data);

        QVERIFY(receiver.waitForReadyRead(2000));
        QByteArray packet;
        packet.resize(int(receiver.pendingDatagramSize()));
        QCOMPARE(receiver.readDatagram(packet.data(), packet.size()),
                 qint64(packet.size()));
        QVERIFY(packet.size() >= 18 + 512);
        QCOMPARE(packet.left(8), QByteArray("Art-Net\0", 8));
        QCOMPARE(int(quint8(packet.at(18))), 0x7F);   // 通道 0 自 [18] 起

        mgr.stop();
        QVERIFY(!mgr.isDmxDegraded());
    }

    // 关闭策略: 不回退
    void fallbackDisabled() {
        OutputManager mgr;
        OutputManager::DmxDegradePolicy policy = mgr.dmxDegradePolicy();
        policy.enabled = false;
        mgr.setDmxDegradePolicy(policy);

        mgr.addDmx512Target(QStringLiteral("COM254"), 250000, QList<quint16>{ 0 });
        QVERIFY(mgr.start());
        QVERIFY(!mgr.isDmxDegraded());
        QCOMPARE(mgr.openDmxPortCount(), 0);
        mgr.stop();
    }
};

QTEST_MAIN(TestOutputDegrade)
#include "TestOutputDegrade.moc"

// TestDmxMultiSink.cpp - DMX512 多串口复合 Sink 域段路由逻辑测试
//
// DmxMultiSink 为 UI 本地实现 (tests/ui/demos), 本测试只覆盖不依赖真实串口的纯逻辑:
//   - findRouteIndex: 启用 + 端口非空 + universe 匹配 (域段分割路由键)
//   - start 全部失败 (不存在端口) → false, 未运行, sendFrame/blackout 安全
//   - 全禁用/空端口 entries → start false
//   - stop 幂等, 未运行不发射 stopped
#include <QtTest>
#include <QSignalSpy>

#include "DmxMultiSink.h"

class TestDmxMultiSink : public QObject {
    Q_OBJECT

private slots:
    // 域段路由键: 仅 enabled 且端口非空且 universe 相等的行匹配
    void test_findRouteIndex() {
        QList<DmxPortEntry> entries;
        entries << DmxPortEntry{QString("COM3"), 0, true}
                << DmxPortEntry{QString("COM4"), 1, true}
                << DmxPortEntry{QString("COM5"), 2, false};   // 禁用行不参与路由
        QCOMPARE(DmxMultiSink::findRouteIndex(entries, 0), 0);
        QCOMPARE(DmxMultiSink::findRouteIndex(entries, 1), 1);
        QCOMPARE(DmxMultiSink::findRouteIndex(entries, 2), -1);  // 禁用 → 无匹配
        QCOMPARE(DmxMultiSink::findRouteIndex(entries, 9), -1);  // 无对应域段
        QList<DmxPortEntry> empty;
        QCOMPARE(DmxMultiSink::findRouteIndex(empty, 0), -1);
    }

    // 全部假端口: start 返回 false, 不进入运行态; 未运行时发送接口安全返回
    void test_startAllFail() {
        DmxMultiSink sink;
        QList<DmxPortEntry> entries;
        entries << DmxPortEntry{QString("COM254"), 0, true}
                << DmxPortEntry{QString("COM255"), 1, true};
        sink.setEntries(entries);
        ConnectionParams params;
        params.protocol = ProtocolType::Dmx512;
        QVERIFY(!sink.start(params));
        QVERIFY(!sink.isRunning());

        LightFrame f;
        f.universe = 0;
        f.dmxData = QByteArray(512, char(0x80));
        QVERIFY(!sink.sendFrame(f));
        sink.blackout();          // 未运行: no-op, 不崩溃
        QCOMPARE(sink.framesSent(), quint64(0));
    }

    // 全禁用 / 端口名空: 无有效行, start 返回 false
    void test_startNoEnabled() {
        DmxMultiSink sink;
        QList<DmxPortEntry> entries;
        entries << DmxPortEntry{QString("COM254"), 0, false}
                << DmxPortEntry{QString(), 1, true};   // 端口名空
        sink.setEntries(entries);
        ConnectionParams params;
        QVERIFY(!sink.start(params));
        QVERIFY(!sink.isRunning());
    }

    // stop 幂等: 未运行时重复 stop 不发射 stopped, 不崩溃
    void test_stopIdempotent() {
        DmxMultiSink sink;
        QSignalSpy spy(&sink, &IProtocolSink::stopped);
        sink.stop();
        sink.stop();
        QCOMPARE(spy.count(), 0);
    }
};

QTEST_MAIN(TestDmxMultiSink)
#include "TestDmxMultiSink.moc"

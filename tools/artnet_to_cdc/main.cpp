// artnet_to_cdc - Art-Net → COM(CDC) 测试工具
//
// 监听 ArtDmx 数据报, 把完整原始包 (19+N 字节) 直接写入 CDC 串口 (8N1),
// 供接 USB-CDC 的接收端按 ArtDmx 自行解析. 不生成 DMX512 BREAK/MAB.
#include <QCoreApplication>
#include <QCommandLineParser>
#include <QCommandLineOption>
#include <QTimer>
#include <QTextStream>
#include <QSet>
#include <QList>
#include <csignal>
#include <atomic>

#include "output/ArtNetCdcBridge.h"

namespace {

std::atomic<bool> g_stopRequested{false};

void onSignal(int) { g_stopRequested = true; }

QTextStream &out() { static QTextStream s(stdout); return s; }
QTextStream &err() { static QTextStream s(stderr); return s; }

} // namespace

int main(int argc, char *argv[]) {
    QCoreApplication app(argc, argv);
    QCoreApplication::setApplicationName("artnet_to_cdc");
    QCoreApplication::setApplicationVersion("1.0.0");

    QCommandLineParser parser;
    parser.setApplicationDescription(
        "Art-Net → COM(CDC) 测试工具: 监听 ArtDmx 数据报, 把完整原始包写入 CDC 串口");
    parser.addHelpOption();
    parser.addVersionOption();

    const QCommandLineOption optPort(
        {"p", "port"}, "目标 CDC 串口 (如 COM5 或 /dev/ttyACM0)", "port");
    const QCommandLineOption optBaud(
        {"b", "baud"}, "串口波特率 (默认 115200)", "baud", "115200");
    const QCommandLineOption optListen(
        {"l", "listen"}, "监听 UDP 端口 (默认 6454)", "port", "6454");
    const QCommandLineOption optAddress(
        {"a", "address"}, "监听地址 (0.0.0.0 或 239.x 组播)", "ip", "0.0.0.0");
    const QCommandLineOption optUniverse(
        {"u", "universe"}, "只转发指定 Universe, 逗号分隔, 支持 0x 前缀", "list");
    parser.addOptions({optPort, optBaud, optListen, optAddress, optUniverse});
    parser.process(app);

    const QString comPort = parser.value(optPort).trimmed();
    if (comPort.isEmpty()) {
        err() << "错误: 必须用 -p/--port 指定目标 CDC 串口\n";
        err().flush();
        parser.showHelp(2);
    }

    bool ok = false;
    const uint baud = parser.value(optBaud).toUInt(&ok);
    if (!ok || baud == 0) {
        err() << "错误: 波特率无效: " << parser.value(optBaud) << "\n";
        err().flush();
        return 2;
    }

    const uint listenPort = parser.value(optListen).toUInt(&ok);
    if (!ok || listenPort == 0 || listenPort > 65535) {
        err() << "错误: 监听端口无效: " << parser.value(optListen) << "\n";
        err().flush();
        return 2;
    }

    QList<quint16> universeFilter;
    for (const QString &part : parser.value(optUniverse).split(',', Qt::SkipEmptyParts)) {
        bool uok = false;
        const uint uni = part.trimmed().toUInt(&uok, 0);   // 基数 0: 十进制或 0x 前缀
        if (!uok || uni > 0x7FFF) {
            err() << "错误: Universe 无效: " << part.trimmed() << "\n";
            err().flush();
            return 2;
        }
        universeFilter << quint16(uni);
    }

    ArtNetCdcBridge bridge;
    QSet<QString> seenDropReasons;

    QObject::connect(&bridge, &ArtNetCdcBridge::packetDropped,
                     [&seenDropReasons](const QString &reason) {
                         // 默认不逐包打印; 同类原因只提示一次, 避免刷屏
                         if (seenDropReasons.contains(reason)) return;
                         seenDropReasons.insert(reason);
                         err() << "丢弃: " << reason << " (同类原因仅提示一次)\n";
                         err().flush();
                     });
    QObject::connect(&bridge, &ArtNetCdcBridge::errorOccurred,
                     [](const QString &message) {
                         err() << "错误: " << message << "\n";
                         err().flush();
                     });
    QObject::connect(&bridge, &ArtNetCdcBridge::statusChanged,
                     [](const QString &status) {
                         out() << status << "\n";
                         out().flush();
                     });

    ArtNetCdcBridge::Config cfg;
    cfg.comPort = comPort;
    cfg.baudRate = qint32(baud);
    cfg.listenPort = quint16(listenPort);
    cfg.listenAddress = parser.value(optAddress).trimmed();
    cfg.universeFilter = universeFilter;

    if (!bridge.start(cfg)) return 1;

    out() << "Ctrl+C 停止\n";
    out().flush();

    QTimer statsTimer;
    QObject::connect(&statsTimer, &QTimer::timeout, [&bridge] {
        out() << QString("rx=%1 tx=%2 drop=%3 bytes=%4")
                     .arg(bridge.packetsReceived())
                     .arg(bridge.packetsForwarded())
                     .arg(bridge.packetsDropped())
                     .arg(bridge.bytesForwarded())
              << "\n";
        out().flush();
    });
    statsTimer.start(1000);

    QTimer stopTimer;   // 信号处理只在主线程轮询, 避免跨线程操作 Qt 对象
    QObject::connect(&stopTimer, &QTimer::timeout, &app, [&app] {
        if (g_stopRequested.load()) app.quit();
    });
    stopTimer.start(100);
    QObject::connect(&app, &QCoreApplication::aboutToQuit, [&bridge] { bridge.stop(); });

    std::signal(SIGINT, onSignal);
    std::signal(SIGTERM, onSignal);

    app.exec();

    out() << QString("结束: rx=%1 tx=%2 drop=%3 bytes=%4")
                 .arg(bridge.packetsReceived())
                 .arg(bridge.packetsForwarded())
                 .arg(bridge.packetsDropped())
                 .arg(bridge.bytesForwarded())
          << "\n";
    out().flush();
    return 0;
}

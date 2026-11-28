// ComponentDemo — Light Artnet Record C++ 组件调用示例
//
// 直接链接组件源码 (src/), 不经过 C ABI (artnet_sdk.dll), 演示:
//   1. ExternalTimecodeClock: 第三方 8 参数信号 timecodeFrame → submit
//   2. 手动推送 pushTimecodeUs / pushTimecodeSmpte / pushMaterial
//   3. 素材变化 → materialChanged (宿主据此切换灯光文件)
//   4. UdpTimeCodeClock: 同时监听 UDP 6461 (JSON / SysEx / LATCU)
//
// 构建:
//   cmake -S examples/component_demo -B build/component_demo -G "MinGW Makefiles"
//   cmake --build build/component_demo
//
// 运行:
//   build/component_demo/bin/ComponentDemo.exe [udpPort] [seconds]
//   默认 udpPort=6461, seconds=5
#include <QCoreApplication>
#include <QTimer>
#include <QDateTime>

#include <cstdio>

#include "sync/SyncTypes.h"
#include "sync/ISyncClock.h"
#include "sync/clocks/ExternalTimecodeClock.h"
#include "sync/clocks/UdpTimeCodeClock.h"

namespace {

// 控制台输出 (避免 qInfo 在部分构建配置下被过滤)
void say(const QString &text)
{
    std::fprintf(stdout, "%s\n", text.toLocal8Bit().constData());
    std::fflush(stdout);
}

void sayErr(const QString &text)
{
    std::fprintf(stderr, "%s\n", text.toLocal8Bit().constData());
    std::fflush(stderr);
}

QString smpteText(qint64 frames, int fps)
{
    if (fps <= 0) fps = 30;
    const qint64 f = frames % fps;
    const qint64 sec = frames / fps;
    return QString::asprintf("%02lld:%02lld:%02lld:%02lld",
                             sec / 3600, (sec / 60) % 60, sec % 60, f);
}

} // namespace

// 模拟第三方组件: 按 8 参数签名广播时间码 (与 QtSignalTimecodeOutput 一致)
class ThirdPartyPlayer : public QObject {
    Q_OBJECT
public:
    explicit ThirdPartyPlayer(QObject *parent = nullptr) : QObject(parent) {}

    void tick()
    {
        const int fps = 30;
        const qint64 frame = m_frame++;
        const qint64 ptsUs = frame * 1000000LL / fps;

        // 第 1 秒切换素材 (模拟播放器换片)
        const bool secondClip = (frame >= fps);
        const QString material = secondClip ? QStringLiteral("主节目.mp4")
                                            : QStringLiteral("片头_showcase.mp4");
        const int materialIndex = secondClip ? 3 : 2;

        emit timecodeFrame(QStringLiteral("host"), double(fps),
                           smpteText(frame, fps), material, materialIndex,
                           ptsUs, QDateTime::currentMSecsSinceEpoch(), ++m_seq);
    }

signals:
    void timecodeFrame(const QString &role, double frameRate, const QString &timecode,
                       const QString &material, int materialIndex,
                       qint64 ptsUs, qint64 wallMsEpoch, qint64 sequence);

private:
    qint64 m_frame = 0;
    qint64 m_seq = 0;
};

int main(int argc, char *argv[])
{
    QCoreApplication app(argc, argv);

    const quint16 udpPort = (argc > 1) ? QByteArray(argv[1]).toUShort() : 6461;
    const int seconds = (argc > 2) ? QByteArray(argv[2]).toInt() : 5;

    // ---------- 1) 外部推送时钟 (第三方消息-槽) ----------
    ExternalTimecodeClock external;
    SyncClockConfig extCfg;
    extCfg.clockType = SyncClockType::ExternalTimecode;
    extCfg.frameRate = 30;
    if (!external.start(extCfg)) {
        sayErr(QStringLiteral("ExternalTimecodeClock 启动失败"));
        return 1;
    }

    QObject::connect(&external, &ISyncClock::frameTick, &external,
                     [](qint64 frame, qint64 tsUs) {
        if (frame % 15 == 0)
            say(QStringLiteral("[ext ] frame=%1 ts=%2us").arg(frame).arg(tsUs));
    });
    QObject::connect(&external, &ISyncClock::materialChanged, &external,
                     [](const QString &material, int index) {
        say(QStringLiteral("[ext ] 素材变化: %1 (index=%2) → 切换灯光文件")
                .arg(material).arg(index));
    });
    QObject::connect(&external, &ISyncClock::timecodeFrame, &external,
                     [](const TimecodeFrame &f) {
        if (f.materialIndex >= 0 && f.sequence >= 0 && (f.sequence % 30) == 0) {
            say(QStringLiteral("[ext ] timecodeFrame: role=%1 fps=%2 tc=%3 seq=%4")
                    .arg(f.role).arg(f.frameRate).arg(f.timecode).arg(f.sequence));
        }
    });
    QObject::connect(&external, &ISyncClock::errorOccurred, &external,
                     [](const QString &e) {
        sayErr(QStringLiteral("[ext ] error: %1").arg(e));
    });

    // 第三方信号直连 (跨线程时改用 Qt::QueuedConnection)
    ThirdPartyPlayer player;
    QObject::connect(&player, &ThirdPartyPlayer::timecodeFrame,
                     &external, &ExternalTimecodeClock::submit);

    // ---------- 2) UDP 时间码 (可选, 端口被占用则跳过) ----------
    UdpTimeCodeClock udp;
    SyncClockConfig udpCfg;
    udpCfg.clockType = SyncClockType::UdpTimeCode;
    udpCfg.udpTimeCodePort = udpPort;
    udpCfg.frameRate = 30;
    bool udpOk = false;
    QObject::connect(&udp, &ISyncClock::frameTick, &udp,
                     [](qint64 frame, qint64 tsUs) {
        if (frame % 30 == 0)
            say(QStringLiteral("[udp ] frame=%1 ts=%2us").arg(frame).arg(tsUs));
    });
    QObject::connect(&udp, &ISyncClock::materialChanged, &udp,
                     [](const QString &material, int index) {
        say(QStringLiteral("[udp ] 素材变化: %1 (index=%2)").arg(material).arg(index));
    });
    QObject::connect(&udp, &ISyncClock::errorOccurred, &udp,
                     [](const QString &e) {
        sayErr(QStringLiteral("[udp ] error: %1").arg(e));
    });
    if ((udpOk = udp.start(udpCfg))) {
        say(QStringLiteral("[udp ] 监听 0.0.0.0:%1 (JSON / SysEx / LATCU)").arg(udpPort));
    } else {
        sayErr(QStringLiteral("[udp ] 端口 %1 不可用, 跳过 UDP 示例").arg(udpPort));
    }

    // ---------- 3) 手动推送示例 ----------
    external.pushMaterial(QStringLiteral("片头_showcase.mp4"), 2);
    external.pushTimecodeSmpte(QStringLiteral("00:00:00:00"), 30);

    // ---------- 4) 模拟第三方 30fps 推送, 运行 N 秒后退出 ----------
    QTimer drive;
    drive.setInterval(1000 / 30);
    QObject::connect(&drive, &QTimer::timeout, &player, &ThirdPartyPlayer::tick);
    drive.start();

    QTimer::singleShot(seconds * 1000, &app, &QCoreApplication::quit);

    say(QStringLiteral("运行 %1 秒 (Ctrl+C 提前退出)").arg(seconds));
    const int rc = app.exec();

    drive.stop();
    udp.stop();
    external.stop();
    return rc;
}

#include "main.moc"

// PlaybackDemo — 录制/回放引擎 + 完整应用骨架示例
//
// 演示内容:
//   1. RecorderEngine::start() 录制两个 .artrec 节目 (30fps, Universe 0)
//      - useExternalInput=true: 由本示例按 30fps 注入 DMX 帧 (模拟输入源)
//   2. 播放列表 (灯光文件 + 素材关联) 的内存结构
//   3. ExternalTimecodeClock 第三方 8 参数信号驱动回放
//   4. 素材变化 → 按关联表切换灯光文件 (ArtRecReader 重新打开文件)
//   5. ArtRecReader::seekToFrame 定位并读取 DMX 数据
//
// 构建 (随主工程):
//   cmake -S . -B build -DBUILD_EXAMPLES=ON
//   cmake --build build --target PlaybackDemo
// 运行:
//   build/bin/PlaybackDemo.exe [seconds]
#include <QCoreApplication>
#include <QDir>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QTemporaryDir>
#include <QTimer>
#include <QDateTime>

#include <cstdio>

#include "fileformat/ArtRecReader.h"
#include "recorder/RecorderEngine.h"
#include "sync/SyncTypes.h"
#include "sync/ISyncClock.h"
#include "sync/clocks/ExternalTimecodeClock.h"

namespace {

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

// ---------- 1) 录制一个节目 ----------
QString recordShow(const QString &filePath, quint8 level, int durationMs)
{
    RecorderEngine recorder;
    RecorderEngine::Config cfg;
    cfg.outputFilePath = filePath;
    cfg.syncSource     = RecorderEngine::SyncSource::InternalClock;
    cfg.universes      = { 0 };            // encoded universe: 0 = Universe 1
    cfg.frameRate      = 30;
    cfg.maxDurationUs  = qint64(durationMs) * 1000;
    cfg.useExternalInput = true;           // DMX 由本示例注入

    QObject::connect(&recorder, &RecorderEngine::errorOccurred,
                     [](const QString &e) { sayErr(QStringLiteral("[rec ] 错误: %1").arg(e)); });

    if (!recorder.start(cfg)) {
        sayErr(QStringLiteral("[rec ] 启动失败: %1").arg(filePath));
        return QString();
    }

    // 模拟输入源: 30fps 注入一帧 DMX (通道 1 = level)
    QTimer feeder;
    feeder.setInterval(33);
    QObject::connect(&feeder, &QTimer::timeout, &recorder, [&recorder, level]() {
        QByteArray dmx(512, char(0));
        dmx[0] = char(level);
        recorder.injectExternalInputFrame(0, dmx);
    });
    feeder.start();

    QEventLoop loop;
    qint64 totalFrames = 0;
    QObject::connect(&recorder, &RecorderEngine::recordingFinished,
                     [&](qint64 frames, qint64 /*durationUs*/) {
        totalFrames = frames;
        loop.quit();
    });
    QTimer::singleShot(durationMs + 2000, &loop, &QEventLoop::quit);   // 兜底
    loop.exec();

    feeder.stop();
    recorder.stop();

    say(QStringLiteral("[rec ] 完成: %1 (%2 帧)")
            .arg(QFileInfo(filePath).fileName()).arg(totalFrames));
    return QFile::exists(filePath) ? filePath : QString();
}

// ---------- 2) 播放列表 (灯光文件 ↔ 素材) ----------
struct Show {
    QString file;
    QString material;
    int materialIndex = -1;
    int frameRate = 30;
    qint64 totalFrames = 0;
};

// 素材匹配: 精确(索引+名称) > 名称 > 索引
int resolveShow(const QList<Show> &playlist, const QString &material, int materialIndex)
{
    for (int i = 0; i < playlist.size(); ++i) {
        const Show &s = playlist.at(i);
        if (materialIndex >= 0 && s.materialIndex == materialIndex
            && s.material.compare(material, Qt::CaseInsensitive) == 0)
            return i;
    }
    for (int i = 0; i < playlist.size(); ++i) {
        if (!material.isEmpty()
            && playlist.at(i).material.compare(material, Qt::CaseInsensitive) == 0)
            return i;
    }
    if (materialIndex >= 0) {
        for (int i = 0; i < playlist.size(); ++i)
            if (playlist.at(i).materialIndex == materialIndex) return i;
    }
    return -1;
}

// ---------- 3) 模拟第三方播放器: 8 参数时间码信号 ----------
class ThirdPartyPlayer : public QObject {
    Q_OBJECT
public:
    explicit ThirdPartyPlayer(QObject *parent = nullptr) : QObject(parent) {}

    void tick()
    {
        const int fps = 30;
        const qint64 frame = m_frame++;
        const bool clipB = (frame >= fps);   // 第 1 秒切素材

        emit timecodeFrame(QStringLiteral("host"), double(fps),
                           smpteText(frame, fps),
                           clipB ? QStringLiteral("主节目.mp4")
                                 : QStringLiteral("片头_showcase.mp4"),
                           clipB ? 3 : 2,
                           frame * 1000000LL / fps,
                           QDateTime::currentMSecsSinceEpoch(), ++m_sequence);
    }

signals:
    void timecodeFrame(const QString &role, double frameRate, const QString &timecode,
                       const QString &material, int materialIndex,
                       qint64 ptsUs, qint64 wallMsEpoch, qint64 sequence);

private:
    qint64 m_frame = 0;
    qint64 m_sequence = 0;
};

} // namespace

int main(int argc, char *argv[])
{
    QCoreApplication app(argc, argv);
    const int seconds = (argc > 1) ? QByteArray(argv[1]).toInt() : 5;

    QTemporaryDir tempDir;
    if (!tempDir.isValid()) {
        sayErr(QStringLiteral("无法创建临时目录"));
        return 1;
    }

    // ---------- 录制两个节目 ----------
    const QString fileA = recordShow(tempDir.filePath(QStringLiteral("开场灯光.artrec")), 0x11, 800);
    const QString fileB = recordShow(tempDir.filePath(QStringLiteral("主节目.artrec")), 0x22, 800);
    if (fileA.isEmpty() || fileB.isEmpty()) {
        sayErr(QStringLiteral("录制失败, 退出"));
        return 1;
    }

    // ---------- 播放列表 + 素材关联 ----------
    QList<Show> playlist;
    playlist.append({ fileA, QStringLiteral("片头_showcase.mp4"), 2, 30, 0 });
    playlist.append({ fileB, QStringLiteral("主节目.mp4"), 3, 30, 0 });

    ArtRecReader reader;
    for (Show &s : playlist) {
        if (reader.open(s.file)) {
            s.frameRate = int(reader.header().frameRate ? reader.header().frameRate : 30);
            s.totalFrames = qint64(reader.header().totalFrames);
            reader.close();
        }
        say(QStringLiteral("[list] %1 ← 素材 %2 (index=%3), %4 帧 @ %5fps")
                .arg(QFileInfo(s.file).fileName()).arg(s.material)
                .arg(s.materialIndex).arg(s.totalFrames).arg(s.frameRate));
    }

    int current = 0;
    QString currentFile;
    auto switchShow = [&](int index) {
        if (index < 0 || index >= playlist.size()) return;
        if (index == current && reader.isValid()) return;
        current = index;
        currentFile = playlist.at(index).file;
        if (!reader.open(currentFile))
            sayErr(QStringLiteral("[play] 打开失败: %1").arg(currentFile));
        say(QStringLiteral("[play] 切换节目 → %1 (素材 %2)")
                .arg(QFileInfo(currentFile).fileName()).arg(playlist.at(index).material));
    };

    // ---------- 时间码驱动回放 ----------
    ExternalTimecodeClock external;
    SyncClockConfig cfg;
    cfg.clockType = SyncClockType::ExternalTimecode;
    cfg.frameRate = 30;
    if (!external.start(cfg)) {
        sayErr(QStringLiteral("ExternalTimecodeClock 启动失败"));
        return 1;
    }

    QObject::connect(&external, &ISyncClock::materialChanged,
                     [&](const QString &material, int materialIndex) {
        const int target = resolveShow(playlist, material, materialIndex);
        if (target >= 0) switchShow(target);
    });

    QObject::connect(&external, &ISyncClock::frameTick,
                     [&](qint64 frameIndex, qint64 /*timestampUs*/) {
        if (!reader.isValid()) return;
        const Show &show = playlist.at(current);
        if (show.totalFrames <= 0) return;

        const qint64 frame = frameIndex % show.totalFrames;
        if (!reader.seekToFrame(frame)) return;

        qint64 readFrame = -1, tsUs = 0;
        QMap<int, QByteArray> universes;
        if (!reader.readNextFrame(readFrame, tsUs, universes)) return;

        if (frame % 15 == 0) {
            const QByteArray dmx = universes.value(0);
            say(QStringLiteral("[play] frame=%1 ch1=0x%2 (%3)")
                    .arg(readFrame)
                    .arg(dmx.isEmpty() ? 0 : quint8(dmx.at(0)), 2, 16, QLatin1Char('0'))
                    .arg(QFileInfo(currentFile).fileName()));
        }
    });

    // 第三方信号直连 (真实宿主中 player 为播放器组件)
    ThirdPartyPlayer player;
    QObject::connect(&player, &ThirdPartyPlayer::timecodeFrame,
                     &external, &ExternalTimecodeClock::submit);

    switchShow(0);

    QTimer drive;
    drive.setInterval(1000 / 30);
    QObject::connect(&drive, &QTimer::timeout, &player, &ThirdPartyPlayer::tick);
    drive.start();

    QTimer::singleShot(seconds * 1000, &app, &QCoreApplication::quit);
    say(QStringLiteral("回放 %1 秒 (Ctrl+C 提前退出)").arg(seconds));
    const int rc = app.exec();

    drive.stop();
    reader.close();
    external.stop();
    return rc;
}

#include "main.moc"

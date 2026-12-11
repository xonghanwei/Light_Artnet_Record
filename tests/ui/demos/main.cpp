// main.cpp — ArtNet Recorder SCADA 功能测试面板入口
#include <QApplication>
#include <QScreen>
#include "ArtNetRecorderMainWindow.h"

int main(int argc, char *argv[]) {
    QApplication app(argc, argv);
    QApplication::setApplicationName("Light Artnet Record — SCADA 功能测试面板");
    QApplication::setApplicationVersion("1.0.0");

    ArtNetRecorderMainWindow w;
    // 小屏幕 (如 RK3576 DSI 1280x800) 默认最大化, 避免 1500x900 窗口超出屏幕
    const QRect avail = QGuiApplication::primaryScreen()->availableGeometry();
    if (avail.width() < 1500 || avail.height() < 900)
        w.showMaximized();
    else
        w.show();

    return app.exec();
}

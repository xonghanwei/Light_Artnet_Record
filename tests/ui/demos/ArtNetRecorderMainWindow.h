// ArtNetRecorderMainWindow.h — ArtNet 录制器全功能 SCADA 面板
// 左侧导航 + 右侧卡片栅格, 集成 RecorderEngine / ISyncClock / ArtNetReceiver /
// OutputManager / ArtRecReader / ProtocolFactory (Source/Sink) 等全部生产模块
#ifndef ARTNET_RECORDER_MAIN_WINDOW_H
#define ARTNET_RECORDER_MAIN_WINDOW_H

#include "../base/TestWindowBase.h"
#include "DmxChannelBars.h"

class MediaPlayerPanel;

// 生产类
#include "recorder/RecorderEngine.h"
#include "sync/ISyncClock.h"
#include "sync/SyncClockFactory.h"
#include "sync/SyncTypes.h"
#include "output/OutputManager.h"
#include "fileformat/ArtRecReader.h"
#include "fileformat/ArtRecWriter.h"
#include "protocol/ProtocolFactory.h"
#include "protocol/IProtocolSource.h"
#include "protocol/IProtocolSink.h"
#include "protocol/ProtocolTypes.h"

// UI 控件
#include <QListWidget>
#include <QStackedWidget>
#include <QFrame>
#include <QLabel>
#include <QSpinBox>
#include <QComboBox>
#include <QLineEdit>
#include <QPushButton>
#include <QCheckBox>
#include <QRadioButton>
#include <QButtonGroup>
#include <QFileDialog>
#include <QFileInfo>
#include <QTableWidget>
#include <QHeaderView>
#include <QHBoxLayout>
#include <QVBoxLayout>
#include <QGridLayout>
#include <QFormLayout>
#include <QDateTime>
#include <QElapsedTimer>
#include <QTimer>
#include <QGroupBox>
#include <QTabWidget>
#include <QMap>
#include <QHash>
#include <QVector>
#include <functional>

class QSerialPort;
class QUdpSocket;
class ArtNetCdcBridge;
class ArtRecPacketRecorder;
#include "output/Dmx512Sender.h"
class NpuSource;

// 协议输入/输出页面共享的 tab 数据结构
struct ProtocolInputTab {
    ProtocolType type;
    QString key;                       // "artnet" / "npu" / "dmx512" / "sacn" / "artrecfile"
    IProtocolSource *source = nullptr;

    // UI 控件 (参数配置)
    QRadioButton *radioRecSource = nullptr;  // "录制输入源"单选钮 (参数卡顶部, 选择入口)
    QLineEdit *editBindAddr = nullptr;
    QSpinBox  *spinPort     = nullptr;
    QLineEdit *editSerialPort = nullptr;
    QLineEdit *editFilePath = nullptr;
    QPushButton *btnBrowseFile = nullptr;
    QCheckBox *chkLoop      = nullptr;
    QDoubleSpinBox *spinSpeed = nullptr;
    QSpinBox  *spinUniverse = nullptr;   // sACN: Universe (1-63999)
    QSpinBox  *spinPriority = nullptr;   // sACN: 优先级过滤 (0=全部)

    // 实时显示控件
    QLabel *lblStatus    = nullptr;
    QLabel *lblFrameCount= nullptr;
    QLabel *lblUniverse  = nullptr;
    QLabel *lblTs        = nullptr;
    QLabel *lblDataHex   = nullptr;
    QLabel *lblExtra     = nullptr;      // 附加统计 (sACN: 来源 CID)

    // 通道电平柱状图 (实时数据可视化)
    DmxChannelBars *bars = nullptr;
    QLabel *lblChanInfo  = nullptr;   // 域/子网/Universe/帧率/总帧/时间码
    double fps = 0.0;
    qint64 firstTsUs = 0;
    qint64 lastTsUs  = 0;

    // 操作按钮
    QPushButton *btnStart = nullptr;
    QPushButton *btnStop  = nullptr;

    quint64 frameCount = 0;
};

struct ProtocolOutputTab {
    ProtocolType type;
    QString key;
    IProtocolSink *sink = nullptr;

    // UI 控件 (目标配置)
    QRadioButton *radioFwdSource = nullptr;  // "转发输出源"单选钮 (参数卡顶部, 选择入口)
    QLineEdit *editRemoteAddr = nullptr;
    QSpinBox  *spinRemotePort = nullptr;
    QLineEdit *editSerialPort = nullptr;
    QSpinBox  *spinUniverse   = nullptr;  // sACN: 输出 Universe
    QSpinBox  *spinPriority   = nullptr;  // sACN: 优先级 (0-200)
    // Art-Net 多目标转发列表 (仅 Art-Net tab): ip+端口; 录制转发时映射为引擎
    // cfg.outputTargets 逐目标发送; 空列表回落当前"目标 IP/端口"单目标 (UI 层转发)
    QTableWidget *tblTargets = nullptr;
    QList<QPair<QString, int>> targets;

    // DMX512 tab 专用: 多串口输出行 (域段分割, 每 COM 口 1 个 Universe; editSerialPort 恒为 null)
    QSpinBox *spinDmxCount = nullptr;     // 输出端口数量 1-8
    QWidget  *dmxRowsHost  = nullptr;     // 行容器 (rebuildDmxPortRows 按数量增删行)
    QList<QCheckBox*>  dmxEnables{};        // 每行: dmx512 输出使能开关
    QList<QComboBox*>  dmxPortCombos{};     // 每行: 可编辑串口下拉 (输入过滤 + 跨行去重)
    QList<QSpinBox*>   dmxUniverseSpins{};  // 每行: 域编号 0-65535 (默认=行序号)

    // 实时显示控件
    QLabel *lblStatus     = nullptr;
    QLabel *lblSentCount  = nullptr;
    QLabel *lblTarget     = nullptr;

    // 最近一次发送帧的通道电平
    DmxChannelBars *bars = nullptr;
    QLabel *lblChanInfo  = nullptr;   // 域/子网/Universe/帧率/总帧/时间码
    qint64 firstTsUs = 0;
    qint64 lastTsUs  = 0;

    // 操作按钮
    QPushButton *btnStart = nullptr;
    QPushButton *btnStop  = nullptr;

    quint64 sentCount = 0;

    quint16 lastUniverse = 0;      // 最近一次发送的 Universe (仪表盘输出源卡显示)
    QByteArray lastData;           // 最近一次发送帧 DMX 数据 (仪表盘数据预览)
};

// ===== 网络协议收发测试页 (Art-Net / NPU) 共享数据结构 =====
struct NetTestPage {
    ProtocolType type = ProtocolType::ArtNet;

    // 目标与参数
    QLineEdit   *editTargetIp  = nullptr;
    QSpinBox    *spinTargetPort= nullptr;
    QSpinBox    *spinListenPort= nullptr;   // 接收测试绑定的本地端口 (回环时可与目标端口不同)
    QSpinBox    *spinUniverse  = nullptr;
    QSpinBox    *spinUniverseCount = nullptr;  // 连续发送域数量 1..8 (自起始域)
    QSpinBox    *spinPriority  = nullptr;   // sACN 优先级
    QSpinBox    *spinFrameRate = nullptr;
    QComboBox   *cmbMode       = nullptr;   // 恒值 / 单通道扫描 / 逐通道走灯
    QSpinBox    *spinChannel   = nullptr;
    QSpinBox    *spinLevel     = nullptr;
    QSpinBox    *spinStepMs    = nullptr;

    // 数据送入实时监视页
    QCheckBox   *chkFeedOut    = nullptr;
    QCheckBox   *chkFeedIn     = nullptr;

    // 按钮与状态
    QPushButton *btnTx         = nullptr;
    QPushButton *btnRx         = nullptr;
    QPushButton *btnLoop       = nullptr;   // 一键回环: 目标指向本机接收端口, 同时收+发
    QLabel      *lblState      = nullptr;

    // 结果卡
    QLabel      *lblTxFrames   = nullptr;
    QLabel      *lblRxFrames   = nullptr;
    QLabel      *lblMismatch   = nullptr;
    QLabel      *lblInterval   = nullptr;
    QLabel      *lblRate       = nullptr;
    QLabel      *lblVerdict    = nullptr;   // 回环自动判定结果
    qint64       loopStartMs   = 0;         // 收发同时运行的起始时刻
    int          verdictState  = 0;         // 0 未运行 / 1 采集 / 2 通过 / 3 失败

    // 运行时
    QUdpSocket  *txSocket      = nullptr;
    QUdpSocket  *rxSocket      = nullptr;
    int          txTaskId      = -1;       // 调度器流任务 id (周期发送帧)
    int          statTaskId    = -1;       // 调度器统计任务 id (300ms 刷新)
    QByteArray   txBuf;                    // 当前发送的 512 通道
    QByteArray   rxAccum;                  // 接收累积缓冲
    QByteArray   cid;                      // sACN 源 CID
    quint64      txCount       = 0;
    quint64      rxCount       = 0;
    quint64      mismatch      = 0;
    qint64       lastRxUs      = 0;
    qint64       intervalUs    = 0;
    qint64       lastStepMs    = 0;
    int          scanCh        = 0;
    int          ramp          = 0;
    bool         rampUp        = true;
    quint16      lastUniverse  = 0;
    bool         rxTestMode    = false;
};

class ArtNetRecorderMainWindow : public TestWindowBase {
    Q_OBJECT
public:
    explicit ArtNetRecorderMainWindow(QWidget *parent = nullptr);
    ~ArtNetRecorderMainWindow() override;

protected:
    void setupContent() override;

private slots:
    void onNavChanged(int row);
    void onClockTick(qint64 frameIdx, qint64 tsUs);
    void onEngineStateChanged(RecordState state);
    void onEngineFrameRecorded(qint64 frameIdx, qint64 tsUs);
    void onEngineFinished(qint64 frames, qint64 durationUs);
    void onEngineError(const QString &err);
    // onArtNetDmxReceived 已删除: 引擎内置接收器不再用于 UI 录制,
    // 输入源实时显示统一走 onInputSourceFrame (输入数据页 IProtocolSource 桥接)
    void onClockLooped(int cnt);

    void onStartClicked() override;
    void onStopClicked() override;
    void onResetClicked() override;
    // 仪表盘"开始录制/停止录制" → RecorderEngine 生产录制管线
    void onRecordStartClicked();
    void onRecordStopClicked();
    void onBtnOpenFileClicked();

    void tickUpdate();
    void updateNavIndicators();

    // ===== 协议输入页面槽 =====
    void onInputTabFrameReceived(ProtocolInputTab *tab, const LightFrame &frame);
    void onInputTabStatusChanged(ProtocolInputTab *tab, const QString &s);
    void onInputTabError(ProtocolInputTab *tab, const QString &e);

    // ===== 协议输出页面槽 =====
    void onOutputTabFrameSent(ProtocolOutputTab *tab, quint16 universe, quint64 count);
    void onOutputTabStarted(ProtocolOutputTab *tab, const QString &info);
    void onOutputTabStopped(ProtocolOutputTab *tab);
    void onOutputTabError(ProtocolOutputTab *tab, const QString &e);

private:
    // ===== 生产对象 =====
    RecorderEngine *m_engine  = nullptr;
    ISyncClock     *m_clock   = nullptr;
    OutputManager  *m_outputMgr = nullptr;

    // ===== 左侧导航 =====
    QListWidget   *m_navList   = nullptr;
    QStringList    m_navBaseTexts;      // 导航原始文本 (用于附加运行标记)
    QStackedWidget *m_stack   = nullptr;

    // ===== 页面 1: 录制仪表盘 =====
    QWidget *buildPageDashboard();
    // 录制引擎卡片: 输出文件 + Universe 列表 (开始/停止复用基类 m_btnStart/m_btnStop)
    QLineEdit *m_editRecFile     = nullptr;
    QLineEdit *m_editRecUniverse = nullptr;
    // "时间码源配置"卡自身的启停按钮 (从局部变量提升为成员, 供启停流程切换可用性)
    QPushButton *m_btnClkStart = nullptr;
    QPushButton *m_btnClkStop  = nullptr;
    QLabel *m_lblClockRecInfo  = nullptr;   // "时间码源配置"卡的录制状态回显 (与仪表盘共用引擎状态)
    QLabel *m_lblEngineState   = nullptr;
    QLabel *m_lblRecordFrames  = nullptr;
    QLabel *m_lblRecordSecs    = nullptr;
    // 时间码/帧率/帧序号大数字显示卡已移除 (信息与录制引擎卡/时间码源配置卡重复)
    QLabel *m_lblArtNetStatus  = nullptr;
    QLabel *m_lblArtNetPort    = nullptr;
    QLabel *m_lblArtNetPkts    = nullptr;
    QLabel *m_lblLastUniverse  = nullptr;
    QLabel *m_lblLastUniverseData = nullptr;
    QLabel *m_lblOutputStatus  = nullptr;
    QLabel    *m_lblFwdSent   = nullptr;
    // ===== 仪表盘: 输入源 (下拉+接收控制) / 输出源 (单选卡) =====
    // 输入源选择双入口: "输入数据"页各 tab 顶部"录制输入源"单选钮 + 仪表盘卡下拉
    // (同一状态双向同步; 统一路径: 全部走输入页已启动的 IProtocolSource, 经
    //  injectExternalInputFrame 注入引擎); m_grpInputSel 收纳各 tab 单选钮共享状态
    QButtonGroup *m_grpInputSel = nullptr;   // 非独占组 (手动互斥, 支持再次点击取消选择)
    QComboBox *m_cmbInputSrc = nullptr;      // 仪表盘输入源卡: 输入源下拉单选 (与输入页单选钮双向同步)
    QPushButton *m_btnInputStart = nullptr;  // "开始接收" → 映射输入数据页选定 tab 的启动按钮
    QPushButton *m_btnInputStop  = nullptr;  // "停止" → 映射输入数据页选定 tab 的停止按钮
    // 输出源: 选择入口已移至"输出数据"页各卡片顶部的"转发输出源"单选钮
    // (镜像输入源模式: 非独占组 + 手动互斥); 显式"无输出 (仅录制)"选项与 tab 同组
    // (id=-1, 组内恒有选中: 取消 tab 选择自动回落无输出); 仪表盘卡下拉双入口同步
    QButtonGroup *m_grpOutputSel = nullptr;  // 非独占组 (手动管理互斥, 支持取消选择)
    QRadioButton *m_rbNoOutput = nullptr;    // "无输出 (仅录制)" (输出页 tab 上方小条, id=-1)
    QComboBox *m_cmbOutputSrc = nullptr;     // 仪表盘输出源卡: 转发目标下拉单选 (与输出页单选钮双向同步)
    QPushButton *m_btnOutputStart = nullptr; // "启动输出" → 映射输出数据页选定 tab 的启动按钮
    QPushButton *m_btnOutputStop  = nullptr; // "停止" → 映射输出数据页选定 tab 的停止按钮
    QLabel *m_lblOutPort = nullptr;          // 输出源卡: 端口/通道 (串口 或 目标IP:端口)
    QLabel *m_lblOutLastUniverse = nullptr;  // 输出源卡: 最近发送 Universe
    QLabel *m_lblOutDataHex = nullptr;       // 输出源卡: 最近发送帧前 16 字节 HEX 预览
    // ===== 仪表盘: 文件重演卡 =====
    QLineEdit *m_editReplayFile = nullptr;   // 重演文件 (.artrec) 路径
    QPushButton *m_btnReplayBrowse = nullptr; // 重演文件"浏览…" (重演中随配置一同锁定)
    QComboBox *m_cmbReplayOut = nullptr;     // 重演输出 (无/Art-Net/NPU/DMX512/sACN)
    QLineEdit *m_editReplayUniverse = nullptr; // 重演域列表 (逗号分隔, 空=文件全部域)
    QPushButton *m_btnReplayStart = nullptr; // 开始重演
    QPushButton *m_btnReplayStop  = nullptr; // 停止重演
    ProtocolOutputTab *m_replayOutTab = nullptr; // 重演发送目标 tab (nullptr=仅显示不发送)
    QList<quint16> m_replayUniFilter;        // 重演域过滤 (空=不过滤)
    bool m_replayBuiltinActive = false;      // 内建时钟模式重演进行中
    QCheckBox   *m_chkReplayExtClock = nullptr; // "采用当前时间源" (勾选=时间码步进, 否则内建时钟)
    QCheckBox   *m_chkReplayLiveOut  = nullptr; // "实时数据输出" (播放帧写入"实时输出"页, 与重演输出无关)
    QCheckBox   *m_chkReplayLiveIn   = nullptr; // "实时输入数据" (勾选: 重演帧同时写入"实时输入"页, 文件当输入源)
    ArtRecReader m_replayReader;             // "当前时间源"模式读取器 (内建时钟模式走输入页 ArtRecFile 源)
    bool m_replayExtActive = false;          // 时间源模式重演进行中 (onClockTick 驱动)
    qint64 m_replayExtFrame = -1;            // 时间源模式当前文件帧号 (进度回显)
    ProtocolType m_replayPrevOutSrc = ProtocolType::Unknown; // 重演开始前输出源选择 (停止重演时恢复)
    bool m_replayOutFollowed = false;       // 重演已开始且输出源已跟随 (结束统一恢复的触发标记)
    qint64 m_replayTsUs = -1;                // 重演当前时间戳 (SMPTE 显示)
    qint64 m_replayFrameIdx = -1;            // 重演当前帧序号 (显示)
    QLabel *m_lblReplayState = nullptr;      // 重演状态 badge (空闲/重演中)
    QLabel *m_lblReplayInfo  = nullptr;      // 重演进度信息 (帧号/fps)
    QLabel *m_lblReplayTs    = nullptr;      // 重演 SMPTE 时间码
    QLabel *m_lblReplayFrame = nullptr;      // 重演帧序号
    QLabel *m_lblReplayFileInfo = nullptr;   // 重演文件信息 (帧率/时长/总帧数, 选中文件后回显)
    void refreshReplayFileInfo();            // 读取 .artrec 头刷新文件信息行
    void replayExtStep(qint64 tsUs);         // 每个时间码 tick 推进一帧喂给 ArtRecFile 输入 tab
    void refreshReplayUi();                  // 重演按钮可用性 + 状态回显同步 (含内建模式播完自动复位)
    // 重演专用时钟: 勾选"采用当前时间源"但时间源未运行时, 按重演文件帧率逐帧推进重演
    // (不启动录制 — 时间码源配置卡按键 = 录制一体, 代点会引入输出文件/输入源等无关校验)
    QTimer *m_replayClockTimer = nullptr;
    qint64  m_replayClockFrame = 0;
    int     m_replayClockFps   = 30;
    void startReplayOwnClock();
    void stopReplayOwnClock();
    // 桥接状态: 每 Universe 最新帧缓存 (转发取样) + 外部输入统计
    QHash<quint16, QByteArray> m_recInputCache;
    QList<quint16> m_recUniverses;          // 本次录制的 Universe 列表 (转发过滤)
    quint64 m_extInputPktCount = 0;         // 外部输入源帧计数 (仪表盘信息行显示)
    ProtocolOutputTab *m_recFwdTab = nullptr;  // 录制中选定的输出 Tab (nullptr=不转发)
    bool    m_fwdSinkAutoStarted = false;   // Sink 由录制自动启动 → 停录时停掉 (手动启动的不动)
    bool    m_fwdEngineMode = false;        // Art-Net 多目标: 引擎侧 OutputManager 转发 (非 UI 层单 Sink)
    quint64 m_fwdSentCount = 0;             // 本次录制已转发包数
    ProtocolType selectedInputSource() const;    // Unknown = 未选择 (选择入口在输入页各卡片)
    ProtocolType selectedOutputSource() const;   // Unknown = 无输出 (仅录制, 不转发)
    void addFwdSourceRadio(ProtocolOutputTab *data, QFormLayout *form); // 参数卡顶部"转发输出源"单选钮
    void addOutputBlackoutRow(ProtocolOutputTab *data, QFormLayout *form); // 输出 tab 参数卡"黑场"按钮行
    void outputBlackout(ProtocolOutputTab *data);                      // 黑场: 经运行中输出接口发 512 通道全 0
    void appendArtNetTargetRow(ProtocolOutputTab *tab, int idx);        // 目标列表新增一行 (#序号|ip:port|0)
    void refreshArtNetTargetsSent();                                    // 录制中刷新目标列表"已发送"列
    void onFwdSourceRadioClicked(ProtocolType type);                 // 选中/取消选择转发目标 (取消→回落无输出)
    void onNoOutputRadioClicked();                                   // 选中"无输出 (仅录制)"
    void applyOutputSourceSelection();                               // 三态禁用规则统一应用
    void setSelectedOutputSource(ProtocolType type);                 // 程序化换输出源 (重演联动: 选中/回落"无输出")
    void addRecSourceRadio(ProtocolInputTab *data, QFormLayout *form); // 参数卡顶部"录制输入源"单选钮
    void onInputSourceRadioClicked(ProtocolType type);                 // 选中/取消选择输入源
    void applyInputSourceSelection();                                  // 三态禁用规则统一应用
    void refreshInputSourceStatus();             // 输入源选择/状态变化时刷新信息行
    void refreshOutputSourceStatus();            // 输出源选择变化时刷新状态行
    void noteOutputSentFrame(ProtocolOutputTab *tab, quint16 universe,
                             const QByteArray &dmx); // 记录最近发送帧 → 仪表盘输出源卡信息行
    void onInputSourceFrame(ProtocolType type, const LightFrame &f); // 选定外部输入源帧桥接
    void forwardRecordedFrame(qint64 frameIndex, qint64 timestampUs);// 每录制帧转发最新帧给选定 Sink

    // ===== 页面 2: 时间码源 =====
    void integrateClockCards(QGridLayout *root);  // 时间码源卡片并入仪表盘栅格 (原独立页已合并, 仅布局调整)
    QComboBox *m_cmbClockType  = nullptr;
    QSpinBox  *m_spinFps       = nullptr;
    // 仪表盘"录制引擎"卡的 Art-Net 接收端口/绑定地址行已删除:
    // UI 录制输入统一走"输入数据"页源 (含 Art-Net), 接收参数由该页 Art-Net tab 承担

    // 时间码源只能单选: 按当前源显示对应的配置组
    // (ArtNet TimeCode / Timecode File 源已从 UI 移除; MIDI 源仅输入/输出端口两项)
    QWidget   *m_grpClockTimer  = nullptr;   // Internal Timer: 帧率 (唯一可手动设置帧率的源)
    QWidget   *m_grpClockMidi   = nullptr;   // MIDI Time Code: 输入端口 + 同步输出端口
    QComboBox *m_cmbMidiIn      = nullptr;   // MIDI 输入端口 (WinMM 枚举)
    QComboBox *m_cmbMidiOut     = nullptr;   // MIDI 输出端口 (同步输出转发目标)
    QCheckBox *m_chkMidiThru    = nullptr;   // "同步输出" 勾选: MTC 原样转发到输出端口
    // 音视频时间码源: 媒体文件行 (单向同步: 本页路径确定 → 播放器跟随加载; 播放器"打开"不回写本页)
    QWidget   *m_grpClockFile   = nullptr;
    QLineEdit *m_editMediaFile  = nullptr;   // 时间码源媒体文件路径
    QPushButton *m_btnBrowseMedia = nullptr; // 浏览按钮 (按当前类型过滤)
    void updateClockConfigRows();
    void syncMediaFileToPlayer();   // 单向同步: 时间码源"媒体文件"确定 → 播放器加载同一文件

    // ---- 配置文件 (ui_config.json, 与 exe 同目录) ----
    QString uiConfigPath() const;
    void loadUiConfig();
    void saveUiConfig();
    void closeEvent(QCloseEvent *ev) override;   // 关窗时自动保存配置

    // 仪表盘"实时时间码显示"大数字卡片 (纯显示, 由时钟 tick / 引擎节拍驱动)
    QLabel *m_lblClockBigTs    = nullptr;   // 时间戳 (us)
    QLabel *m_lblClockBigFrame = nullptr;   // 帧序号
    QLabel *m_lblClockBigTc    = nullptr;   // SMPTE 时间码 (由 tsUs+帧率换算)
    QLabel *m_lblClockBigFps   = nullptr;   // 实际帧率
    QLabel *m_lblClockBigType  = nullptr;   // 时间码源类型名 (badge)
    QLabel *m_lblClockBigState = nullptr;   // 录制状态 (badge, 随 onEngineStateChanged)
    void updateClockDisplay(qint64 tsUs, qint64 frameIdx, int fps,
                            SyncClockType type = SyncClockType::Unknown);

    // ---- 音视频时间码: 媒体播放器 (仪表盘列3, 录制启停联动) + 音频波形 ----
    QWidget *m_grpMediaPlayer = nullptr;
    MediaPlayerPanel *m_mediaPlayer = nullptr;

    // ===== 页面: sACN / RDM 测试 =====
    QWidget *buildPageRdmTest();
    void startRdmTestRx();
    void stopRdmTestRx();
    void sendRdmTestRequest(bool discovery);
    void onRdmTestRx();
    void updateRdmTestStats();

    NetTestPage *m_sacnTest = nullptr;

    QLineEdit   *m_rdmTestIp        = nullptr;
    QSpinBox    *m_rdmTestPort      = nullptr;
    QPushButton *m_btnRdmListen     = nullptr;
    QPushButton *m_btnRdmDisc       = nullptr;
    QPushButton *m_btnRdmGetInfo    = nullptr;
    QLabel      *m_lblRdmState      = nullptr;
    QLabel      *m_lblRdmTxCount    = nullptr;
    QLabel      *m_lblRdmRxCount    = nullptr;
    QLabel      *m_lblRdmInterval   = nullptr;
    QLabel      *m_lblRdmSrcUid     = nullptr;
    QLabel      *m_lblRdmHex        = nullptr;
    QUdpSocket  *m_rdmTestTxSock    = nullptr;
    QUdpSocket  *m_rdmTestRxSock    = nullptr;
    quint64      m_rdmTxCount       = 0;
    quint64      m_rdmRxCount       = 0;
    quint64      m_rdmOtherCount    = 0;
    qint64       m_rdmLastReqUs     = 0;
    qint64       m_rdmRespIntervalUs= 0;
    bool         m_rdmListening     = false;
    QByteArray   m_rdmLastPayload;

    // ---- RDM 设备管理扩展: 发现 / 改地址 / 故障查询 (ArtRDM 0x6000) ----
    QTableWidget *m_tblRdmDevices   = nullptr;   // 发现的灯具列表
    QLabel      *m_lblRdmDevCount   = nullptr;
    QComboBox   *m_cmbRdmUid        = nullptr;   // 选中灯具 UID
    QSpinBox    *m_spinRdmAddr      = nullptr;   // 新 DMX 地址
    QPushButton *m_btnRdmScan       = nullptr;
    QPushButton *m_btnRdmSetAddr    = nullptr;
    QPushButton *m_btnRdmStatus     = nullptr;
    QPushButton *m_btnRdmStatusAll  = nullptr;
    QLabel      *m_lblRdmOpResult   = nullptr;
    QTimer      *m_rdmDiscTimer     = nullptr;   // 发现二分搜索步进
    QTimer      *m_rdmQueryTimer    = nullptr;   // 逐设备查询步进

    struct RdmUidRange { quint64 lower; quint64 upper; };
    QVector<RdmUidRange> m_rdmDiscStack;         // 待搜索 UID 区间栈
    QVector<quint64>     m_rdmDiscHits;          // 本轮 DISC 响应命中 UID
    QVector<quint64>     m_rdmFoundUids;         // 已确认设备 UID
    quint64 m_rdmDiscLower = 0;                  // 当前查询区间下界
    quint64 m_rdmDiscUpper = 0;                  // 当前查询区间上界
    int     m_rdmDiscSends = 0;                  // 本轮已发送 DISC 请求数
    bool    m_rdmDiscRunning = false;

    struct RdmQueryJob { quint64 uid; quint16 pid; };
    QVector<RdmQueryJob> m_rdmQueryQueue;        // 待执行的 GET 请求队列
    quint8  m_rdmTransaction = 0;                // 事务号 (0..255 循环)

    bool   ensureRdmTxSock();                    // 懒创建发送 socket
    void   rdmSendRequest(quint64 destUid, quint8 cc, quint16 pid,
                          const QByteArray &params = QByteArray());
    void   rdmStartDiscovery();                  // 开始二分发现
    void   rdmDiscoveryStep();                   // 一步: 发送/判定/分裂
    void   rdmFinishDiscovery();                 // 发现结束: 填表+排队查询
    void   rdmEnqueueQueries(quint64 uid, const QVector<quint16> &pids);
    void   rdmQueryStep();                       // 执行队列中下一个 GET
    void   rdmHandleResponse(const uchar *r, int payloadSize); // 解析应答并更新表
    void   rdmRefreshUidCombo();
    int    rdmDeviceRow(quint64 uid) const;      // UID → 表行号
    static QString rdmUidStr(quint64 uid);       // 48bit UID → "xx:xx:.."
    static quint64 rdmParseUid(const uchar *p);  // 6 字节 → 48bit UID

    // ---- RDM 串口传输 (DMX512 线 E1.20 格式, 半双工) ----
    void   onRdmSerialRx();                      // 串口收包组帧 → 归一化后统一处理
    void   rdmProcessResponse(const uchar *r, int size); // ArtRDM 布局应答统一处理
    bool   rdmSerialOpen();                       // 按当前选择打开 RDM 串口 (读写)
    void   refreshRdmSerialPorts();               // 刷新串口下拉

    // ---- RDM 接收测试 (模拟灯具应答器: 被动收请求并自动应答) ----
    void   startRdmResponder();
    void   stopRdmResponder();
    void   onRdmReqRx();                          // UDP: 接收 ArtRDM 请求
    bool   rdmHandleRequest(const uchar *r, int size, bool viaSerial,
                           const QHostAddress &peer);  // 解析请求+自动应答, 返回是否已处理
    QByteArray rdmFixtureResponse(quint8 cc, quint16 pid, const QByteArray &params,
                                  quint64 destUid, quint8 txn, quint8 sub); // ArtRDM 布局应答
    static QByteArray rdmWireFrame(quint8 startCode, quint64 destUid, quint64 srcUid,
                                   quint8 cc, quint16 pid, const QByteArray &params); // E1.20 线上帧
    quint64 rdmFixtureUid() const;                // 解析模拟灯具 UID 输入
    static void rdmMaskedUid(quint64 uid, uchar *out12); // UID → 12 字节奇偶掩码

    QComboBox    *m_cmbRdmTransport = nullptr;   // 0=ArtRDM UDP / 1=DMX512 串口
    QComboBox    *m_cmbRdmSerial    = nullptr;   // RDM 串口选择
    QPushButton  *m_btnRdmSerialRefresh = nullptr;
    Dmx512Sender *m_rdmSerialSender = nullptr;   // 串口传输实例 (读写模式)
    QByteArray    m_rdmRxAccum;                  // 串口接收组帧缓冲

    QUdpSocket   *m_rdmReqSock = nullptr;        // 应答器监听 socket
    bool          m_rdmRespActive = false;       // 应答器运行中
    quint64       m_rdmReqCount = 0;             // 收到请求数
    quint64       m_rdmRespSent = 0;             // 自动应答数
    QSpinBox     *m_spinRdmRespPort = nullptr;   // 应答器监听端口
    QLineEdit    *m_editRdmFixUid = nullptr;     // 模拟灯具 UID (hex)
    QSpinBox     *m_spinRdmFixAddr = nullptr;    // 模拟灯具 DMX 地址
    QPushButton  *m_btnRdmResp = nullptr;
    QLabel       *m_lblRdmRespState = nullptr;
    QLabel       *m_lblRdmReqCount = nullptr;
    QLabel       *m_lblRdmRespSent = nullptr;
    QLabel       *m_lblRdmReqInfo = nullptr;
    QLabel       *m_lblRdmReqHex = nullptr;

    // ===== 页面: Art-Net / NPU 收发测试 =====
    QWidget *buildPageNetTest(ProtocolType type);
    void startNetTestTx(NetTestPage *p);
    void stopNetTestTx(NetTestPage *p);
    void startNetTestRx(NetTestPage *p);
    void stopNetTestRx(NetTestPage *p);
    void writeNetTestFrame(NetTestPage *p);
    void onNetTestRx(NetTestPage *p);
    void updateNetTestStats(NetTestPage *p);

    NetTestPage *m_artnetTest = nullptr;
    NetTestPage *m_npuTest    = nullptr;

    // ===== 页面: DMX512 专项测试 (环回 / 时序 / 走灯) =====
    QWidget *buildPageDmxTest();
    void refreshDmxTestPorts();
    void startDmxTestTx();
    void stopDmxTestTx();
    void startDmxRxTest();
    void stopDmxRxTest();
    void writeDmxTestFrame();
    void onDmxTestRxData();
    void updateDmxTestStats();

    QComboBox   *m_dmxTxPort     = nullptr;
    QComboBox   *m_dmxRxPort     = nullptr;
    QSpinBox    *m_dmxFrameRate  = nullptr;
    QComboBox   *m_dmxMode       = nullptr;   // 恒值 / 单通道扫描 / 逐通道走灯
    QComboBox   *m_dmxBreakMode  = nullptr;   // Break 方式: 串口Break / 波特率模拟 / 无 (仅发送端)
    QSpinBox    *m_dmxChannel    = nullptr;   // 1-512
    QSpinBox    *m_dmxLevel      = nullptr;   // 0-255
    QSpinBox    *m_dmxStepMs     = nullptr;   // 走灯步进间隔
    QCheckBox   *m_dmxFeedOut    = nullptr;   // 发送数据送入实时输出页
    QCheckBox   *m_dmxFeedIn     = nullptr;   // 接收数据送入实时输入页
    QCheckBox   *m_dmxLoopbackSim = nullptr;  // 软件环回模拟 (无硬件环回时)
    QPushButton *m_btnDmxTx      = nullptr;
    QPushButton *m_btnDmxRxTest  = nullptr;   // 独立接收测试 (只收不发)
    bool         m_dmxRxTestMode = false;
    QLabel      *m_lblDmxState   = nullptr;
    QLabel      *m_lblDmxTxFrames = nullptr;
    QLabel      *m_lblDmxRxFrames = nullptr;
    QLabel      *m_lblDmxMismatch = nullptr;
    QLabel      *m_lblDmxInterval = nullptr;
    QLabel      *m_lblDmxRate     = nullptr;
    QLabel      *m_lblDmxHex      = nullptr;   // 最近接收原始字节 (HEX 诊断)
    QLabel      *m_lblDmxTxBytes  = nullptr;   // 实际写入串口的字节数
    QSerialPort *m_dmxTxSerial   = nullptr;
    QSerialPort *m_dmxRxSerial   = nullptr;
    int          m_dmxTxTaskId   = -1;      // 调度器流任务 id (周期发送 DMX 帧)
    QByteArray   m_dmxTxBuf;               // 当前发送的 512 通道
    QByteArray   m_dmxRxAccum;             // 接收累积缓冲
    QByteArray   m_dmxRxRaw;               // 最近 64 字节原始接收 (诊断用)
    quint64      m_dmxTxCount    = 0;
    quint64      m_dmxTxBytes    = 0;
    quint64      m_dmxRxCount    = 0;
    quint64      m_dmxMismatch   = 0;
    qint64       m_dmxLastRxUs   = 0;
    qint64       m_dmxIntervalUs = 0;
    // —— 帧头判定: 0x00 + 字节到达间隔 (DMX Break ≥88µs 原理) ——
    // Qt 串口拿不到逐字节时间戳, 用 readyRead 块到达间隔近似:
    // 帧内块间隔 ~2.8ms (USB 包), 帧间空闲 ~10.7ms (30fps 节拍 − 22.6ms 帧时间)
    bool          m_dmxRxLocked    = false;  // 已按帧头 0x00 锁定 513 字节相位
    qint64        m_dmxRxLastGapUs = 0;      // 最近一次块到达间隔 (µs, 黑匣子诊断)
    qint64        m_dmxRxLastChunkUs = -1;   // 上一块到达时刻 (µs); -1 = 无
    QElapsedTimer m_dmxRxClock;              // 块间隔微秒时钟 (接收测试启动时重启)
    qint64       m_dmxLastStepMs = 0;
    int          m_dmxScanCh     = 0;
    int          m_dmxRamp       = 0;
    bool         m_dmxRampUp     = true;

    // ===== 页面: Art-Net → DMX512 转换测试 (最多 8 路串口输出) =====
    QWidget *buildPageArtToDmx();
    void refreshArtToDmxPorts();
    void autoConfigBridgeRows();          // 自动把可用串口映射为 Universe 0..N-1 串口段
    void startArtToDmx();
    void stopArtToDmx();
    void onArtToDmxDatagram();
    void tickArtToDmxBatch();   // 统一节拍: 批量非阻塞写全部脏端口

    enum { kArtToDmxOuts = 8 };
    // 每路输出: 启用 + 串口 + 起始 Universe + 覆盖域数, 运行期各自持有 Dmx512Sender
    struct ArtToDmxOutput {
        QCheckBox    *chkEnabled = nullptr;
        QComboBox    *cmbPort    = nullptr;
        QSpinBox     *spinStart  = nullptr;
        QSpinBox     *spinSpan   = nullptr;
        QLabel       *lblSent    = nullptr;
        int           slot       = -1;        // DmxSyncGroup 同步槽位 (-1 = 未启用/打开失败)
        QByteArray    frame;                  // 最新待发送 512 通道 (收到包只更新缓存)
        bool          dirty = false;          // 有新数据待节拍发送
        qint64        arrivedUs = 0;          // 帧到达时刻 (ms*1000, 延迟统计)
    };

    QLineEdit   *m_brListenIp   = nullptr;   // 绑定接收 Art-Net 包的本地 IP
    QSpinBox    *m_brListenPort  = nullptr;
    QCheckBox   *m_brFeedOut     = nullptr;   // 转换结果写入实时输出页
    QCheckBox   *m_brFeedIn      = nullptr;   // 接收数据写入实时输入页
    QPushButton *m_btnBrToggle   = nullptr;
    QLabel      *m_lblBrState    = nullptr;
    QLabel      *m_lblBrRxFrames = nullptr;
    QLabel      *m_lblBrTxFrames = nullptr;   // 全部输出行发送帧合计
    QLabel      *m_lblBrDropped  = nullptr;
    QLabel      *m_lblBrLastUni  = nullptr;
    QLabel      *m_lblBrLatency  = nullptr;
    QLabel      *m_lblBrCh1      = nullptr;
    QUdpSocket  *m_brSocket      = nullptr;
    QTimer      *m_brTickTimer   = nullptr;   // 23ms 统一发送节拍 (~43Hz)
    ArtToDmxOutput m_brOuts[kArtToDmxOuts];
    DmxSyncGroup   m_brGroup;                  // 多线程绝对时刻同步发送组 (每口一个 worker)
    quint64      m_brRxCount     = 0;
    quint64      m_brDropCount   = 0;
    qint64       m_brLastLatencyUs = 0;
    quint16      m_brLastUni     = 0;
    QSet<quint16> m_brLoggedUnis;           // 已输出过解码日志的 Universe (每域仅一次)
    QSet<quint16> m_brDropUnis;             // 已输出过"无匹配串口段"日志的 Universe (每域仅一次)
    QCheckBox *m_brLogAllRx = nullptr;      // 记录所有入包原始 HEX (限流 30 行/秒)
    qint64     m_brRxLogWinMs = 0;          // 入包日志限流窗口起始
    int        m_brRxLogThisSec = 0;        // 当前秒已打印行数
    int        m_brRxLogSuppressed = 0;     // 当前秒被限流抑制的行数
    QByteArray   m_brLastDmx;

    // ===== 页面: Art-Net → COM(CDC) 原始包转发测试 =====
    // 监听 ArtDmx, 把完整原始包 (19+N 字节) 写入 CDC 串口, 不做 BREAK/MAB 处理
    QWidget *buildPageArtToCdc();
    void refreshCdcPorts();
    void startArtToCdc();
    void stopArtToCdc();

    QLineEdit   *m_cdcListenIp    = nullptr;
    QSpinBox    *m_cdcListenPort  = nullptr;
    QLineEdit   *m_cdcFwdIp       = nullptr;   // UDP 转发目标 IP (空 = 不转发)
    QSpinBox    *m_cdcFwdPort     = nullptr;   // UDP 转发目标端口
    QComboBox   *m_cdcPort        = nullptr;
    QComboBox   *m_cdcBaud        = nullptr;
    QComboBox   *m_cdcFps         = nullptr;   // ArtRec 录制帧率
    QCheckBox   *m_cdcFeedIn      = nullptr;   // 接收数据 → 实时输入页
    QCheckBox   *m_cdcReplyPoll   = nullptr;   // 收到 ArtPoll 时回复 ArtPollReply
    QCheckBox   *m_cdcFeedOut     = nullptr;   // 转发数据 → 实时输出页
    QCheckBox   *m_cdcSaveFile    = nullptr;   // 同时保存 ArtRec 文件
    QLineEdit   *m_cdcFilePath    = nullptr;   // ArtRec 保存路径
    QLabel      *m_lblCdcSaved    = nullptr;   // 已保存 ArtRec 包数
    ArtRecPacketRecorder *m_cdcRecorder = nullptr;
    QPushButton *m_btnCdcToggle   = nullptr;
    QLabel      *m_lblCdcState    = nullptr;
    QLabel      *m_lblCdcRx       = nullptr;
    QLabel      *m_lblCdcTx       = nullptr;
    QLabel      *m_lblCdcDropped  = nullptr;
    QLabel      *m_lblCdcBytes    = nullptr;
    QLabel      *m_lblCdcLastUni  = nullptr;
    QLabel      *m_lblCdcUdpFwd   = nullptr;   // UDP 转发包数
    QLabel      *m_lblCdcPoll     = nullptr;   // ArtPollReply 发送数
    ArtNetCdcBridge *m_cdcBridge  = nullptr;
    quint16      m_cdcLastUni     = 0;
    qint64       m_cdcDropLogMs   = 0;      // 丢弃日志限流窗口
    QString      m_cdcDropReason;

    // ===== 页面: sACN (E1.31) → DMX512 转换测试 (最多 8 路串口输出) =====
    QWidget *buildPageSacnToDmx();
    void refreshSacnToDmxPorts();
    void startSacnToDmx();
    void stopSacnToDmx();
    void onSacnToDmxDatagram();
    void tickSacnToDmxBatch();     // 统一节拍: 批量非阻塞写全部脏端口
    void sendSacnLoopbackTest();   // 回环自测: 自发一帧合法 E1.31 包到 127.0.0.1:5568

    enum { kSacnToDmxOuts = 8 };
    // 每路输出: 启用 + 串口 + 起始 Universe + 覆盖域数, 运行期各自持有 Dmx512Sender
    struct SacnToDmxOutput {
        QCheckBox    *chkEnabled = nullptr;
        QComboBox    *cmbPort    = nullptr;
        QSpinBox     *spinStart  = nullptr;
        QSpinBox     *spinSpan   = nullptr;
        QLabel       *lblSent    = nullptr;
        int           slot       = -1;        // DmxSyncGroup 同步槽位 (-1 = 未启用/打开失败)
        QByteArray    frame;                  // 最新待发送 512 通道 (收到包只更新缓存)
        bool          dirty = false;          // 有新数据待节拍发送
        qint64        arrivedUs = 0;          // 帧到达时刻 (ms*1000, 延迟统计)
    };

    QLineEdit   *m_sbrListenIp    = nullptr;   // 绑定接收 sACN 包的本地 IP
    QSpinBox    *m_sbrListenPort  = nullptr;
    QComboBox   *m_sbrBreakMode   = nullptr;   // 串口输出 BREAK 方式: 自动检测/硬件Break/0x00字节法/无Break
    QCheckBox   *m_sbrFeedOut     = nullptr;   // 转换结果写入实时输出页
    QCheckBox   *m_sbrFeedIn      = nullptr;   // 接收数据写入实时输入页
    QPushButton *m_btnSbrToggle   = nullptr;
    QLabel      *m_lblSbrState    = nullptr;
    QLabel      *m_lblSbrRxFrames = nullptr;
    QLabel      *m_lblSbrTxFrames = nullptr;   // 全部输出行发送帧合计
    QLabel      *m_lblSbrDropped  = nullptr;
    QLabel      *m_lblSbrLastUni  = nullptr;
    QLabel      *m_lblSbrLatency  = nullptr;
    QLabel      *m_lblSbrCh1      = nullptr;
    QUdpSocket  *m_sbrSocket      = nullptr;
    QTimer      *m_sbrTickTimer   = nullptr;   // 23ms 统一发送节拍 (~43Hz)
    SacnToDmxOutput m_sbrOuts[kSacnToDmxOuts];
    DmxSyncGroup    m_sbrGroup;                // 多线程绝对时刻同步发送组 (每口一个 worker)
    quint64      m_sbrRxCount     = 0;
    quint64      m_sbrDropCount   = 0;
    qint64       m_sbrLastLatencyUs = 0;
    quint16      m_sbrLastUni     = 0;
    QSet<quint16> m_sbrLoggedUnis;          // 已输出过解码日志的 Universe (每域仅一次)
    QSet<quint16> m_sbrDropUnis;            // 已输出过"无匹配串口段"日志的 Universe (每域仅一次)
    QCheckBox *m_sbrLogAllRx = nullptr;     // 记录所有入包原始 HEX (限流 30 行/秒)
    qint64     m_sbrRxLogWinMs = 0;         // 入包日志限流窗口起始
    int        m_sbrRxLogThisSec = 0;       // 当前秒已打印行数
    int        m_sbrRxLogSuppressed = 0;    // 当前秒被限流抑制的行数
    QByteArray   m_sbrLastDmx;
    QByteArray   m_sbrCid;                  // 回环自测包 CID (随机生成一次)
    quint8       m_sbrTestSeq = 0;          // 回环自测包序号

    // ===== 页面: DMX512 → Art-Net 转换测试 (最多 8 路串口输入) =====
    QWidget *buildPageDmxToArt();
    void refreshD2aPorts();
    void startDmxToArt();
    void stopDmxToArt();
    void onD2aGroupFrame(int slot, const QByteArray &dmx, qint64 arrivedUs);
    void convertDmxToArt(int row, const QByteArray &dmx);

    enum { kDmxToArtIns = 8 };
    // 每路输入: 启用 + 串口 + 目标 Universe; 串口读取/组帧在 DmxRxGroup worker 线程,
    // GUI 只收完整帧 (帧计数 / ArtDmx 序号在帧回调里维护)
    struct DmxToArtInput {
        QCheckBox   *chkEnabled = nullptr;
        QComboBox   *cmbPort    = nullptr;
        QSpinBox    *spinUni    = nullptr;
        QLabel      *lblRx      = nullptr;
        int          slot       = -1;         // DmxRxGroup 接收槽位 (-1 = 未启用/打开失败)
        quint64      rxCount    = 0;
        quint8       seq        = 0;
    };

    QComboBox   *m_d2aFormat     = nullptr;   // 512 / 513 / 514
    QLineEdit   *m_d2aTargetIp   = nullptr;
    QSpinBox    *m_d2aTargetPort = nullptr;
    QCheckBox   *m_d2aFeedIn     = nullptr;
    QCheckBox   *m_d2aFeedOut    = nullptr;
    QPushButton *m_btnD2aToggle  = nullptr;
    QLabel      *m_lblD2aState   = nullptr;
    QLabel      *m_lblD2aRx      = nullptr;   // 全部输入行收到帧合计
    QLabel      *m_lblD2aTx      = nullptr;
    QLabel      *m_lblD2aDrop    = nullptr;
    QLabel      *m_lblD2aUni     = nullptr;
    QLabel      *m_lblD2aLatency = nullptr;
    QLabel      *m_lblD2aCh1     = nullptr;
    QUdpSocket  *m_d2aSocket     = nullptr;
    DmxToArtInput m_d2aIns[kDmxToArtIns];
    DmxRxGroup   m_d2aGroup;                  // 每口独立 worker 线程接收 (组帧脱离 GUI 线程)
    bool         m_d2aRxConnected = false;    // frameReady 只连接一次
    QByteArray   m_d2aLastDmx;
    quint64      m_d2aTxCount    = 0;
    quint64      m_d2aDropCount  = 0;
    qint64       m_d2aLatencyUs  = 0;
    quint16      m_d2aLastUni    = 0;

    // ===== 页面: NPU → DMX512 转换测试 (最多 8 路串口输出) =====
    QWidget *buildPageNpuToDmx();
    void refreshNp2dPorts();
    void startNpuToDmx();
    void stopNpuToDmx();
    void onNp2dFrame(const LightFrame &frame);
    void tickNp2dBatch();       // 统一节拍: 批量非阻塞写全部脏端口

    enum { kNp2dOuts = 8 };
    // 每路输出: 启用 + 串口 + 起始 Universe(0..255) + 覆盖域数, 运行期各自持有 Dmx512Sender
    struct Np2dOutput {
        QCheckBox    *chkEnabled = nullptr;
        QComboBox    *cmbPort    = nullptr;
        QSpinBox     *spinStart  = nullptr;
        QSpinBox     *spinSpan   = nullptr;
        QLabel       *lblSent    = nullptr;
        int           slot       = -1;        // DmxSyncGroup 同步槽位 (-1 = 未启用/打开失败)
        QByteArray    frame;                  // 最新待发送 512 通道 (收到帧只更新缓存)
        bool          dirty = false;          // 有新数据待节拍发送
    };

    QLineEdit   *m_np2dListenIp   = nullptr;
    QLineEdit   *m_np2dConsoleIp  = nullptr;   // MA-Net2 模式: 目标控台 IP (留空=从首个控台包自学)
    QLineEdit   *m_np2dDevName    = nullptr;   // MA-Net2 模式: 模拟 NPU 设备名 (Presence 69 起)
    QLineEdit   *m_np2dPairPw     = nullptr;   // MA-Net2 模式: 配对密码 (留空=无密码, 密钥=MD5)
    QLineEdit   *m_np2dMac        = nullptr;   // MA-Net2 模式: 模拟 NPU MAC (留空=用网卡真实 MAC;
                                               // onPC 同机时与控台共用网卡 MAC 会撞身份, 须用虚拟 MAC)
    QSpinBox    *m_np2dListenPort = nullptr;
    QComboBox   *m_np2dBreakMode  = nullptr;   // 串口输出 BREAK 方式: 硬件Break/0x00字节法/无Break
    QCheckBox   *m_np2dFeedOut    = nullptr;   // 转换结果写入实时输出页
    QCheckBox   *m_np2dFeedIn     = nullptr;   // 接收数据写入实时输入页
    QCheckBox   *m_np2dLogRx      = nullptr;   // 记录监听端口所有入包原始 HEX (诊断)
    QPushButton *m_btnNp2dToggle  = nullptr;
    QLabel      *m_lblNp2dState   = nullptr;
    QLabel      *m_lblNp2dRxFrames= nullptr;
    QLabel      *m_lblNp2dTxFrames= nullptr;   // 全部输出行发送帧合计
    QLabel      *m_lblNp2dDropped = nullptr;
    QLabel      *m_lblNp2dLastUni = nullptr;
    QLabel      *m_lblNp2dCh1     = nullptr;
    NpuSource   *m_np2dSource     = nullptr;   // 复用生产 NPU 接收路径 (简化模式)
    QTimer      *m_np2dTickTimer  = nullptr;   // 23ms 统一发送节拍 (~43Hz)
    Np2dOutput     m_np2dOuts[kNp2dOuts];
    DmxSyncGroup   m_np2dGroup;                // 多线程绝对时刻同步发送组 (每口一个 worker)
    quint64      m_np2dRxCount    = 0;
    quint64      m_np2dDropCount  = 0;
    quint16      m_np2dLastUni    = 0;
    QByteArray   m_np2dLastDmx;

    // Ma-Net2 真控台模式: 作为"假 NPU"响应 MA2 握手并接收其 DMX 推送
    QComboBox   *m_cmbNp2dProto   = nullptr;   // 模式: 简化 NPU / Ma-Net2
    QLabel      *m_lblNp2dManetInfo = nullptr; // 握手/心跳/订阅/请求-应答统计
    class MaNet2Source *m_np2dManet = nullptr;

    // ===== 页面 3: 输入数据 (QTabWidget: ArtNet / DMX512 / NPU / ArtRecFile) =====
    QWidget *buildPageInputData();
    QTabWidget *m_inputTabs = nullptr;
    QMap<ProtocolType, ProtocolInputTab*> m_inputTabsData;

    QWidget *buildInputTabArtNet(ProtocolInputTab *data);
    QWidget *buildInputTabDmx512(ProtocolInputTab *data);
    QWidget *buildInputTabNpu(ProtocolInputTab *data);
    QWidget *buildInputTabSacn(ProtocolInputTab *data);
    QWidget *buildInputTabArtRecFile(ProtocolInputTab *data);

    void startInputTab(ProtocolInputTab *tab);
    void stopInputTab(ProtocolInputTab *tab);

    // ===== 页面 4: 输出数据 (QTabWidget: ArtNet / DMX512 / NPU / sACN) =====
    QWidget *buildPageOutputData();
    QTabWidget *m_outputTabs = nullptr;
    QMap<ProtocolType, ProtocolOutputTab*> m_outputTabsData;

    QWidget *buildOutputTabArtNet(ProtocolOutputTab *data);
    QWidget *buildOutputTabDmx512(ProtocolOutputTab *data);
    QWidget *buildOutputTabNpu(ProtocolOutputTab *data);
    QWidget *buildOutputTabSacn(ProtocolOutputTab *data);


    void startOutputTab(ProtocolOutputTab *tab);
    void stopOutputTab(ProtocolOutputTab *tab);

    // DMX512 输出 tab 多串口行管理 (仅 key=="dmx512" 的 tab 使用)
    void rebuildDmxPortRows(ProtocolOutputTab *tab);      // 按数量增删行, 尽量保留已填值
    void refreshDmxPortDupes(ProtocolOutputTab *tab);     // 跨行禁用同名串口项
    QString dmxOutputSummary(const ProtocolOutputTab *tab) const; // "COM3→u0 COM4→u1" (仪表盘回显)

    // ===== 页面 5: 转发输出 / 老页面保留 =====
    QWidget *buildPageOutput();
    QTableWidget *m_tblOutputTargets = nullptr;
    QPushButton  *m_btnAddArtNet = nullptr;
    QPushButton  *m_btnAddDmx    = nullptr;
    QPushButton  *m_btnRemove    = nullptr;

    // ===== 页面 6: 文件管理 =====
    QWidget *buildPageFileMgr();
    QLabel *m_lblFileHeaderVersion = nullptr;
    QLabel *m_lblFileFps           = nullptr;
    QLabel *m_lblFileTotalFrames   = nullptr;
    QLabel *m_lblFileDuration      = nullptr;
    QLabel *m_lblFileUniverseCount = nullptr;
    QLabel *m_lblFilePath          = nullptr;
    QTableWidget *m_tblFileFrames  = nullptr;

    // ===== 页面 7: 系统状态 =====
    QWidget *buildPageSystem();
    QLabel *m_lblRuntime     = nullptr;
    QLabel *m_lblQtVersion   = nullptr;
    QLabel *m_lblBuildType   = nullptr;
    QLabel *m_lblPlatform   = nullptr;
    QLabel *m_lblAppVersion  = nullptr;

    // ===== 通用辅助 =====
    QFrame *createCard(const QString &title, QWidget *content);
    QLabel *createValNumber(const QString &val, int size = 20);
    QLabel *createValLabel(const QString &text);

    // 通道电平面板 (参数行 + 柱状图), 输入/输出 Tab 共用
    QWidget *createChannelPanel(QLabel **lblInfo, DmxChannelBars **bars, QWidget *parent);
    static void updateChannelPanel(QLabel *lblInfo, quint16 universe, double fps,
                                   quint64 totalFrames, qint64 relTsUs);
    /** 实时页单行信息: net/subnet/Universe + 帧率/总帧/时间码/时间长度 */
    static QString formatLiveInfoLine(quint16 universe, double fps,
                                      quint64 totalFrames, qint64 relTsUs);

    // ===== 实时输入 / 实时输出页 =====
    QWidget *buildPageLiveInput();
    QWidget *buildPageLiveOutput();
    QWidget *buildLivePage(bool isInput);

    // ---- 实时输入/输出: 按域(Universe)缓存, 支持切换显示 (解码器最多 16 个域) ----
    struct LiveUniverseData {
        QByteArray dmx;
        quint64    frames = 0;
        qint64     firstTsUs = 0;
        qint64     lastTsUs = 0;
        double     fps = 0.0;
    };
    QHash<quint16, LiveUniverseData> m_liveInMap;
    QHash<quint16, LiveUniverseData> m_liveOutMap;
    qint64 m_liveInActiveUs  = 0;      // 最近一次写入实时输入的时间
    qint64 m_liveOutActiveUs = 0;      // 最近一次写入实时输出的时间
    QComboBox *m_cmbLiveInUniverse = nullptr;
    QComboBox *m_cmbLiveOutUniverse = nullptr;
    QLabel *m_lblLiveInUniCount = nullptr;    // 已接收域数量 (Art-Net 4 可达 32768)
    QLabel *m_lblLiveOutUniCount = nullptr;
    quint16 m_liveInUniverse = 0xFFFF;
    quint16 m_liveOutUniverse = 0xFFFF;
    void updateLiveUniverseCombo(bool isInput, quint16 universe);
    void feedLiveUniverse(bool isInput, quint16 universe, const QByteArray &dmx, qint64 tsUs);
    void applyLiveUniverse(bool isInput);

    QLabel *m_liveInInfo  = nullptr;
    QLabel *m_liveInPage  = nullptr;
    DmxChannelBars *m_liveInBars = nullptr;
    int m_liveInPageIdx = 0;

    QLabel *m_liveOutInfo = nullptr;
    QLabel *m_liveOutPage = nullptr;
    DmxChannelBars *m_liveOutBars = nullptr;
    int m_liveOutPageIdx = 0;

    int   m_tickCount       = 0;
    qint64 m_startWallUs    = 0;

    // ===== 测试页周期任务 (每个任务独立 QTimer, 始终运行, 与当前页无关) =====
    // 历史: 曾改为"分组时间片调度器 + 仅当前可见页执行", 导致切页后
    //       周期发送/统计全部停摆 (实时输入/输出/回环异常), 已回退为独立定时器
    struct StreamTask {
        QTimer *timer       = nullptr;  // 任务专属定时器 (start/stop 控制)
        int    periodMs     = 0;        // 任务自身周期 (如 25ms = 40fps)
        qint64 deadlineMs   = -1;       // -1 无限运行; >0 累计运行时长到达后自动结束
        qint64 runMs        = 0;        // 累计运行毫秒 (deadlineMs 结束判定用)
        std::function<void()> onTick;
        std::function<void()> onFinished;
    };
    struct StatTask {
        QTimer *timer = nullptr;        // 300ms 周期, 注册即启动
        std::function<void()> onTick;
    };

    // 注册接口: page 参数已废弃 (保留签名兼容调用点), 任务始终运行
    int  addStreamTask(QWidget *page, std::function<void()> onTick,
                       qint64 deadlineMs = -1, std::function<void()> onFinished = nullptr);
    int  addStatTask(QWidget *page, std::function<void()> onTick);
    void startStreamTask(int id, int periodMs);   // 启动专属定时器, 按当前帧率重设周期
    void stopStreamTask(int id);                  // 停止专属定时器

    QVector<StreamTask> m_streamTasks;
    QVector<StatTask>   m_statTasks;

    QTimer *m_uiTimer = nullptr;
    QLabel *m_lblTopClock = nullptr;
};

#endif // ARTNET_RECORDER_MAIN_WINDOW_H

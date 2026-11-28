// TestTransport.cpp — SDK 传输控制 / 播放列表 C API 测试
//
// 直接链接 artnet_sdk, 覆盖:
//   - play / pause / stop / seek 状态机与帧推进
//   - 播放器事件桥接 (ans_player_event)
//   - 节目上下切换 (循环) 与索引选择
//   - 中文文件名匹配 (含省略扩展名) 与按名称选择
#include <QtTest>
#include <QTemporaryDir>
#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonArray>
#include "ArtNetSdk.h"

class TestTransport : public QObject {
    Q_OBJECT

private:
    QTemporaryDir m_dir;

    // 生成一个 30fps 的 .artrec 测试节目
    static bool makeRecording(const QString &path, int frames = 30) {
        ArtNetSdk *sdk = ans_create();
        if (!sdk) return false;
        const int uni = 0;
        bool ok = ans_start_recording(sdk, path.toUtf8().constData(), 30, &uni, 1) == 0;
        QByteArray dmx(512, 0);
        for (int i = 0; ok && i < frames; ++i) {
            dmx[0] = char(i & 0xFF);
            const unsigned char *arr[1] = {
                reinterpret_cast<const unsigned char *>(dmx.constData()) };
            const int lens[1] = { 512 };
            ok = ans_record_frame(sdk, qint64(i) * 33333LL, &uni, arr, lens, 1) == 0;
        }
        if (ok) ok = ans_stop_recording(sdk) == 0;
        ans_destroy(sdk);
        return ok;
    }

private slots:
    void initTestCase() { QVERIFY(m_dir.isValid()); }

    // play → 推进 → pause 冻结 → 暂停中 seek → stop 复位
    void play_pause_stop() {
        const QString rec = m_dir.filePath(QStringLiteral("transport.artrec"));
        QVERIFY(makeRecording(rec, 60));

        ArtNetSdk *sdk = ans_create();
        QVERIFY(sdk);
        QCOMPARE(ans_open_recording(sdk, rec.toUtf8().constData()), 0);
        QCOMPARE(ans_transport_state(sdk), ANS_TRANSPORT_STOPPED);

        QCOMPARE(ans_play(sdk), 0);
        QCOMPARE(ans_transport_state(sdk), ANS_TRANSPORT_PLAYING);
        QTRY_VERIFY_WITH_TIMEOUT(ans_current_frame(sdk) >= 2, 3000);

        QCOMPARE(ans_pause(sdk), 0);
        QCOMPARE(ans_transport_state(sdk), ANS_TRANSPORT_PAUSED);
        const int sent = ans_frames_sent(sdk);
        const long long frame = ans_current_frame(sdk);
        QTest::qWait(200);
        QCOMPARE(ans_frames_sent(sdk), sent);         // 暂停期间不再发帧
        QCOMPARE(ans_current_frame(sdk), frame);

        // 暂停中定位: 立即输出目标帧, 但仍保持暂停
        QCOMPARE(ans_seek_frame(sdk, 20), 0);
        QCOMPARE(ans_current_frame(sdk), 20LL);
        QCOMPARE(ans_transport_state(sdk), ANS_TRANSPORT_PAUSED);

        // 从暂停位置继续
        QCOMPARE(ans_play(sdk), 0);
        QVERIFY(ans_transport_position_us(sdk) >= 0);

        QCOMPARE(ans_stop(sdk), 0);
        QCOMPARE(ans_transport_state(sdk), ANS_TRANSPORT_STOPPED);
        QCOMPARE(ans_current_frame(sdk), -1LL);
        QCOMPARE(ans_transport_position_us(sdk), 0LL);
        ans_destroy(sdk);
    }

    // seek_us 换算 + 播放器事件桥接
    void seek_and_player_event() {
        const QString rec = m_dir.filePath(QStringLiteral("seek.artrec"));
        QVERIFY(makeRecording(rec, 60));

        ArtNetSdk *sdk = ans_create();
        QVERIFY(sdk);
        QCOMPARE(ans_open_recording(sdk, rec.toUtf8().constData()), 0);

        QCOMPARE(ans_seek_us(sdk, 500000), 0);        // 30fps → 第 15 帧
        QCOMPARE(ans_current_frame(sdk), 15LL);
        QVERIFY(ans_transport_position_us(sdk) >= 400000);

        QCOMPARE(ans_player_event(sdk, ANS_PLAYER_PLAY, 0), 0);
        QCOMPARE(ans_transport_state(sdk), ANS_TRANSPORT_PLAYING);
        QCOMPARE(ans_player_event(sdk, ANS_PLAYER_PAUSE, 0), 0);
        QCOMPARE(ans_transport_state(sdk), ANS_TRANSPORT_PAUSED);

        QCOMPARE(ans_player_event(sdk, ANS_PLAYER_SEEK, 333333), 0);
        QCOMPARE(ans_current_frame(sdk), 10LL);

        QCOMPARE(ans_player_event(sdk, ANS_PLAYER_STOP, 0), 0);
        QCOMPARE(ans_transport_state(sdk), ANS_TRANSPORT_STOPPED);
        QCOMPARE(ans_current_frame(sdk), -1LL);

        QCOMPARE(ans_player_event(sdk, 99, 0), -1);   // 未知事件
        ans_destroy(sdk);
    }

    // 节目上下切换 (循环) + 索引选择 + 文件名查找
    void playlist_navigation() {
        const QString a = m_dir.filePath(QStringLiteral("a.artrec"));
        const QString b = m_dir.filePath(QStringLiteral("b.artrec"));
        QVERIFY(makeRecording(a, 5));
        QVERIFY(makeRecording(b, 5));

        ArtNetSdk *sdk = ans_create();
        QVERIFY(sdk);
        ans_playlist_clear(sdk);
        QCOMPARE(ans_playlist_add(sdk, a.toUtf8().constData()), 0);   // 返回新索引
        QCOMPARE(ans_playlist_add(sdk, b.toUtf8().constData()), 1);
        QCOMPARE(ans_playlist_count(sdk), 2);
        QCOMPARE(ans_playlist_current(sdk), -1);

        QCOMPARE(ans_playlist_select(sdk, 1), 0);
        QCOMPARE(ans_playlist_current(sdk), 1);

        QCOMPARE(ans_playlist_next(sdk), 0);          // 1 → 0 循环
        QCOMPARE(ans_playlist_current(sdk), 0);
        QCOMPARE(ans_playlist_prev(sdk), 1);          // 0 → 1 循环
        QCOMPARE(ans_playlist_current(sdk), 1);

        QCOMPARE(ans_playlist_find(sdk, "a.artrec"), 0);
        QCOMPARE(ans_playlist_find(sdk, "不存在.artrec"), -1);
        ans_destroy(sdk);
    }

    // 中文文件名: 省略扩展名 / 首尾空白 / 反斜杠 / 按名称选择
    void select_by_chinese_name() {
        const QString cn = m_dir.filePath(QString::fromUtf8("开场灯光.artrec"));
        QVERIFY(makeRecording(cn, 5));

        ArtNetSdk *sdk = ans_create();
        QVERIFY(sdk);
        ans_playlist_clear(sdk);
        QCOMPARE(ans_playlist_add(sdk, cn.toUtf8().constData()), 0);

        QCOMPARE(ans_playlist_find(sdk, "开场灯光"), 0);            // 省略扩展名
        QCOMPARE(ans_playlist_find(sdk, "开场灯光.artrec"), 0);      // 文件名
        QCOMPARE(ans_playlist_find(sdk, "  开场灯光.artrec  "), 0);  // 首尾空白
        QCOMPARE(ans_playlist_find(sdk, "不存在的节目"), -1);

        QCOMPARE(ans_playlist_select_name(sdk, "开场灯光"), 0);
        QCOMPARE(ans_playlist_current(sdk), 0);

        QCOMPARE(ans_playlist_select_name(sdk, "不存在的节目"), -1);
        QVERIFY(QString::fromUtf8(ans_last_error(sdk)).contains(QString::fromUtf8("未找到")));
        ans_destroy(sdk);
    }

    // 名称匹配完整规则: 本次修复的「无扩展名词干」及各归一化分支
    void chinese_name_matching_rules() {
        const QString cn = m_dir.filePath(QString::fromUtf8("开场灯光.artrec"));
        QVERIFY(makeRecording(cn, 5));

        ArtNetSdk *sdk = ans_create();
        QVERIFY(sdk);
        ans_playlist_clear(sdk);
        QCOMPARE(ans_playlist_add(sdk, cn.toUtf8().constData()), 0);

        // 1) 省略扩展名 —— 修复点: 无 '.' 时词干应取自身, 而非 section 返回空串
        QCOMPARE(ans_playlist_find(sdk, "开场灯光"), 0);

        // 2) 完整路径 (正斜杠)
        QCOMPARE(ans_playlist_find(sdk, cn.toUtf8().constData()), 0);

        // 3) 反斜杠分隔符归一 (与存储路径的正斜杠等价)
        const QString winPath = QString(cn).replace(QLatin1Char('/'), QLatin1Char('\\'));
        QCOMPARE(ans_playlist_find(sdk, winPath.toUtf8().constData()), 0);

        // 4) 大小写不敏感 (扩展名 ARTREC vs artrec)
        QCOMPARE(ans_playlist_find(sdk, "开场灯光.ARTREC"), 0);

        // 5) 首尾空白
        QCOMPARE(ans_playlist_find(sdk, "  开场灯光  "), 0);

        // 6) Unicode NFC 归一化: 以 NFC 存储, 用 NFD (e + 组合重音) 查询
        const QString nfcPath = m_dir.filePath(QString::fromUtf8("café.artrec"));
        QVERIFY(makeRecording(nfcPath, 5));
        QCOMPARE(ans_playlist_add(sdk, nfcPath.toUtf8().constData()), 1);
        const QString nfdName = QString::fromUtf8("cafe") + QChar(0x0301) + ".artrec";
        QCOMPARE(ans_playlist_find(sdk, nfdName.toUtf8().constData()), 1);

        // 7) 未找到
        QCOMPARE(ans_playlist_find(sdk, "不存在的节目"), -1);

        // 8) 同名文件 (不同目录) 取首个
        const QString sub = m_dir.filePath(QStringLiteral("sub"));
        QVERIFY(QDir().mkpath(sub));
        const QString dup = QDir(sub).filePath(QString::fromUtf8("开场灯光.artrec"));
        QVERIFY(makeRecording(dup, 5));
        QCOMPARE(ans_playlist_add(sdk, dup.toUtf8().constData()), 2);
        QCOMPARE(ans_playlist_find(sdk, "开场灯光.artrec"), 0);

        // 9) 按名称选择 (反斜杠完整路径)
        QCOMPARE(ans_playlist_select_name(sdk, winPath.toUtf8().constData()), 0);
        QCOMPARE(ans_playlist_current(sdk), 0);

        ans_destroy(sdk);
    }

    // 动态增删节目 + 外部直接输入接口组
    void playlist_edit_and_external_input() {
        const QString a = m_dir.filePath(QStringLiteral("e1.artrec"));
        const QString b = m_dir.filePath(QStringLiteral("e2.artrec"));
        const QString c = m_dir.filePath(QStringLiteral("e3.artrec"));
        QVERIFY(makeRecording(a, 60));
        QVERIFY(makeRecording(b, 60));
        QVERIFY(makeRecording(c, 60));

        ArtNetSdk *sdk = ans_create();
        QVERIFY(sdk);
        ans_playlist_clear(sdk);
        QCOMPARE(ans_playlist_add(sdk, a.toUtf8().constData()), 0);
        QCOMPARE(ans_playlist_add(sdk, c.toUtf8().constData()), 1);

        // 动态插入到中间
        QCOMPARE(ans_playlist_insert(sdk, 1, b.toUtf8().constData()), 1);
        QCOMPARE(ans_playlist_count(sdk), 3);
        const char *p = nullptr;
        QCOMPARE(ans_playlist_path(sdk, 1, &p), 0);
        QCOMPARE(QString::fromUtf8(p), b);

        // 越界插入 → 追加
        QCOMPARE(ans_playlist_insert(sdk, 99, a.toUtf8().constData()), 3);
        QCOMPARE(ans_playlist_count(sdk), 4);
        QCOMPARE(ans_playlist_remove(sdk, 3), 0);           // 还原为 3 项

        // 外部按索引选文件
        QCOMPARE(ans_input_file_index(sdk, 2), 0);          // 选中 c
        QCOMPARE(ans_playlist_current(sdk), 2);

        // 删除当前项之前的节目 → 当前索引前移, 文件不变
        QCOMPARE(ans_playlist_remove(sdk, 0), 0);
        QCOMPARE(ans_playlist_count(sdk), 2);
        QCOMPARE(ans_playlist_current(sdk), 1);

        // 外部直接输入时间码 (微秒 / SMPTE)
        QCOMPARE(ans_input_timecode(sdk, 333333, 30), 0);
        QCOMPARE(ans_current_frame(sdk), 10LL);
        QCOMPARE(ans_input_timecode_smpte(sdk, "00:00:01:00", 30), 0);
        QCOMPARE(ans_current_frame(sdk), 30LL);

        // 按名称插入/删除 (中文)
        const QString cn = m_dir.filePath(QString::fromUtf8("临时节目.artrec"));
        QVERIFY(makeRecording(cn, 60));
        QCOMPARE(ans_playlist_insert(sdk, 2, cn.toUtf8().constData()), 2);
        QCOMPARE(ans_playlist_count(sdk), 3);
        QCOMPARE(ans_playlist_remove_name(sdk, "临时节目"), 2);
        QCOMPARE(ans_playlist_count(sdk), 2);
        QCOMPARE(ans_playlist_remove_name(sdk, "不存在"), -1);

        // 外部按名称选文件
        QCOMPARE(ans_input_file_name(sdk, "e2.artrec"), 0);
        QCOMPARE(ans_playlist_current(sdk), 0);

        // 删除当前节目 → 停止并复位
        QCOMPARE(ans_playlist_remove(sdk, 0), 0);
        QCOMPARE(ans_playlist_current(sdk), -1);
        QCOMPARE(ans_transport_state(sdk), ANS_TRANSPORT_STOPPED);
        QCOMPARE(ans_current_frame(sdk), -1LL);

        ans_destroy(sdk);
    }

    // 1.3 灯光文件 ↔ 素材文件关联表: 添加/插入/删除同步、持久化、自动保存
    void material_association_map() {
        const QString a = m_dir.filePath(QString::fromUtf8("开场灯光.artrec"));
        const QString b = m_dir.filePath(QString::fromUtf8("主节目.artrec"));
        const QString c = m_dir.filePath(QString::fromUtf8("尾声.artrec"));
        QVERIFY(makeRecording(a, 5));
        QVERIFY(makeRecording(b, 5));
        QVERIFY(makeRecording(c, 5));

        const QString map = m_dir.filePath(QStringLiteral("show.latmap.json"));
        ArtNetSdk *sdk = ans_create();
        QVERIFY(sdk);
        ans_playlist_clear(sdk);

        // 带素材关联添加
        QCOMPARE(ans_playlist_add_pair(sdk, a.toUtf8().constData(),
                                       "片头_showcase.mp4", 2), 0);
        QCOMPARE(ans_playlist_add_pair(sdk, b.toUtf8().constData(),
                                       "主节目.mp4", 3), 1);
        QCOMPARE(ans_playlist_count(sdk), 2);

        const char *mat = nullptr;
        int midx = -1;
        QCOMPARE(ans_playlist_material(sdk, 0, &mat, &midx), 0);
        QCOMPARE(QString::fromUtf8(mat), QString::fromUtf8("片头_showcase.mp4"));
        QCOMPARE(midx, 2);
        QCOMPARE(ans_playlist_material(sdk, 1, nullptr, &midx), 0);
        QCOMPARE(midx, 3);
        QCOMPARE(ans_playlist_material(sdk, 2, nullptr, nullptr), -1);

        // 素材名与索引都缺 → 拒绝
        QCOMPARE(ans_playlist_add_pair(sdk, a.toUtf8().constData(), nullptr, -1), -1);
        QCOMPARE(ans_playlist_count(sdk), 2);

        // 保存关联表 (含播放列表顺序)
        QCOMPARE(ans_material_map_save(sdk, map.toUtf8().constData()), 0);
        QVERIFY(QFile::exists(map));
        {
            QFile f(map);
            QVERIFY(f.open(QIODevice::ReadOnly));
            const QJsonObject root = QJsonDocument::fromJson(f.readAll()).object();
            QCOMPARE(root.value(QStringLiteral("format")).toString(),
                     QStringLiteral("LAT-MATERIAL-MAP"));
            QCOMPARE(root.value(QStringLiteral("entries")).toArray().size(), 2);
        }

        // 关联表路径已记住: 修改关联自动保存
        QCOMPARE(ans_playlist_set_material(sdk, 1, "主节目_v2.mp4", 7), 0);
        QCOMPARE(ans_playlist_material(sdk, 1, &mat, &midx), 0);
        QCOMPARE(QString::fromUtf8(mat), QStringLiteral("主节目_v2.mp4"));
        QCOMPARE(midx, 7);

        // 删除条目 → 关联项同时移除并自动保存
        QCOMPARE(ans_playlist_remove(sdk, 0), 0);
        QCOMPARE(ans_playlist_count(sdk), 1);
        QCOMPARE(ans_playlist_material(sdk, 0, &mat, &midx), 0);
        QCOMPARE(QString::fromUtf8(mat), QStringLiteral("主节目_v2.mp4"));
        QCOMPARE(midx, 7);

        // 插入带关联条目 (插到当前项之前), 关联随索引移动
        QCOMPARE(ans_playlist_insert_pair(sdk, 0, a.toUtf8().constData(),
                                          "片头_showcase.mp4", 2), 0);
        QCOMPARE(ans_playlist_count(sdk), 2);
        QCOMPARE(ans_playlist_material(sdk, 0, &mat, &midx), 0);
        QCOMPARE(QString::fromUtf8(mat), QString::fromUtf8("片头_showcase.mp4"));
        QCOMPARE(midx, 2);
        QCOMPARE(ans_playlist_material(sdk, 1, &mat, &midx), 0);
        QCOMPARE(midx, 7);

        // 普通添加不携带关联
        QCOMPARE(ans_playlist_add(sdk, c.toUtf8().constData()), 2);
        QCOMPARE(ans_playlist_material(sdk, 2, &mat, &midx), 0);
        QVERIFY(QString::fromUtf8(mat).isEmpty());
        QCOMPARE(midx, -1);

        // 新实例从关联表恢复: 播放列表顺序与素材关联一致
        ArtNetSdk *sdk2 = ans_create();
        QVERIFY(sdk2);
        QCOMPARE(ans_material_map_load(sdk2, map.toUtf8().constData()), 0);
        QCOMPARE(ans_playlist_count(sdk2), 3);
        const char *p = nullptr;
        QCOMPARE(ans_playlist_path(sdk2, 0, &p), 0);
        QCOMPARE(QString::fromUtf8(p), a);
        QCOMPARE(ans_playlist_path(sdk2, 1, &p), 0);
        QCOMPARE(QString::fromUtf8(p), b);
        QCOMPARE(ans_playlist_path(sdk2, 2, &p), 0);
        QCOMPARE(QString::fromUtf8(p), c);

        // 关联表不存在 → 失败且不破坏现有状态
        QCOMPARE(ans_material_map_load(sdk2, m_dir.filePath(QStringLiteral("nope.json"))
                                                .toUtf8().constData()), -1);
        QCOMPARE(ans_playlist_count(sdk2), 3);

        ans_destroy(sdk2);
        ans_destroy(sdk);
    }

    // 单字符串关联格式 "灯光文件|素材名[|素材索引]"
    void material_spec_string() {
        const QString a = m_dir.filePath(QString::fromUtf8("开场灯光.artrec"));
        const QString b = m_dir.filePath(QString::fromUtf8("主节目.artrec"));
        const QString c = m_dir.filePath(QString::fromUtf8("尾声.artrec"));
        QVERIFY(makeRecording(a, 5));
        QVERIFY(makeRecording(b, 5));
        QVERIFY(makeRecording(c, 5));

        ArtNetSdk *sdk = ans_create();
        QVERIFY(sdk);
        ans_playlist_clear(sdk);

        const char *mat = nullptr;
        int midx = -1;

        // 灯光文件|素材名|索引
        QCOMPARE(ans_playlist_add_spec(sdk,
                 (a + QStringLiteral("|片头_showcase.mp4|2")).toUtf8().constData()), 0);
        QCOMPARE(ans_playlist_material(sdk, 0, &mat, &midx), 0);
        QCOMPARE(QString::fromUtf8(mat), QString::fromUtf8("片头_showcase.mp4"));
        QCOMPARE(midx, 2);

        // 灯光文件|素材名 (无索引)
        QCOMPARE(ans_playlist_add_spec(sdk,
                 (b + QStringLiteral("|主节目.mp4")).toUtf8().constData()), 1);
        QCOMPARE(ans_playlist_material(sdk, 1, &mat, &midx), 0);
        QCOMPARE(QString::fromUtf8(mat), QStringLiteral("主节目.mp4"));
        QCOMPARE(midx, -1);

        // 灯光文件||索引 (仅索引)
        QCOMPARE(ans_playlist_add_spec(sdk,
                 (c + QStringLiteral("||5")).toUtf8().constData()), 2);
        QCOMPARE(ans_playlist_material(sdk, 2, &mat, &midx), 0);
        QVERIFY(QString::fromUtf8(mat).isEmpty());
        QCOMPARE(midx, 5);

        // 非法格式 / 非法索引 / 路径不存在 → -1, 条目数不变
        QCOMPARE(ans_playlist_add_spec(sdk, "只有路径"), -1);
        QCOMPARE(ans_playlist_add_spec(sdk,
                 (c + QStringLiteral("|")).toUtf8().constData()), -1);
        QCOMPARE(ans_playlist_add_spec(sdk, "|素材.mp4"), -1);
        QCOMPARE(ans_playlist_add_spec(sdk,
                 (a + QStringLiteral("|素材|x")).toUtf8().constData()), -1);
        QCOMPARE(ans_playlist_add_spec(sdk,
                 (a + QStringLiteral("|素材|-1")).toUtf8().constData()), -1);
        QCOMPARE(ans_playlist_add_spec(sdk,
                 (a + QStringLiteral("|素材|1|多余")).toUtf8().constData()), -1);
        QCOMPARE(ans_playlist_add_spec(sdk,
                 (m_dir.filePath(QStringLiteral("nope.artrec"))
                  + QStringLiteral("|素材")).toUtf8().constData()), -1);
        QCOMPARE(ans_playlist_count(sdk), 3);   // 非法/不存在均未追加

        ans_destroy(sdk);
    }

    // ANS_TC_SOURCE_EXTERNAL: 第三方 8 字段时间码帧提交 + 素材自动切节目
    void external_timecode_frame_api() {
        const QString a = m_dir.filePath(QString::fromUtf8("开场灯光.artrec"));
        const QString b = m_dir.filePath(QString::fromUtf8("主节目.artrec"));
        QVERIFY(makeRecording(a, 30));
        QVERIFY(makeRecording(b, 60));

        ArtNetSdk *sdk = ans_create();
        QVERIFY(sdk);
        ans_playlist_clear(sdk);
        QCOMPARE(ans_playlist_add_pair(sdk, a.toUtf8().constData(),
                                       "片头_showcase.mp4", 2), 0);
        QCOMPARE(ans_playlist_add_pair(sdk, b.toUtf8().constData(),
                                       "主节目.mp4", 3), 1);
        QCOMPARE(ans_playlist_select(sdk, 0), 0);
        QCOMPARE(ans_start_outputs(sdk), 0);

        // 未指定外部源 → 拒绝
        QCOMPARE(ans_submit_timecode_frame(sdk, "host", 30.0, "00:00:01:00", nullptr, -1,
                                           -1, 0, 1), -1);
        QCOMPARE(ans_start_timecode_listener(sdk, ANS_TC_SOURCE_EXTERNAL, 0, 30), 0);

        // 时间码与 ptsUs 都缺 → 拒绝
        QCOMPARE(ans_submit_timecode_frame(sdk, "host", 29.97, "", nullptr, -1, -1, 0, 1), -1);

        // 素材命中关联表 → 自动切到节目 1, 并按 timecode 定位第 30 帧
        QCOMPARE(ans_submit_timecode_frame(sdk, "host", 29.97, "00:00:01:00",
                                           "主节目.mp4", 3, -1, 0, 1), 0);
        QCOMPARE(ans_playlist_current(sdk), 1);
        QCOMPARE(ans_current_frame(sdk), 30LL);

        // 无 timecode → 回退 ptsUs (1.5s @30fps = 第 45 帧)
        QCOMPARE(ans_submit_timecode_frame(sdk, "host", 30.0, nullptr, nullptr, -1,
                                           1500000, 0, 2), 0);
        QCOMPARE(ans_current_frame(sdk), 45LL);

        // 停止监听后提交 → 拒绝
        ans_stop_timecode_listener(sdk);
        QCOMPARE(ans_submit_timecode_frame(sdk, "host", 30.0, "00:00:01:00", nullptr, -1,
                                           -1, 0, 3), -1);

        ans_stop_outputs(sdk);
        ans_destroy(sdk);
    }

    // 1.4: 无 COM 口 → 自动降级为 Art-Net, 启动仍成功
    void dmx_degrade_to_artnet() {
        ArtNetSdk *sdk = ans_create();
        QVERIFY(sdk);
        // 备用端口: 默认 8000, 可改, 0 恢复默认
        QCOMPARE(ans_dmx_backup_port(sdk), 8000);
        QCOMPARE(ans_set_dmx_backup_port(sdk, 18001), 0);
        QCOMPARE(ans_dmx_backup_port(sdk), 18001);
        QCOMPARE(ans_set_dmx_backup_port(sdk, 0), 0);
        QCOMPARE(ans_dmx_backup_port(sdk), 8000);

        QCOMPARE(ans_set_dmx_degrade(sdk, "127.0.0.1", 18000, 1), 0);
        QVERIFY(ans_add_dmx512_target(sdk, "COM254", 250000) > 0);
        QCOMPARE(ans_start_outputs(sdk), 0);
        QCOMPARE(ans_dmx_output_mode(sdk), ANS_DMX_MODE_ARTNET_FALLBACK);
        int unis[8] = {0};
        QCOMPARE(ans_dmx_degraded_universes(sdk, unis, 8), 0);
        QCOMPARE(ans_has_capability("dmx-degrade"), 1);
        ans_stop_outputs(sdk);
        QCOMPARE(ans_dmx_output_mode(sdk), ANS_DMX_MODE_NORMAL);
        ans_destroy(sdk);
    }

    // 1.4: 关闭降级后, 串口打不开仍按失败返回
    void dmx_degrade_disabled() {
        ArtNetSdk *sdk = ans_create();
        QVERIFY(sdk);
        QCOMPARE(ans_set_dmx_degrade(sdk, nullptr, 0, 0), 0);
        QVERIFY(ans_add_dmx512_target(sdk, "COM254", 250000) > 0);
        QCOMPARE(ans_start_outputs(sdk), -1);
        ans_destroy(sdk);
    }

    // 1.6: 统一错误回调 (同步接口错误 + 输出异步错误 + 降级通知)
    void error_callback() {
        QList<QPair<int, QString>> events;
        ArtNetSdk *sdk = ans_create();
        QVERIFY(sdk);
        QCOMPARE(ans_set_error_callback(sdk,
            [](int code, const char *msg, void *user) {
                auto *list = static_cast<QList<QPair<int, QString>> *>(user);
                list->append(qMakePair(code, QString::fromUtf8(msg)));
            }, &events), 0);
        QCOMPARE(ans_has_capability("error-callback"), 1);

        // 同步接口错误 → FILE, 同时仍可通过 ans_last_error 读取
        QVERIFY(ans_playlist_add(sdk, "Z:/no/such/file.artrec") < 0);
        QVERIFY(!events.isEmpty());
        QCOMPARE(events.last().first, int(ANS_ERR_FILE));
        QVERIFY(!events.last().second.isEmpty());
        QCOMPARE(events.last().second, QString::fromUtf8(ans_last_error(sdk)));

        // 无可用串口 + 降级开启 → OUTPUT(串口失败) + DMX_DEGRADED(降级通知), 启动成功
        events.clear();
        QCOMPARE(ans_set_dmx_degrade(sdk, "127.0.0.1", 18000, 1), 0);
        QVERIFY(ans_add_dmx512_target(sdk, "COM254", 250000) > 0);
        QCOMPARE(ans_start_outputs(sdk), 0);
        bool sawOutputErr = false, sawDegraded = false;
        for (const auto &e : events) {
            if (e.first == ANS_ERR_OUTPUT) sawOutputErr = true;
            if (e.first == ANS_ERR_DMX_DEGRADED) sawDegraded = true;
        }
        QVERIFY(sawOutputErr);
        QVERIFY(sawDegraded);
        ans_stop_outputs(sdk);

        // 取消注册后不再回调
        QCOMPARE(ans_set_error_callback(sdk, nullptr, nullptr), 0);
        events.clear();
        QVERIFY(ans_playlist_add(sdk, "Z:/no/such/file.artrec") < 0);
        QVERIFY(events.isEmpty());
        ans_destroy(sdk);
    }

    // 1.7: 边界校验 + 默认值回退 + WARNING 消息回调
    void boundary_validation() {
        QList<QPair<int, QString>> errors, warnings;
        ArtNetSdk *sdk = ans_create();
        QVERIFY(sdk);
        ans_set_error_callback(sdk,
            [](int code, const char *msg, void *user) {
                auto *l = static_cast<QList<QPair<int, QString>> *>(user);
                l->append(qMakePair(code, QString::fromUtf8(msg)));
            }, &errors);
        ans_set_message_callback(sdk,
            [](int level, int code, const char *msg, void *user) {
                auto *l = static_cast<QList<QPair<int, QString>> *>(user);
                if (level == ANS_SEV_WARNING)
                    l->append(qMakePair(code, QString::fromUtf8(msg)));
            }, &warnings);
        QCOMPARE(ans_has_capability("message-callback"), 1);

        // 非法 IP + 越界端口: 回退默认 + 两条 WARNING, 不触发旧错误回调
        QVERIFY(ans_add_artnet_target(sdk, "999.999.1.1", 70000) > 0);
        QCOMPARE(errors.size(), 0);
        QCOMPARE(warnings.size(), 2);
        QCOMPARE(warnings.at(0).first, int(ANS_ERR_UDP_ADDRESS));
        QCOMPARE(warnings.at(1).first, int(ANS_ERR_UDP_ADDRESS));

        // 空 IP: 硬错误
        errors.clear(); warnings.clear();
        QCOMPARE(ans_add_artnet_target(sdk, "", 0), -1);
        QCOMPARE(errors.size(), 1);
        QCOMPARE(errors.at(0).first, int(ANS_ERR_UDP_ADDRESS));

        // 备用端口越界 → 8000 + 警告
        warnings.clear();
        QCOMPARE(ans_set_dmx_backup_port(sdk, 70000), 0);
        QCOMPARE(ans_dmx_backup_port(sdk), 8000);
        QCOMPARE(warnings.size(), 1);

        // 降级非法 IP → 广播 + 警告
        warnings.clear();
        QCOMPARE(ans_set_dmx_degrade(sdk, "bad_ip", 0, 1), 0);
        QCOMPARE(warnings.size(), 1);

        // 过滤 Universe 越界 → 忽略 + 警告
        warnings.clear();
        int us[3] = {0, 40000, 5};
        QCOMPARE(ans_set_playback_universe_filter(sdk, us, 3), 0);
        QCOMPARE(warnings.size(), 1);
        QCOMPARE(warnings.at(0).first, int(ANS_ERR_UNIVERSE));

        // 文件 / 串口 / Universe 错误分类
        errors.clear();
        QVERIFY(ans_playlist_add(sdk, "Z:/no/such/file.artrec") < 0);
        QCOMPARE(ans_open_recording(sdk, ""), -1);
        QCOMPARE(ans_add_dmx512_target(sdk, "", 0), -1);
        QCOMPARE(ans_add_dmx512_target_ex(sdk, "COM1", 0, 40000), -1);
        QCOMPARE(errors.size(), 4);
        QCOMPARE(errors.at(0).first, int(ANS_ERR_FILE));
        QCOMPARE(errors.at(1).first, int(ANS_ERR_FILE));
        QCOMPARE(errors.at(2).first, int(ANS_ERR_DMX_PORT));
        QCOMPARE(errors.at(3).first, int(ANS_ERR_UNIVERSE));
        ans_destroy(sdk);
    }
};

QTEST_MAIN(TestTransport)
#include "TestTransport.moc"

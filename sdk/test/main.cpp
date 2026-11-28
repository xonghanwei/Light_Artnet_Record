// sdk/test/main.cpp — 第三方接入演示 + 自动化测试
// 纯 Win32 动态加载 artnet_sdk.dll, 不依赖 Qt / 不链接 SDK 导入库.
#include <windows.h>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

typedef const char* (*FnVersion)(void);
typedef void*       (*FnCreate)(void);
typedef void        (*FnDestroy)(void*);
typedef int         (*FnSelftest)(void);
typedef const char* (*FnSelfResult)(void);
typedef const char* (*FnLastError)(void*);
typedef unsigned long long (*FnPackets)(void*);

// 1.1 新增接口 (LR-6 / LR-7 验证用)
typedef int  (*FnHasCap)(const char*);
typedef int  (*FnSetPaused)(void*, int);
typedef int  (*FnAddDmx)(void*, const char*, int);
typedef int  (*FnStartOut)(void*);
typedef void (*FnClearTargets)(void*);
typedef int  (*FnStartRec)(void*, const char*, int, const int*, int);
typedef int  (*FnRecFrame)(void*, long long, const int*, const unsigned char* const*, const int*, int);
typedef int  (*FnStopRec)(void*);
typedef int  (*FnOpenRec)(void*, const char*);
typedef int  (*FnSetTc)(void*, long long, int);
typedef int  (*FnFramesSent)(void*);
typedef void (*FnResetPb)(void*);
typedef struct {
    char      port[32];
    int       open;
    long long framesSent;
    int       boundUniverse;
} AnsDmxPortStatus;
typedef int (*FnPortStatus)(void*, int, AnsDmxPortStatus*);

// 1.2 新增接口 (多节目 + 协议触发)
typedef void (*FnPlaylistClear)(void*);
typedef int  (*FnPlaylistAdd)(void*, const char*);
typedef int  (*FnPlaylistCount)(void*);
typedef int  (*FnPlaylistCurrent)(void*);
typedef int  (*FnPlaylistSelect)(void*, int);
typedef int  (*FnPlaylistPath)(void*, int, const char**);
typedef int  (*FnBindTrigger)(void*, int, int);
typedef void (*FnClearTriggers)(void*);
typedef int  (*FnTriggerCount)(void*);
typedef int  (*FnTriggerAt)(void*, int, int*, int*);
typedef int  (*FnDeliverTrigger)(void*, int);
typedef int  (*FnStartTrigListener)(void*, int, int);
typedef void (*FnStopTrigListener)(void*);

// 1.8 新增接口: 直接读取文件帧
typedef struct {
    long long timestampUs;
    int       protocol;
    int       endpointCount;
    int       dataLength;
    int       hours;
    int       minutes;
    int       seconds;
    int       frames;
    int       dropFrame;
} AnsFrameInfoC;
typedef struct {
    int endpointIndex;
    int protocol;
    int address;
    int length;
} AnsEndpointHeaderC;
typedef int (*FnReadFrames)(void*, long long, int, AnsFrameInfoC*, int,
                            unsigned char*, int, int*);

static int g_pass = 0, g_fail = 0;

static void check(const char *name, bool ok, const std::string &detail = std::string()) {
    std::printf("[%s] %s%s%s\n", ok ? "PASS" : "FAIL", name,
                detail.empty() ? "" : " — ", detail.c_str());
    ok ? ++g_pass : ++g_fail;
}

int main() {
    char exePath[MAX_PATH] = {0};
    GetModuleFileNameA(nullptr, exePath, MAX_PATH);
    std::string dir(exePath);
    dir = dir.substr(0, dir.find_last_of("\\/"));
    const std::string dllPath = dir + "\\artnet_sdk.dll";

    std::printf("SDK: %s\n", dllPath.c_str());
    HMODULE h = LoadLibraryA(dllPath.c_str());
    if (!h) {
        std::printf("[FAIL] LoadLibrary failed, error=%lu\n", GetLastError());
        return 1;
    }
    check("加载 artnet_sdk.dll", true);

    auto ver      = (FnVersion)GetProcAddress(h, "ans_version");
    auto qtVer    = (FnVersion)GetProcAddress(h, "ans_qt_version");
    auto create   = (FnCreate)GetProcAddress(h, "ans_create");
    auto destroy  = (FnDestroy)GetProcAddress(h, "ans_destroy");
    auto selftest = (FnSelftest)GetProcAddress(h, "ans_selftest");
    auto selfRes  = (FnSelfResult)GetProcAddress(h, "ans_selftest_result");
    auto lastErr  = (FnLastError)GetProcAddress(h, "ans_last_error");
    auto packets  = (FnPackets)GetProcAddress(h, "ans_packets_sent");

    auto hasCap     = (FnHasCap)GetProcAddress(h, "ans_has_capability");
    auto setPaused  = (FnSetPaused)GetProcAddress(h, "ans_set_playback_paused");
    auto addDmx     = (FnAddDmx)GetProcAddress(h, "ans_add_dmx512_target");
    auto startOut   = (FnStartOut)GetProcAddress(h, "ans_start_outputs");
    auto clearTgt   = (FnClearTargets)GetProcAddress(h, "ans_clear_targets");
    auto startRec   = (FnStartRec)GetProcAddress(h, "ans_start_recording");
    auto recFrame   = (FnRecFrame)GetProcAddress(h, "ans_record_frame");
    auto stopRec    = (FnStopRec)GetProcAddress(h, "ans_stop_recording");
    auto openRec    = (FnOpenRec)GetProcAddress(h, "ans_open_recording");
    auto setTc      = (FnSetTc)GetProcAddress(h, "ans_set_timecode");
    auto framesSent = (FnFramesSent)GetProcAddress(h, "ans_frames_sent");
    auto resetPb    = (FnResetPb)GetProcAddress(h, "ans_reset_playback");
    auto portStatus = (FnPortStatus)GetProcAddress(h, "ans_dmx_port_status");

    auto plClear     = (FnPlaylistClear)GetProcAddress(h, "ans_playlist_clear");
    auto plAdd       = (FnPlaylistAdd)GetProcAddress(h, "ans_playlist_add");
    auto plCount     = (FnPlaylistCount)GetProcAddress(h, "ans_playlist_count");
    auto plCurrent   = (FnPlaylistCurrent)GetProcAddress(h, "ans_playlist_current");
    auto plSelect    = (FnPlaylistSelect)GetProcAddress(h, "ans_playlist_select");
    auto plPath      = (FnPlaylistPath)GetProcAddress(h, "ans_playlist_path");
    auto bindTrig    = (FnBindTrigger)GetProcAddress(h, "ans_bind_trigger");
    auto clearTrig   = (FnClearTriggers)GetProcAddress(h, "ans_clear_triggers");
    auto trigCount   = (FnTriggerCount)GetProcAddress(h, "ans_trigger_count");
    auto trigAt      = (FnTriggerAt)GetProcAddress(h, "ans_trigger_at");
    auto deliverTrig = (FnDeliverTrigger)GetProcAddress(h, "ans_deliver_trigger");
    auto startTrig   = (FnStartTrigListener)GetProcAddress(h, "ans_start_trigger_listener");
    auto stopTrig    = (FnStopTrigListener)GetProcAddress(h, "ans_stop_trigger_listener");
    auto readFrames  = (FnReadFrames)GetProcAddress(h, "ans_read_frames");

    check("解析核心导出函数", ver && qtVer && create && destroy && selftest && selfRes);
    if (g_fail) { FreeLibrary(h); return 1; }

    const char *tcExports[] = {
        "ans_set_timecode_offset", "ans_set_timecode_string", "ans_set_timecode_frame",
        "ans_playback_state", "ans_playback_info",
        "ans_start_timecode_listener", "ans_stop_timecode_listener"
    };
    int missing = 0;
    for (const char *name : tcExports)
        if (!GetProcAddress(h, name)) ++missing;
    check("解析外部时间码接口", missing == 0,
          missing ? std::to_string(missing) + " 个缺失" : "7/7");

    // ===== 1.3 新增导出 (素材关联表 / 单字符串格式 / 进程内推送) =====
    const char *v13Exports[] = {
        "ans_playlist_add_pair", "ans_playlist_insert_pair", "ans_playlist_add_spec",
        "ans_playlist_set_material", "ans_playlist_material",
        "ans_material_map_save", "ans_material_map_load",
        "ans_submit_timecode_frame"
    };
    int missing13 = 0;
    for (const char *name : v13Exports)
        if (!GetProcAddress(h, name)) ++missing13;
    check("解析 1.3 新增导出", missing13 == 0,
          missing13 ? std::to_string(missing13) + " 个缺失" : "8/8");

    // ===== 1.4 新增导出 (DMX512 硬件不足降级) =====
    const char *v14Exports[] = {
        "ans_set_dmx_degrade", "ans_dmx_output_mode", "ans_dmx_degraded_universes",
        "ans_set_dmx_backup_port", "ans_dmx_backup_port", "ans_set_error_callback",
        "ans_set_message_callback"
    };
    int missing14 = 0;
    for (const char *name : v14Exports)
        if (!GetProcAddress(h, name)) ++missing14;
    check("解析 1.4 新增导出", missing14 == 0,
          missing14 ? std::to_string(missing14) + " 个缺失" : "7/7");

    check("版本号", ver && ver()[0] != 0, ver ? ver() : "");
    check("Qt 版本", qtVer && qtVer()[0] != 0, qtVer ? qtVer() : "");

    void *sdk = create();
    check("ans_create", sdk != nullptr);
    check("ans_last_error 可调用", lastErr && lastErr(sdk)[0] == 0,
          lastErr ? lastErr(sdk) : "");
    check("ans_packets_sent 可调用", packets && packets(sdk) == 0);

    const int rc = selftest();
    check("录制 + 时间码回放自检", rc == 0,
          std::string(selfRes ? selfRes() : "") + (rc ? " (rc=" + std::to_string(rc) + ")" : ""));

    // ===== 1.1 新增接口 (LR-6 / LR-7) =====
    if (hasCap && setPaused && addDmx && startOut && clearTgt && startRec && recFrame
        && stopRec && openRec && setTc && framesSent && resetPb && portStatus) {
        check("解析 1.1 新增导出", true);
        check("能力名 playback-pause / dmx-port-status",
              hasCap("playback-pause") == 1 && hasCap("dmx-port-status") == 1);

        // LR-7: 逐端口状态查询 (无真实串口时验证 open=0 路径)
        check("ans_dmx_port_status 无目标计数 0", portStatus(sdk, 0, nullptr) == 0);
        const bool added = addDmx(sdk, "COM254", 0) > 0;
        // 1.4 起默认开启 DMX 降级 (无串口→Art-Net 备用端口), 先关闭以验证失败语义
        using FnSetDegrade = int (*)(void *, const char *, int, int);
        auto setDegrade = (FnSetDegrade)GetProcAddress(h, "ans_set_dmx_degrade");
        if (setDegrade) setDegrade(sdk, nullptr, 0, 0);
        const int startRc = startOut(sdk);   // 假端口 + 降级关闭: 预期 -1, 但输出管理器已运行
        check("假端口启动失败但可查询", added && startRc == -1 && portStatus(sdk, 0, nullptr) == 1,
              std::string("start=") + std::to_string(startRc));
        AnsDmxPortStatus st;
        std::memset(&st, 0xAA, sizeof(st));
        const int fillRc = portStatus(sdk, 0, &st);
        check("ans_dmx_port_status 填充 open=0",
              fillRc == 0 && std::strcmp(st.port, "COM254") == 0
                  && st.open == 0 && st.boundUniverse == -1,
              fillRc == 0 ? std::string(st.port) : std::to_string(fillRc));
        check("ans_dmx_port_status 越界 -1", portStatus(sdk, 1, &st) == -1);
        clearTgt(sdk);

        // LR-6: 暂停抑制时间码发帧
        char tmpPath[MAX_PATH] = {0};
        GetTempPathA(MAX_PATH, tmpPath);
        std::string recPath = std::string(tmpPath) + "artnet_sdk_lr6.artrec";
        DeleteFileA(recPath.c_str());
        const int uni = 0;
        bool setup = startRec(sdk, recPath.c_str(), 30, &uni, 1) == 0;
        for (int i = 0; setup && i < 30; ++i) {
            unsigned char d[512] = {0};
            d[0] = (unsigned char)i;
            const unsigned char *arr[1] = { d };
            const int lens[1] = { 512 };
            setup = recFrame(sdk, (long long)i * 33333, &uni, arr, lens, 1) == 0;
        }
        setup = setup && stopRec(sdk) == 0 && openRec(sdk, recPath.c_str()) == 0;
        check("LR-6 前置: 录制并打开素材", setup, setup ? "" : lastErr(sdk));
        if (setup) {
            check("暂停后时间码不发帧",
                  setPaused(sdk, 1) == 0 && setTc(sdk, 0, 30) == 1 && framesSent(sdk) == 0);
            check("恢复后按当前位置输出",
                  setPaused(sdk, 0) == 0 && setTc(sdk, 0, 30) == 0 && framesSent(sdk) == 1);
            setPaused(sdk, 1);
            resetPb(sdk);   // 复位应清除暂停态
            check("ans_reset_playback 清除暂停态", setTc(sdk, 33333, 30) == 0);
        }
        DeleteFileA(recPath.c_str());
    } else {
        check("解析 1.1 新增导出", false, "GetProcAddress 缺失");
    }

    // ===== 1.2 新增接口: 多节目播放列表 + 协议触发 =====
    if (plClear && plAdd && plCount && plCurrent && plSelect && plPath
        && bindTrig && clearTrig && trigCount && trigAt && deliverTrig
        && startTrig && stopTrig) {
        check("解析 1.2 新增导出", true);
        check("能力名 playlist / protocol-trigger",
              hasCap && hasCap("playlist") == 1 && hasCap("protocol-trigger") == 1);

        char tmpDir[MAX_PATH] = {0};
        GetTempPathA(MAX_PATH, tmpDir);
        const std::string p1 = std::string(tmpDir) + "ans_playlist_a.artrec";
        const std::string p2 = std::string(tmpDir) + "ans_playlist_b.artrec";
        // 仅用于 playlist_add 的存在性校验 (内容非 artrec, 不打开)
        auto touch = [](const std::string &p) {
            FILE *f = std::fopen(p.c_str(), "wb");
            if (f) std::fclose(f);
        };
        touch(p1);
        touch(p2);

        check("playlist_add 返回索引 0/1",
              plAdd(sdk, p1.c_str()) == 0 && plAdd(sdk, p2.c_str()) == 1);
        check("playlist_add 空路径 -1", plAdd(sdk, "") == -1);
        check("playlist_count == 2", plCount(sdk) == 2);
        check("playlist_current == -1", plCurrent(sdk) == -1);

        const char *pathOut = nullptr;
        check("playlist_path 读回",
              plPath(sdk, 0, &pathOut) == 0 && pathOut && p1 == pathOut,
              pathOut ? std::string(pathOut) : "(null)");
        check("playlist_path 越界 -1", plPath(sdk, 2, &pathOut) == -1);

        check("bind_trigger 绑定两条",
              bindTrig(sdk, 5, 1) == 0 && bindTrig(sdk, 7, 0) == 0);
        check("bind_trigger 索引越界 -1", bindTrig(sdk, 9, 5) == -1);
        check("trigger_count == 2", trigCount(sdk) == 2);

        int tc = -1, ti = -1;
        const int atRc = trigAt(sdk, 0, &tc, &ti);
        check("trigger_at 按键升序 (code=5,index=1)",
              atRc == 0 && tc == 5 && ti == 1,
              std::string("code=") + std::to_string(tc) + " idx=" + std::to_string(ti));
        check("trigger_at 越界 -1", trigAt(sdk, 2, &tc, &ti) == -1);

        // 命中绑定但文件不是合法 artrec → select 失败, 返回 -1 (不崩溃)
        check("deliver_trigger 命中但打开失败 -1", deliverTrig(sdk, 5) == -1);
        check("deliver_trigger 未绑定 → 1", deliverTrig(sdk, 99) == 1);
        check("deliver_trigger 空句柄 -1", deliverTrig(nullptr, 5) == -1);

        clearTrig(sdk);
        check("clear_triggers", trigCount(sdk) == 0);
        check("playlist_select 非法文件 -1",
              plSelect(sdk, 0) == -1 && plCurrent(sdk) == -1);
        check("playlist_select 越界 -1", plSelect(sdk, 9) == -1);

        plClear(sdk);
        check("playlist_clear", plCount(sdk) == 0 && plCurrent(sdk) == -1);

        DeleteFileA(p1.c_str());
        DeleteFileA(p2.c_str());
    } else {
        check("解析 1.2 新增导出", false, "GetProcAddress 缺失");
    }

    // ===== 1.8 新增接口: 直接读取文件帧 (批量读) =====
    if (readFrames && startRec && recFrame && stopRec && openRec && framesSent) {
        check("解析 1.8 新增导出 ans_read_frames", true);

        char tmpDir[MAX_PATH] = {0};
        GetTempPathA(MAX_PATH, tmpDir);
        const std::string rf = std::string(tmpDir) + "ans_read_frames.artrec";
        DeleteFileA(rf.c_str());

        const int uni = 0;
        bool ok = startRec(sdk, rf.c_str(), 30, &uni, 1) == 0;
        for (int i = 0; ok && i < 5; ++i) {
            unsigned char d[512] = {0};
            d[0] = (unsigned char)(10 + i);
            const unsigned char *arr[1] = { d };
            const int lens[1] = { 512 };
            ok = recFrame(sdk, (long long)i * 33333, &uni, arr, lens, 1) == 0;
        }
        ok = ok && stopRec(sdk) == 0 && openRec(sdk, rf.c_str()) == 0;
        check("批量读前置: 录制并打开", ok, ok ? "" : lastErr(sdk));

        if (ok) {
            AnsFrameInfoC info;
            std::memset(&info, 0, sizeof(info));
            int need = 0;
            int n = readFrames(sdk, -1, 1, &info, 1, nullptr, 0, &need);
            check("末帧两阶段查询",
                  n == 1 && need > 0 && info.endpointCount == 1 && info.dataLength == need,
                  std::string("n=") + std::to_string(n) + " need=" + std::to_string(need));

            std::vector<unsigned char> buf(need > 0 ? size_t(need) : 1);
            int got = 0;
            n = readFrames(sdk, -1, 1, &info, 1, buf.data(), int(buf.size()), &got);
            bool headerOk = false;
            if (n == 1 && got >= int(sizeof(AnsEndpointHeaderC))) {
                AnsEndpointHeaderC eh;
                std::memcpy(&eh, buf.data(), sizeof(eh));
                headerOk = eh.endpointIndex == 0 && eh.protocol == 0
                           && eh.address == 0 && eh.length == 512;
            }
            check("末帧读取 + 端点头", n == 1 && got == need && headerOk);

            AnsFrameInfoC infos[3];
            std::memset(infos, 0, sizeof(infos));
            int bytes = 0;
            n = readFrames(sdk, 1, 3, infos, 3, nullptr, 0, &bytes);
            check("批量读 3 帧",
                  n == 3 && bytes > 0 && infos[2].timestampUs == (long long)3 * 33333,
                  std::string("n=") + std::to_string(n));
            check("每帧 SMPTE (旧文件按帧率换算)",
                  n == 3 && infos[2].hours == 0 && infos[2].minutes == 0
                      && infos[2].seconds == 0 && infos[2].frames == 3,
                  std::string("tc=") + std::to_string(infos[2].hours) + ":"
                      + std::to_string(infos[2].minutes) + ":"
                      + std::to_string(infos[2].seconds) + ":"
                      + std::to_string(infos[2].frames));

            check("读取不触发输出", framesSent(sdk) == 0);

            std::memset(&info, 0, sizeof(info));
            check("越界读取返回 0",
                  readFrames(sdk, 99, 1, &info, 1, nullptr, 0, &need) == 0);
        }
        DeleteFileA(rf.c_str());
    } else {
        check("解析 1.8 新增导出 ans_read_frames", false, "GetProcAddress 缺失");
    }

    destroy(sdk);
    check("ans_destroy", true);

    FreeLibrary(h);
    std::printf("\n结果: %d 通过, %d 失败\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}

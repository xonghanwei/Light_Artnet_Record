// rs485_loopback_test.cpp
// 独立的 RS485/DMX512 回环收发测试小工具 (纯 Win32 串口 API, 不依赖 Qt)。
//
// 用法:
//   rs485_loopback_test.exe [txPort] [rxPort] [baud] [fps] [seconds]
// 默认:
//   txPort=COM44  rxPort=COM50  baud=250000  fps=30  seconds=15
//
// 行为:
//   - 同一进程打开两个串口: 一个只发送 (TX), 一个只接收 (RX)。
//   - TX 按 DMX512 帧格式发送: 起始码 0x00 + 512 通道数据, 无 Break (mode2)。
//     通道数据为 1..250 的递增斜坡 (不含 0x00), 便于接收端逐字节校验保真度。
//   - RX 持续读取, 按 "起始码 0x00 + 512 字节" 成帧, 校验每个通道值是否正确。
//   - 两个端口各写各的日志文件:
//       rs485_tx_<txPort>.log   记录每帧发送 (时间戳/序号/前若干字节)
//       rs485_rx_<rxPort>.log   记录每帧接收 (时间戳/序号/前若干字节/校验结果)
//   - 运行 seconds 秒后打印汇总并退出。
//
// 典型场景: 用回环线把适配器的一个口 TX 接到另一个口 RX, 验证线路与字节保真,
// 与主程序完全隔离, 排除 UI/线程/配置等因素。

#include <windows.h>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <string>
#include <thread>
#include <atomic>
#include <chrono>
#include <vector>

static const int kChannels = 512;

// 通道数据: 1..250 递增斜坡, 保证不含 0x00 (0x00 只作起始码, 接收端可无歧义锁定)
static inline unsigned char chanVal(int i) {
    return static_cast<unsigned char>((i % 250) + 1);
}

// 打开并配置串口: baud / 8 数据位 / 无校验 / stopBits 个停止位 (DMX 用 2)
static HANDLE openPort(const std::string& comName, DWORD baud, int stopBits) {
    std::string path = "\\\\.\\\\" + comName;
    HANDLE h = CreateFileA(path.c_str(),
                           GENERIC_READ | GENERIC_WRITE,
                           0, nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        printf("[ERROR] 无法打开 %s  (GetLastError=%lu)\n", comName.c_str(), GetLastError());
        printf("        常见原因: 端口不存在 / 被其它程序占用 / 权限不足\n");
        return INVALID_HANDLE_VALUE;
    }

    DCB dcb;
    ZeroMemory(&dcb, sizeof(dcb));
    dcb.DCBlength = sizeof(dcb);
    if (!GetCommState(h, &dcb)) {
        printf("[ERROR] GetCommState 失败 %s (GetLastError=%lu)\n", comName.c_str(), GetLastError());
        CloseHandle(h);
        return INVALID_HANDLE_VALUE;
    }
    dcb.BaudRate = baud;
    dcb.ByteSize = 8;
    dcb.Parity   = NOPARITY;
    dcb.StopBits = (stopBits >= 2) ? TWOSTOPBITS : ONESTOPBIT;
    dcb.fBinary = 1;
    dcb.fParity = 0;
    dcb.fOutxCtsFlow = 0;
    dcb.fOutxDsrFlow = 0;
    dcb.fDtrControl  = DTR_CONTROL_ENABLE;
    dcb.fRtsControl  = RTS_CONTROL_ENABLE;
    dcb.fOutX = 0;
    dcb.fInX  = 0;
    if (!SetCommState(h, &dcb)) {
        printf("[ERROR] SetCommState 失败 %s (GetLastError=%lu)\n", comName.c_str(), GetLastError());
        CloseHandle(h);
        return INVALID_HANDLE_VALUE;
    }

    SetupComm(h, 8192, 8192);
    PurgeComm(h, PURGE_RXCLEAR | PURGE_TXCLEAR);

    COMMTIMEOUTS ct;
    ZeroMemory(&ct, sizeof(ct));
    ct.ReadIntervalTimeout         = 20;   // 字节间超时, 便于接收线程轮询退出
    ct.ReadTotalTimeoutMultiplier  = 1;
    ct.ReadTotalTimeoutConstant    = 50;
    ct.WriteTotalTimeoutMultiplier = 1;
    ct.WriteTotalTimeoutConstant   = 200;
    SetCommTimeouts(h, &ct);
    return h;
}

// 高精度时间戳字符串 HH:MM:SS.mmm
static std::string nowStamp() {
    using namespace std::chrono;
    auto ms = duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
    int msec = (int)(ms % 1000);
    time_t t = (time_t)(ms / 1000);
    struct tm lt;
    localtime_s(&lt, &t);
    char buf[32];
    snprintf(buf, sizeof(buf), "%02d:%02d:%02d.%03d",
             lt.tm_hour, lt.tm_min, lt.tm_sec, msec);
    return buf;
}

// 前 n 字节的十六进制预览
static std::string hexPreview(const unsigned char* p, int n) {
    std::string s;
    char tmp[8];
    for (int i = 0; i < n; ++i) {
        snprintf(tmp, sizeof(tmp), "%02X ", p[i]);
        s += tmp;
    }
    return s;
}

struct Stats {
    std::atomic<long long> frames{0};
    std::atomic<long long> bytes{0};
    std::atomic<long long> badFrames{0};
};

// 发送线程: 每帧 = 0x00 + 512 通道, 无 Break, 按 fps 节拍
static void txWorker(HANDLE h, const std::string& port, int fps,
                     std::atomic<bool>& stop, FILE* log, Stats& st) {
    std::vector<unsigned char> frame(kChannels + 1);
    frame[0] = 0x00;
    for (int i = 0; i < kChannels; ++i) frame[i + 1] = chanVal(i);

    const auto period = std::chrono::microseconds(1000000 / (fps > 0 ? fps : 30));
    auto next = std::chrono::steady_clock::now();
    long long seq = 0;

    fprintf(log, "# TX 端口=%s 速率=%dfps 帧长=%d(起始码+512) 无Break  起始 %s\n",
            port.c_str(), fps, kChannels + 1, nowStamp().c_str());
    fflush(log);

    while (!stop.load()) {
        DWORD written = 0;
        BOOL ok = WriteFile(h, frame.data(), (DWORD)frame.size(), &written, nullptr);
        ++seq;
        st.frames.store(seq);
        st.bytes.fetch_add((long long)written);
        if (seq == 1 || seq % 30 == 0 || !ok || written != (DWORD)frame.size()) {
            fprintf(log, "[%s] TX #%lld written=%lu%s  hex=%s\n",
                    nowStamp().c_str(), seq, written,
                    ok ? "" : " (WriteFile失败!)",
                    hexPreview(frame.data(), 8).c_str());
            fflush(log);
        }
        next += period;
        std::this_thread::sleep_until(next);
    }
    fprintf(log, "# TX 结束: 共发送 %lld 帧\n", seq);
    fflush(log);
}

// 接收线程: 状态机按 0x00 起始码 + 512 字节成帧, 逐通道校验
static void rxWorker(HANDLE h, const std::string& port,
                     std::atomic<bool>& stop, FILE* log, Stats& st) {
    fprintf(log, "# RX 端口=%s  成帧=起始码0x00+512通道  校验=斜坡1..250  起始 %s\n",
            port.c_str(), nowStamp().c_str());
    fflush(log);

    std::vector<unsigned char> buf;
    buf.reserve(4096);
    std::vector<unsigned char> raw(2048);
    long long seq = 0;
    long long totalBytes = 0;

    auto process = [&](void) {
        // 在 buf 中尽量多地解析帧
        size_t pos = 0;
        while (pos < buf.size()) {
            if (buf[pos] != 0x00) { ++pos; continue; }   // 丢弃起始码前的杂散字节
            if (buf.size() - pos < (size_t)(kChannels + 1)) break;  // 帧不完整, 等更多数据
            const unsigned char* f = buf.data() + pos;
            ++seq;
            st.frames.store(seq);
            int bad = 0;
            for (int i = 0; i < kChannels; ++i)
                if (f[i + 1] != chanVal(i)) ++bad;
            if (bad) st.badFrames.fetch_add(1);
            if (seq == 1 || seq % 30 == 0 || bad) {
                char verdict[32];
                if (bad) snprintf(verdict, sizeof(verdict), "通道错误=%d", bad);
                else     snprintf(verdict, sizeof(verdict), "OK(512通道全对)");
                fprintf(log, "[%s] RX #%lld %s  hex(起始码+前7通道)=%s\n",
                        nowStamp().c_str(), seq, verdict,
                        hexPreview(f, 8).c_str());
                fflush(log);
            }
            pos += (kChannels + 1);
        }
        buf.erase(buf.begin(), buf.begin() + pos);
        if (buf.size() > 8192) buf.clear();  // 防积压
    };

    while (!stop.load()) {
        DWORD got = 0;
        BOOL ok = ReadFile(h, raw.data(), (DWORD)raw.size(), &got, nullptr);
        if (!ok) {
            fprintf(log, "[%s] RX ReadFile 失败 (GetLastError=%lu)\n",
                    nowStamp().c_str(), GetLastError());
            fflush(log);
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            continue;
        }
        if (got > 0) {
            totalBytes += got;
            st.bytes.fetch_add((long long)got);
            buf.insert(buf.end(), raw.begin(), raw.begin() + got);
            process();
        }
    }
    fprintf(log, "# RX 结束: 共接收 %lld 帧, 原始字节 %lld, 错误帧 %lld\n",
            seq, totalBytes, st.badFrames.load());
    fflush(log);
}

int main(int argc, char** argv) {
    std::string txPort = (argc > 1) ? argv[1] : "COM44";
    std::string rxPort = (argc > 2) ? argv[2] : "COM50";
    DWORD baud   = (argc > 3) ? (DWORD)atoi(argv[3]) : 250000;
    int fps      = (argc > 4) ? atoi(argv[4]) : 30;
    int seconds  = (argc > 5) ? atoi(argv[5]) : 15;

    printf("RS485/DMX512 回环测试\n");
    printf("  TX=%s  RX=%s  baud=%lu 8N2  fps=%d  时长=%ds\n",
           txPort.c_str(), rxPort.c_str(), baud, fps, seconds);
    printf("  日志: rs485_tx_%s.log  /  rs485_rx_%s.log\n\n",
           txPort.c_str(), rxPort.c_str());

    HANDLE htx = openPort(txPort, baud, 2);
    HANDLE hrx = openPort(rxPort, baud, 2);
    if (htx == INVALID_HANDLE_VALUE || hrx == INVALID_HANDLE_VALUE) {
        if (htx != INVALID_HANDLE_VALUE) CloseHandle(htx);
        if (hrx != INVALID_HANDLE_VALUE) CloseHandle(hrx);
        return 2;
    }
    printf("两个端口均已打开, 开始收发...\n");

    std::string txLogName = "rs485_tx_" + txPort + ".log";
    std::string rxLogName = "rs485_rx_" + rxPort + ".log";
    FILE* ftx = fopen(txLogName.c_str(), "w");
    FILE* frx = fopen(rxLogName.c_str(), "w");

    std::atomic<bool> stop{false};
    Stats stx, srx;

    std::thread t(txWorker, htx, txPort, fps, std::ref(stop), ftx, std::ref(stx));
    std::thread r(rxWorker, hrx, rxPort,     std::ref(stop), frx, std::ref(srx));

    std::this_thread::sleep_for(std::chrono::seconds(seconds));
    stop.store(true);
    t.join();
    r.join();

    if (ftx) fclose(ftx);
    if (frx) fclose(frx);
    CloseHandle(htx);
    CloseHandle(hrx);

    printf("\n==== 汇总 ====\n");
    printf("TX: 发送 %lld 帧 / %lld 字节\n", stx.frames.load(), stx.bytes.load());
    printf("RX: 接收 %lld 帧 / %lld 字节, 错误帧 %lld\n",
           srx.frames.load(), srx.bytes.load(), srx.badFrames.load());
    if (srx.frames.load() == 0)
        printf("=> RX 未收到任何完整帧: 检查回环线是否接在 TX/RX 两口的 A/B 之间, 或波特率/接线是否一致\n");
    else if (srx.badFrames.load() == 0)
        printf("=> 回环成功: 接收帧全部逐通道校验通过 (字节保真)\n");
    else
        printf("=> 收到帧但存在通道错误: 线路/波特率/适配器可能有问题\n");
    return 0;
}

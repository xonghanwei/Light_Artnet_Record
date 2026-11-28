// Dmx512Source.cpp - DMX512 串口被动接收
#include "Dmx512Source.h"
#include "../../core/Logger.h"
#include <QSerialPortInfo>
#include <QDateTime>

Dmx512Source::Dmx512Source(QObject *parent)
    : IProtocolSource(parent) {
}

Dmx512Source::~Dmx512Source() {
    stop();
}

bool Dmx512Source::start(const ConnectionParams &params) {
    if (m_running) return false;
    
    if (params.serialPortName.isEmpty()) {
        LOG_ERROR("[Dmx512Source] 未指定串口名");
        emit errorOccurred("需要 --serial-port 参数");
        return false;
    }
    
    const qint32 baud = params.serialBaudRate > 0 ? params.serialBaudRate : 250000;

    m_serial = new QSerialPort(this);
    m_serial->setPortName(params.serialPortName);

    connect(m_serial, &QSerialPort::readyRead,
            this, &Dmx512Source::onReadyRead);

    if (!m_serial->open(QIODevice::ReadOnly)) {
        LOG_ERROR(QString("[Dmx512Source] 打开 %1 失败: %2")
            .arg(params.serialPortName, m_serial->errorString()));
        emit errorOccurred(m_serial->errorString());
        delete m_serial;
        m_serial = nullptr;
        return false;
    }

    // 必须在 open 之后应用参数: 端口未打开时 setBaudRate 只缓存并恒返回 true,
    // 驱动是否支持 250000 (非标准波特率) 要到真正下发时才校验
    bool paramsOk = m_serial->setBaudRate(baud)
                    && m_serial->setDataBits(QSerialPort::Data8)
                    && m_serial->setParity(QSerialPort::NoParity)
                    && m_serial->setStopBits(QSerialPort::TwoStop)
                    && m_serial->setFlowControl(QSerialPort::NoFlowControl);
    if (!paramsOk || m_serial->baudRate() != baud) {
        LOG_ERROR(QString("[Dmx512Source] 串口不支持 %1 8N2 参数: %2 - %3")
            .arg(baud).arg(params.serialPortName, m_serial->errorString()));
        emit errorOccurred(m_serial->errorString());
        m_serial->close();
        delete m_serial;
        m_serial = nullptr;
        return false;
    }

    m_running = true;
    m_framesReceived = 0;
    m_readBuffer.clear();
    m_rxLocked = false;
    m_usbPro = false;
    m_rxLastChunkUs = -1;
    m_rxClock.restart();
    m_filterUniverses = params.filterUniverses;
    m_filterEnabled = !params.filterUniverses.isEmpty();
    
    LOG_INFO(QString("[Dmx512Source] 已打开 %1 @ %2 baud (只读模式)")
        .arg(params.serialPortName).arg(m_serial->baudRate()));
    emit statusChanged(QString("DMX512 reading from %1").arg(params.serialPortName));
    
    return true;
}

void Dmx512Source::stop() {
    if (!m_running) return;
    
    m_running = false;
    if (m_serial) {
        m_serial->close();
        delete m_serial;
        m_serial = nullptr;
    }
    
    LOG_INFO("[Dmx512Source] 已停止");
    emit statusChanged("DMX512 stopped");
}

void Dmx512Source::setFilterUniverses(const QList<quint16> &universes) {
    // DMX512 没有 Universe 概念, 这里只存储不做过滤
    Q_UNUSED(universes);
}

void Dmx512Source::onReadyRead() {
    if (!m_serial) return;
    processSerialData();
}

void Dmx512Source::processSerialData() {
    if (!m_serial) return;

    const QByteArray incoming = m_serial->readAll();
    if (incoming.isEmpty()) return;

    // ── 帧头判定 (按到达间隔识别 Break/帧边界, 与 DMX512 测试页一致) ──────
    // 0x00 字节本身分不清是起始码还是数据, 但 DMX 规定 Break ≥88µs + MAB,
    // 且发送端按帧节拍发帧 (帧上线 22.6ms, 帧间有毫秒级空闲):
    // 帧头 0x00 与上一字节的到达间隔必然远大于帧内字节间隔 (44µs/字节,
    // USB 分块后帧内块间隔 ~2.8ms)。
    // Qt 串口拿不到逐字节时间戳, 用 readyRead 块到达间隔近似逐字节间隔:
    // 块间隔 > 5ms 且块首字节为 0x00 → 判定帧头。
    const qint64 chunkUs = m_rxClock.isValid() ? m_rxClock.nsecsElapsed() / 1000 : 0;
    const qint64 gapUs = (m_rxLastChunkUs < 0) ? 0 : chunkUs - m_rxLastChunkUs;
    m_rxLastChunkUs = chunkUs;
    constexpr qint64 kBreakGapUs = 5000;
    const bool headEvent = gapUs > kBreakGapUs && quint8(incoming[0]) == 0x00;

    // ── DMX USB Pro 界面盒自动识别: 块首 0x7E (裸 DMX 帧头恒 0x00, 不混淆) ──
    if (!m_usbPro && quint8(incoming[0]) == 0x7E) {
        m_usbPro = true;
        m_rxLocked = false;
        m_readBuffer.clear();
        LOG_INFO("[Dmx512Source] 检测到 DMX USB Pro 界面盒帧 (7E 头), 切换 USB Pro 解析");
    }
    if (m_usbPro) {
        m_readBuffer.append(incoming);
        drainUsbPro();
        if (m_readBuffer.size() > 4096) m_readBuffer.clear();
        return;
    }

    if (!m_rxLocked) {
        // 未锁相: 丢弃一切非帧头字节, 只等"0x00 + 大间隔"事件重新锁定。
        // 不再"找 0x00 即对齐" —— 数据含 0x00 时会永久锁死在数据内
        // (表现为固定 N 通道偏移); 锁不上最多等下一帧边界 (~33ms), 不会错帧。
        if (!headEvent) return;
        m_readBuffer.clear();
        m_rxLocked = true;
    }
    m_readBuffer.append(incoming);

    // DMX512 每帧固定 513 字节 (Start Code 0x00 + 512 channels)
    // 串口层可能把一帧拆成多次 read, 锁相后纯按定长切片
    while (m_readBuffer.size() >= 513) {
        if (quint8(m_readBuffer[0]) != 0x00) {
            // 帧头不符 → 相位丢失 (丢字节/驱动粘包跨界): 清空回到未锁相,
            // 等下一个"0x00 + 大间隔"帧头事件重锁, 绝不在数据 0x00 上凑合成帧
            m_readBuffer.clear();
            m_rxLocked = false;
            break;
        }

        // 取出一帧: Start Code + 512 channels
        QByteArray frame = m_readBuffer.left(513);
        m_readBuffer = m_readBuffer.mid(513);

        LightFrame lf;
        lf.sourceProtocol = ProtocolType::Dmx512;
        lf.universe = 0;  // DMX512 没有多 Universe
        lf.universeRaw = 0;
        lf.dmxData = frame.mid(1, 512); // 跳过 Start Code
        lf.timestampUs = QDateTime::currentMSecsSinceEpoch() * 1000;
        lf.sequence = quint32(m_framesReceived);

        m_framesReceived++;
        emit frameReceived(lf);
    }

    // 防止异常数据无限累积
    if (m_readBuffer.size() > 4096) {
        m_readBuffer.clear();
        m_rxLocked = false;
    }
}

void Dmx512Source::drainUsbPro() {
    // DMX USB Pro: 7E <lenL> <lenH> <payload(lenB)>; payload[0]=0x08 DMX接收,
    // payload[1]=起始码(0x00), payload[2..]=通道数据。
    // 通道数据可能含 0x7E → 只信帧首 + len + payload[0]==0x08 三重校验, 失败移 1 字节重找。
    while (!m_readBuffer.isEmpty()) {
        const int i = m_readBuffer.indexOf('\x7E');
        if (i < 0) { m_readBuffer.clear(); return; }
        if (i > 0) m_readBuffer.remove(0, i);
        if (m_readBuffer.size() < 3) return;
        const int len = quint8(m_readBuffer[1]) | (quint8(m_readBuffer[2]) << 8);
        if (len < 2 || len > 515) { m_readBuffer.remove(0, 1); continue; }
        if (m_readBuffer.size() < 3 + len) return;  // 半帧, 等下一块
        const QByteArray payload = m_readBuffer.mid(3, len);
        if (quint8(payload[0]) != 0x08) { m_readBuffer.remove(0, 1); continue; }
        m_readBuffer.remove(0, 3 + len);
        if (payload.size() < 2 || quint8(payload[1]) != 0x00) continue;  // 非零起始码 (RDM 等) 跳过
        QByteArray chans = payload.mid(2);
        if (chans.isEmpty()) continue;
        if (chans.size() < 512) chans.append(QByteArray(512 - chans.size(), '\0'));
        LightFrame lf;
        lf.sourceProtocol = ProtocolType::Dmx512;
        lf.universe = 0;
        lf.universeRaw = 0;
        lf.dmxData = chans;
        lf.timestampUs = QDateTime::currentMSecsSinceEpoch() * 1000;
        lf.sequence = quint32(m_framesReceived);
        m_framesReceived++;
        emit frameReceived(lf);
    }
}
